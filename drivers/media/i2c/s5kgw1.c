// SPDX-License-Identifier: GPL-2.0-only
/* Samsung S5KGW1 on LG timelm, three-trio C-PHY, binned RAW10. */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#define GW1_FW "timelm/s5kgw1.bin"
#define GW1_HD_FW "timelm/s5kgw1-1080.bin"
#define GW1_WIDTH 4624
#define GW1_HEIGHT 3468
#define GW1_CODE MEDIA_BUS_FMT_SGBRG10_1X10

struct gw1 {
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler controls;
	struct regmap *map;
	struct clk *clk;
	struct gpio_desc *reset;
	struct regulator *io;
	struct regulator *analog;
	bool ready;
};

static inline struct gw1 *to_gw1(struct v4l2_subdev *sd)
{
	return container_of(sd, struct gw1, sd);
}

static void gw1_off(struct gw1 *g)
{
	g->ready = false;
	clk_disable_unprepare(g->clk);
	gpiod_set_value_cansleep(g->reset, 1);
	usleep_range(1000, 1500);
	regulator_disable(g->analog);
	regulator_disable(g->io);
}

static int gw1_on(struct gw1 *g)
{
	int ret;

	ret = regulator_enable(g->io);
	if (ret)
		return ret;
	ret = regulator_enable(g->analog);
	if (ret)
		goto io;
	usleep_range(1000, 1500);
	gpiod_set_value_cansleep(g->reset, 0);
	usleep_range(1000, 1500);
	ret = clk_prepare_enable(g->clk);
	if (ret) {
		gpiod_set_value_cansleep(g->reset, 1);
		regulator_disable(g->analog);
		goto io;
	}
	msleep(20);
	return 0;
io:
	regulator_disable(g->io);
	return ret;
}

static int gw1_ctrl(struct v4l2_ctrl *ctrl)
{
	struct gw1 *g = container_of(ctrl->handler, struct gw1, controls);
	int ret = 0;

	if (!g->ready)
		return 0;
	switch (ctrl->id) {
	case V4L2_CID_TEST_PATTERN:
		cci_write(g->map, CCI_REG16(0x6028), 0x4000, &ret);
		cci_write(g->map, CCI_REG16(0x602a), 0x0600, &ret);
		cci_write(g->map, CCI_REG16(0x6f12), ctrl->val, &ret);
		return ret;
	case V4L2_CID_EXPOSURE:
		return cci_write(g->map, CCI_REG16(0x0202), ctrl->val, NULL);
	case V4L2_CID_ANALOGUE_GAIN:
		return cci_write(g->map, CCI_REG16(0x0204), 32 * ctrl->val, NULL);
	default:
		return -EINVAL;
	}
}

static const struct v4l2_ctrl_ops gw1_controls = { .s_ctrl = gw1_ctrl };

static int gw1_start(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		     u32 pad, u64 streams)
{
	struct gw1 *g = to_gw1(sd);
	const struct firmware *fw;
	unsigned int pos;
	bool hd = v4l2_subdev_state_get_format(state, pad)->width == 1920;
	int ret;

	ret = request_firmware(&fw, hd ? GW1_HD_FW : GW1_FW, sd->dev);
	if (ret)
		return ret;
	/* Header followed by the module's ordered BE16 address/value pairs. */
	if (fw->size != 27588 || memcmp(fw->data, hd ? "GW1-1080" : "GW1-16M1", 8)) {
		ret = -EINVAL;
		goto release;
	}
	ret = gw1_on(g);
	if (ret)
		goto release;
	for (pos = 8; pos < fw->size; pos += 4) {
		u16 addr = get_unaligned_be16(fw->data + pos);
		u16 value = get_unaligned_be16(fw->data + pos + 2);

		if (addr == 0x0100) {
			ret = -EINVAL;
			goto stop;
		}
		/* Receive only RAW10 on VC0, without the separate PDAF stream. */
		if (addr == 0x0114 && value == 0x0201)
			value = 0x0200;
		ret = cci_write(g->map, CCI_REG16(addr), value, NULL);
		if (ret) {
			dev_err(sd->dev, "Setup failed at %#x reg %#x: %d\n", pos, addr, ret);
			goto stop;
		}
		if (addr == 0x6010)
			usleep_range(6000, 7000);
	}
	/* Limit the 240 fps mode to 30 fps for preview. */
	if (hd) {
		ret = cci_write(g->map, CCI_REG16(0x0340), 1188 * 8, NULL);
		if (ret)
			goto stop;
	}
	g->ready = true;
	ret = __v4l2_ctrl_handler_setup(&g->controls);
	if (!ret)
		ret = cci_write(g->map, CCI_REG16(0x0100), 0x0103, NULL);
stop:
	if (ret)
		gw1_off(g);
release:
	release_firmware(fw);
	return ret;
}

static int gw1_stop(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		    u32 pad, u64 streams)
{
	struct gw1 *g = to_gw1(sd);
	int ret;

	ret = cci_write(g->map, CCI_REG16(0x0100), 0, NULL);
	msleep(40);
	gw1_off(g);
	return ret;
}

static int gw1_init_state(struct v4l2_subdev *sd, struct v4l2_subdev_state *state)
{
	struct v4l2_mbus_framefmt *fmt = v4l2_subdev_state_get_format(state, 0);

	fmt->width = GW1_WIDTH;
	fmt->height = GW1_HEIGHT;
	fmt->code = GW1_CODE;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	return 0;
}

static int gw1_enum_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index)
		return -EINVAL;
	code->code = GW1_CODE;
	return 0;
}

static int gw1_fmt(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
		   struct v4l2_subdev_format *format)
{
	struct v4l2_mbus_framefmt *fmt = v4l2_subdev_state_get_format(state, 0);
	bool hd = format->format.width <= 1920;

	if (format->which == V4L2_SUBDEV_FORMAT_ACTIVE && to_gw1(sd)->ready)
		return -EBUSY;
	fmt->width = hd ? 1920 : GW1_WIDTH;
	fmt->height = hd ? 1080 : GW1_HEIGHT;
	format->format = *fmt;
	return 0;
}

static int gw1_enum_size(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			 struct v4l2_subdev_frame_size_enum *size)
{
	if (size->index > 1 || size->code != GW1_CODE)
		return -EINVAL;
	size->min_width = size->max_width = size->index ? 1920 : GW1_WIDTH;
	size->min_height = size->max_height = size->index ? 1080 : GW1_HEIGHT;
	return 0;
}

static const struct v4l2_subdev_video_ops gw1_video = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops gw1_pads = {
	.enum_mbus_code = gw1_enum_code,
	.enum_frame_size = gw1_enum_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = gw1_fmt,
	.enable_streams = gw1_start,
	.disable_streams = gw1_stop,
};

static const struct v4l2_subdev_ops gw1_ops = {
	.video = &gw1_video,
	.pad = &gw1_pads,
};

static const struct v4l2_subdev_internal_ops gw1_internal = {
	.init_state = gw1_init_state,
};

static const struct media_entity_operations gw1_entity = {
	.link_validate = v4l2_subdev_link_validate,
};

static int gw1_probe(struct i2c_client *client)
{
	static const s64 freq[] = { 2496000000LL };
	static const char * const patterns[] = { "Disabled", "Solid", "Color Bars" };
	struct device *dev = &client->dev;
	struct v4l2_ctrl *link;
	struct gw1 *g;
	u64 id;
	int ret;

	g = devm_kzalloc(dev, sizeof(*g), GFP_KERNEL);
	if (!g)
		return -ENOMEM;
	g->clk = devm_clk_get(dev, NULL);
	if (IS_ERR(g->clk))
		return PTR_ERR(g->clk);
	if (clk_get_rate(g->clk) != 19200000)
		return dev_err_probe(dev, -EINVAL, "Expected 19.2 MHz MCLK\n");
	g->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(g->reset))
		return PTR_ERR(g->reset);
	g->io = devm_regulator_get(dev, "vddio");
	if (IS_ERR(g->io))
		return PTR_ERR(g->io);
	g->analog = devm_regulator_get(dev, "vdda");
	if (IS_ERR(g->analog))
		return PTR_ERR(g->analog);
	g->map = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(g->map))
		return PTR_ERR(g->map);
	ret = gw1_on(g);
	if (ret)
		return ret;
	ret = cci_read(g->map, CCI_REG16(0), &id, NULL);
	gw1_off(g);
	if (ret)
		return dev_err_probe(dev, ret, "Sensor ID read failed\n");
	if (id != 0x0971)
		return dev_err_probe(dev, -ENODEV, "Unexpected ID %#llx\n", id);

	v4l2_i2c_subdev_init(&g->sd, client, &gw1_ops);
	v4l2_ctrl_handler_init(&g->controls, 5);
	link = v4l2_ctrl_new_int_menu(&g->controls, NULL, V4L2_CID_LINK_FREQ, 0, 0, freq);
	if (link)
		link->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	v4l2_ctrl_new_std(&g->controls, NULL, V4L2_CID_PIXEL_RATE,
			  1707264000, 1707264000, 1, 1707264000);
	v4l2_ctrl_new_std(&g->controls, &gw1_controls, V4L2_CID_EXPOSURE,
			  8, 3550, 1, 900);
	v4l2_ctrl_new_std(&g->controls, &gw1_controls, V4L2_CID_ANALOGUE_GAIN,
			  1, 16, 1, 1);
	v4l2_ctrl_new_std_menu_items(&g->controls, &gw1_controls,
				     V4L2_CID_TEST_PATTERN, 2, 0, 0, patterns);
	ret = g->controls.error;
	if (ret)
		goto controls;
	g->sd.ctrl_handler = &g->controls;
	g->sd.state_lock = g->controls.lock;
	g->sd.internal_ops = &gw1_internal;
	g->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	g->sd.entity.ops = &gw1_entity;
	g->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	g->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&g->sd.entity, 1, &g->pad);
	if (ret)
		goto controls;
	ret = v4l2_subdev_init_finalize(&g->sd);
	if (ret)
		goto entity;
	ret = v4l2_async_register_subdev_sensor(&g->sd);
	if (!ret) {
		dev_info(dev, "S5KGW1 %#llx detected\n", id);
		return 0;
	}
	v4l2_subdev_cleanup(&g->sd);
entity:
	media_entity_cleanup(&g->sd.entity);
controls:
	v4l2_ctrl_handler_free(&g->controls);
	return ret;
}

static void gw1_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct gw1 *g = to_gw1(sd);

	v4l2_async_unregister_subdev(sd);
	if (g->ready)
		gw1_off(g);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&g->controls);
}

static const struct of_device_id gw1_match[] = {
	{ .compatible = "samsung,s5kgw1" },
	{}
};
MODULE_DEVICE_TABLE(of, gw1_match);

static struct i2c_driver gw1_driver = {
	.driver = {
		.name = "s5kgw1",
		.of_match_table = gw1_match,
	},
	.probe = gw1_probe,
	.remove = gw1_remove,
};
module_i2c_driver(gw1_driver);
MODULE_FIRMWARE(GW1_FW);
MODULE_FIRMWARE(GW1_HD_FW);
MODULE_DESCRIPTION("Samsung S5KGW1 16 MP binned camera");
MODULE_LICENSE("GPL");
