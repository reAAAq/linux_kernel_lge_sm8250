// SPDX-License-Identifier: GPL-2.0-only
/* LG SW43103 AMOLED panel, based on the timelm downstream command table. */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/gpio/consumer.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/workqueue.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

#include <video/mipi_display.h>

/* Diagnostic fallback for panels that cannot resume after rail removal. */
static bool keep_power;
module_param(keep_power, bool, 0644);
MODULE_PARM_DESC(keep_power, "Keep panel supplies on during display blanking");

/* The PV panel uses a 60 Hz refresh and a big-endian, 11-bit DBV. */
#define SW43103_FRAME_US	DIV_ROUND_UP(USEC_PER_SEC, 60)
#define SW43103_MIN_DBV		5

struct sw43103 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct regulator *vddi;
	struct regulator *vpnl;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *enable_gpio;
	struct drm_dsc_config dsc;
	struct mutex lock; /* Serialize DCS commands with the backlight and LP mode. */
	struct delayed_work bl_work;
	ktime_t bl_sent_at;
	int bl_sent;
	u16 bl_target;
	unsigned int bl_requests;
	unsigned int bl_writes;
	unsigned int bl_errors;
	unsigned int lp_mode;
	bool active;
	bool retained;
	bool shutting_down;
};

static inline struct sw43103 *to_sw43103(struct drm_panel *panel)
{
	return container_of(panel, struct sw43103, panel);
}

static void sw43103_reset(struct sw43103 *ctx)
{
	/* Downstream sequence: high 10 ms, low 2 ms, high 10 ms. */
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 10100);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(2000, 2100);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 10100);
	/* Additional settle time in the downstream panel reset callback. */
	usleep_range(5000, 5100);
}

static int sw43103_program(struct sw43103 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	struct drm_dsc_picture_parameter_set pps;

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0xa1);
	mipi_dsi_dcs_set_column_address_multi(&dsi_ctx, 0, 1079);
	mipi_dsi_dcs_set_page_address_multi(&dsi_ctx, 0, 2459);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x30, 0x00, 0x00, 0x09, 0x9b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x31, 0x00, 0x00, 0x04, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0xca);
	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 100);

	/* Fingerprint circle disabled; retain the vendor's normal-mode defaults. */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x10, 0x12, 0x01, 0x5a,
			       0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5d, 0x00,
			       0x01, 0x01, 0x00, 0x01, 0x11, 0x40, 0x00, 0x00,
			       0x00, 0x00, 0x3f, 0xff, 0xff, 0xff, 0x70, 0xff, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0xa1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x55, 0x08, 0x00, 0x82, 0xa8,
			       0x1c, 0x61, 0x0a, 0x90, 0x04, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0xa3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x1f, 0x63, 0x00, 0x00, 0x06);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x84);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0xa4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x00, 0x03, 0x05, 0xaf,
			       0x03, 0x05, 0xaf, 0x03, 0x05, 0xaf);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb5, 0x00, 0xff, 0x94, 0x1f,
			       0xae, 0x37, 0xae, 0x1f, 0x94, 0x00, 0xfb, 0x94,
			       0x1e, 0xad, 0x35, 0xab, 0x1c, 0x90, 0x00, 0xdd,
			       0x8f, 0x16, 0x9f, 0x24, 0x97, 0x04, 0x75);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7, 0x80, 0x80, 0x80, 0x80,
			       0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb8, 0x80, 0x80, 0x80, 0x80,
			       0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x35, 0x2d, 0x2d, 0x37,
			       0x34, 0x35, 0x36, 0x36, 0x36, 0x2d, 0x35, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xba, 0x80, 0x80, 0x80, 0x80,
			       0x88, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x7d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbb, 0x80, 0x5a, 0x7b, 0x95,
			       0x65, 0x70, 0x96, 0x90, 0x90, 0x90, 0x83, 0x72);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0xa1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0xf3, 0x20, 0x00, 0x00, 0x1d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1, 0x0a, 0x00, 0x01);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd1, 0x00, 0x00, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0xa1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbc, 0x20, 0x05, 0x0a, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0xa2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7, 0x30, 0x0f, 0x0f, 0x00, 0x10);

	/* The PV timing@0 ON table ends with Display On and a 20 ms wait. */
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
	if (dsi_ctx.accum_err)
		return dsi_ctx.accum_err;

	/* dsi_display_enable() sends the PPS in HS mode after the ON table. */
	drm_dsc_pps_payload_pack(&pps, &ctx->dsc);
	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	mipi_dsi_picture_parameter_set_multi(&dsi_ctx, &pps);
	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return dsi_ctx.accum_err;
}

static void sw43103_reset_off(struct sw43103 *ctx)
{
	usleep_range(5000, 5100);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(10000, 10100);
}

static void sw43103_power_off(struct sw43103 *ctx)
{
	gpiod_set_value_cansleep(ctx->enable_gpio, 0);
	usleep_range(5000, 5100);
	regulator_set_load(ctx->vpnl, 0);
	regulator_disable(ctx->vpnl);
	usleep_range(10000, 10100);
	regulator_set_load(ctx->vddi, 80);
	regulator_disable(ctx->vddi);
	usleep_range(5000, 5100);
}

/* Power the rails before the DSI host brings its lanes to LP-11. */
static int sw43103_prepare(struct drm_panel *panel)
{
	struct sw43103 *ctx = to_sw43103(panel);
	int ret;

	if (ctx->retained)
		return 0;

	ret = regulator_set_load(ctx->vddi, 62000);
	if (ret < 0)
		return ret;

	ret = regulator_enable(ctx->vddi);
	if (ret)
		goto idle_vddi;

	usleep_range(20000, 20100);
	ret = regulator_set_load(ctx->vpnl, 857000);
	if (ret < 0)
		goto disable_vddi;

	ret = regulator_enable(ctx->vpnl);
	if (ret)
		goto idle_vpnl;

	usleep_range(5000, 5100);
	gpiod_set_value_cansleep(ctx->enable_gpio, 1);
	usleep_range(5000, 5100);

	return 0;

idle_vpnl:
	regulator_set_load(ctx->vpnl, 0);
disable_vddi:
	regulator_disable(ctx->vddi);
idle_vddi:
	regulator_set_load(ctx->vddi, 80);
	return dev_err_probe(panel->dev, ret, "panel power up failed\n");
}

/* Reset and send DCS only once the host has enabled the link. */
static int sw43103_enable(struct drm_panel *panel)
{
	struct sw43103 *ctx = to_sw43103(panel);
	int ret;

	if (!panel->prepared)
		return -EIO;

	mutex_lock(&ctx->lock);
	if (ctx->retained) {
		ctx->retained = false;
		ret = mipi_dsi_dcs_set_display_on(ctx->dsi);
		if (!ret) {
			msleep(20);
			goto done;
		}
	}

	sw43103_reset(ctx);
	ret = sw43103_program(ctx);
	if (ret) {
		dev_err(panel->dev, "panel initialization failed: %d\n", ret);
		sw43103_reset_off(ctx);
	}
done:
	ctx->active = !ret;
	ctx->bl_sent = -1;
	ctx->bl_target = 0;
	ctx->lp_mode = 0;
	mutex_unlock(&ctx->lock);

	return ret;
}

static int sw43103_disable(struct drm_panel *panel)
{
	struct sw43103 *ctx = to_sw43103(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mutex_lock(&ctx->lock);
	ctx->active = false;
	cancel_delayed_work(&ctx->bl_work);
	if (READ_ONCE(keep_power) && !ctx->shutting_down && !ctx->lp_mode &&
	    !mipi_dsi_dcs_set_display_off(ctx->dsi)) {
		msleep(20);
		ctx->retained = true;
		goto done;
	}

	/* SW43103 PV OFF table, including the exit from partial mode. */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_ENTER_NORMAL_MODE);
	mipi_dsi_msleep(&dsi_ctx, 70);
	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	msleep(70);
	if (dsi_ctx.accum_err)
		dev_warn(panel->dev, "panel sleep failed: %d\n", dsi_ctx.accum_err);

	/* Still assert reset on a failed DCS transaction. */
	sw43103_reset_off(ctx);
	ctx->lp_mode = 0;
done:
	mutex_unlock(&ctx->lock);

	return 0;
}

static int sw43103_unprepare(struct drm_panel *panel)
{
	struct sw43103 *ctx = to_sw43103(panel);

	if (!ctx->retained)
		sw43103_power_off(ctx);

	return 0;
}

static const struct drm_display_mode sw43103_mode = {
	.clock = 179176,
	.hdisplay = 1080,
	.hsync_start = 1130,
	.hsync_end = 1160,
	.htotal = 1210,
	.vdisplay = 2460,
	.vsync_start = 2464,
	.vsync_end = 2466,
	.vtotal = 2468,
	.width_mm = 69,
	.height_mm = 158,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int sw43103_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &sw43103_mode);
}

/* Called under ctx->lock. Keep the first level and blanking synchronous. */
static int sw43103_update_dbv(struct sw43103 *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	unsigned long flags = dsi->mode_flags;
	s64 elapsed;
	int ret;

	if (!ctx->active || ctx->bl_target == ctx->bl_sent)
		return 0;

	if (ctx->bl_sent > 0 && ctx->bl_target) {
		elapsed = ktime_us_delta(ktime_get(), ctx->bl_sent_at);
		if (elapsed < SW43103_FRAME_US) {
			/* Keep the original deadline, but send the newest value. */
			schedule_delayed_work(&ctx->bl_work,
				usecs_to_jiffies(SW43103_FRAME_US - elapsed));
			return 0;
		}
	}

	/*
	 * LG sends Write Display Brightness in HS while the command-mode
	 * panel is streaming DSC frames. Only the initialization and power
	 * commands need LP. Restore the flags even on transfer failure.
	 */
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, ctx->bl_target);
	dsi->mode_flags = flags;
	if (ret) {
		ctx->bl_errors++;
		dev_err_ratelimited(&dsi->dev, "brightness transfer failed: %d\n", ret);
		return ret;
	}

	ctx->bl_sent_at = ktime_get();
	ctx->bl_sent = ctx->bl_target;
	ctx->bl_writes++;
	return 0;
}

static void sw43103_bl_work(struct work_struct *work)
{
	struct sw43103 *ctx = container_of(to_delayed_work(work), struct sw43103, bl_work);

	guard(mutex)(&ctx->lock);
	if (ctx->bl_target)
		sw43103_update_dbv(ctx);
}

static int sw43103_backlight_update_status(struct backlight_device *bl)
{
	struct sw43103 *ctx = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);

	guard(mutex)(&ctx->lock);
	ctx->bl_requests++;
	ctx->bl_target = brightness ? max_t(u16, brightness, SW43103_MIN_DBV) : 0;
	if (!brightness)
		cancel_delayed_work(&ctx->bl_work);

	return sw43103_update_dbv(ctx);
}

static const struct backlight_ops sw43103_backlight_ops = {
	.update_status = sw43103_backlight_update_status,
};

/*
 * The timelm DSI driver maps both Doze states to the PV panel's LP2
 * table. Only send the DCS transition on entry or exit. The compositor
 * must supply the content and brightness while the output is active.
 */
static ssize_t low_power_mode_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct sw43103 *ctx = dev_get_drvdata(dev);
	unsigned int mode;

	mutex_lock(&ctx->lock);
	mode = ctx->lp_mode;
	mutex_unlock(&ctx->lock);

	return sysfs_emit(buf, "%u\n", mode);
}

static ssize_t low_power_mode_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct sw43103 *ctx = dev_get_drvdata(dev);
	unsigned int mode;
	int ret;

	ret = kstrtouint(buf, 10, &mode);
	if (ret || mode > 2)
		return -EINVAL;

	mutex_lock(&ctx->lock);
	if (!ctx->active) {
		ret = -EHOSTDOWN;
		goto out;
	}

	if (!!mode != !!ctx->lp_mode) {
		u8 cmd = mode ? MIPI_DCS_ENTER_PARTIAL_MODE : MIPI_DCS_ENTER_NORMAL_MODE;

		ret = mipi_dsi_dcs_write(ctx->dsi, cmd, NULL, 0);
		if (ret < 0)
			goto out;
	}
	ctx->lp_mode = mode;
out:
	mutex_unlock(&ctx->lock);

	return ret < 0 ? ret : count;
}
static DEVICE_ATTR_RW(low_power_mode);

static ssize_t dcs_power_mode_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct sw43103 *ctx = dev_get_drvdata(dev);
	int ret = -EHOSTDOWN;
	u8 mode;

	mutex_lock(&ctx->lock);
	if (ctx->active)
		ret = mipi_dsi_dcs_get_power_mode(ctx->dsi, &mode);
	mutex_unlock(&ctx->lock);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%02x\n", mode);
}
static DEVICE_ATTR_RO(dcs_power_mode);

static ssize_t brightness_stats_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct sw43103 *ctx = dev_get_drvdata(dev);

	guard(mutex)(&ctx->lock);
	return sysfs_emit(buf, "requests=%u writes=%u errors=%u target=%u sent=%d\n",
			  ctx->bl_requests, ctx->bl_writes, ctx->bl_errors,
			  ctx->bl_target, ctx->bl_sent);
}
static DEVICE_ATTR_RO(brightness_stats);

static struct attribute *sw43103_attrs[] = {
	&dev_attr_low_power_mode.attr,
	&dev_attr_dcs_power_mode.attr,
	&dev_attr_brightness_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sw43103);

static const struct drm_panel_funcs sw43103_panel_funcs = {
	.prepare = sw43103_prepare,
	.enable = sw43103_enable,
	.disable = sw43103_disable,
	.unprepare = sw43103_unprepare,
	.get_modes = sw43103_get_modes,
};

static int sw43103_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = 2047,
		.brightness = 158,
	};
	struct sw43103 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, __typeof(*ctx), panel,
				   &sw43103_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->dsi = dsi;
	mutex_init(&ctx->lock);
	ctx->bl_sent = -1;
	ret = devm_delayed_work_autocancel(dev, &ctx->bl_work, sw43103_bl_work);
	if (ret)
		return ret;

	ctx->vddi = devm_regulator_get(dev, "vddi");
	if (IS_ERR(ctx->vddi))
		return dev_err_probe(dev, PTR_ERR(ctx->vddi), "failed to get VDDI\n");

	ctx->vpnl = devm_regulator_get(dev, "vpnl");
	if (IS_ERR(ctx->vpnl))
		return dev_err_probe(dev, PTR_ERR(ctx->vpnl), "failed to get VPNL\n");

	ret = regulator_set_voltage(ctx->vddi, 1800000, 1800000);
	if (ret)
		return dev_err_probe(dev, ret, "failed to set VDDI\n");

	ret = regulator_set_voltage(ctx->vpnl, 3000000, 3000000);
	if (ret)
		return dev_err_probe(dev, ret, "failed to set VPNL\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio), "failed to get reset GPIO\n");

	ctx->enable_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->enable_gpio), "failed to get enable GPIO\n");

	ctx->panel.backlight = devm_backlight_device_register(dev, dev_name(dev), dev,
							     ctx, &sw43103_backlight_ops,
							     &props);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "failed to register backlight\n");

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_LPM;

	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 1;
	ctx->dsc.slice_height = 60;
	ctx->dsc.slice_width = 540;
	ctx->dsc.slice_count = 2;
	ctx->dsc.bits_per_component = 8;
	ctx->dsc.bits_per_pixel = 8 << 4;
	ctx->dsc.block_pred_enable = true;
	/*
	 * For 8 bpc / 8 bpp the SCR1 ranges match the 4:4:4 rate table.
	 * Timelm specifies a first-line BPG offset of 15 instead of 12.
	 * The wire protocol remains DSC 1.1.
	 */
	ret = drm_dsc_setup_rc_params(&ctx->dsc, DRM_DSC_1_2_444);
	if (ret)
		return dev_err_probe(dev, ret, "failed to set DSC RC parameters\n");

	ctx->dsc.first_line_bpg_offset = 15;
	dsi->dsc_rc_params_supplied = true;
	dsi->dsc = &ctx->dsc;
	dsi->dsc_slice_per_pkt = 2;

	drm_panel_add(&ctx->panel);
	mipi_dsi_set_drvdata(dsi, ctx);

	ret = mipi_dsi_attach(dsi);
	if (ret)
		drm_panel_remove(&ctx->panel);

	return ret;
}

static void sw43103_shutdown(struct mipi_dsi_device *dsi)
{
	struct sw43103 *ctx = mipi_dsi_get_drvdata(dsi);

	ctx->shutting_down = true;
	if (ctx->retained) {
		/* The DSI host has already stopped. */
		ctx->retained = false;
		sw43103_reset_off(ctx);
		sw43103_power_off(ctx);
	} else if (ctx->panel.prepared) {
		if (ctx->panel.enabled)
			drm_panel_disable(&ctx->panel);
		drm_panel_unprepare(&ctx->panel);
	}
}

static void sw43103_remove(struct mipi_dsi_device *dsi)
{
	struct sw43103 *ctx = mipi_dsi_get_drvdata(dsi);

	sw43103_shutdown(dsi);
	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id sw43103_of_match[] = {
	{ .compatible = "lg,sw43103" },
	{ }
};
MODULE_DEVICE_TABLE(of, sw43103_of_match);

static struct mipi_dsi_driver sw43103_driver = {
	.probe = sw43103_probe,
	.remove = sw43103_remove,
	.shutdown = sw43103_shutdown,
	.driver = {
		.name = "panel-lg-sw43103",
		.of_match_table = sw43103_of_match,
		.dev_groups = sw43103_groups,
	},
};
module_mipi_dsi_driver(sw43103_driver);

MODULE_DESCRIPTION("LG SW43103 AMOLED panel driver");
MODULE_LICENSE("GPL");
