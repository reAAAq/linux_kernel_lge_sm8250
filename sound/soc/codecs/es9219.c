// SPDX-License-Identifier: GPL-2.0-only
/* ESS ES9219C, timelm 45.1584 MHz crystal and internal LDO.
 * 48 kHz I2S, 32-bit slots, normal loads only. Never use high impedance gain.
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <sound/soc.h>

struct es9219 {
	struct regmap *map;
	struct gpio_desc *power;
	struct gpio_desc *reset;
	struct gpio_desc *mode;
	struct gpio_desc *sel;
	bool active;
};

static const struct reg_sequence es9219_start[] = {
	{ 11, 0x90 }, { 12, 0x8a }, { 13, 0 }, { 14, 0x25 },
	{ 21, 0x0d }, { 27, 0xc4 }, { 30, 0x37 }, { 31, 0x30 },
	{ 0, 0 }, { 6, 0x43 }, { 10, 2 }, { 29, 0 }, { 1, 0x80 },
	{ 15, 0xff }, { 16, 0xff }, { 3, 0x58 },
	/* LG normal-load DRE thresholds, gain and decay. */
	{ 141, 0x50 }, { 142, 0x1c }, { 143, 0xb9 }, { 144, 0x51 },
	{ 137, 0xed }, { 138, 0x15 }, { 139, 0xe5 }, { 140, 0x15 },
	{ 145, 0x0a }, { 21, 0x09 }, { 6, 0x47 },
	/* Bring up the charge pump and amplifier with both channels muted. */
	{ 48, 7 }, { 46, 0x80 }, { 32, 2 }, { 47, 8 }, { 45, 0x0c },
	{ 47, 0x68, 5000 }, { 45, 0x1c }, { 47, 0x78, 5000 },
	{ 47, 0x7a, 1000 }, { 45, 0x7c, 1000 }, { 46, 0x83, 1000 },
	{ 48, 0x47, 20000 }, { 3, 0x4c }, { 14, 0xa5 }, { 135, 0x17 },
	{ 46, 0x83, 5000 }, { 46, 0x83, 5000 }, { 46, 3, 5000 },
};

static const struct reg_sequence es9219_stop[] = {
	{ 15, 0xff }, { 16, 0xff }, { 14, 0x25, 40000 },
	{ 2, 0x34 }, { 135, 0x10, 2000 }, { 46, 0x81, 2000 },
	{ 48, 7, 3000 }, { 32, 0 }, { 46, 0x81 }, { 46, 0x80, 2000 },
	{ 32, 1, 5000 }, { 15, 0xff }, { 16, 0xff, 5000 },
	{ 14, 0 }, { 3, 0x18 }, { 48, 0x40, 5000 }, { 32, 0 },
	{ 46, 0, 10000 }, { 21, 0x0d }, { 135, 0x10 },
};

static void es9219_power(struct es9219 *ess, bool on)
{
	if (on) {
		gpiod_set_value_cansleep(ess->power, 1);
		usleep_range(1000, 1500);
		gpiod_set_value_cansleep(ess->reset, 0);
		usleep_range(1000, 1500);
	} else {
		gpiod_set_value_cansleep(ess->sel, 0);
		gpiod_set_value_cansleep(ess->reset, 1);
		usleep_range(1000, 1500);
		gpiod_set_value_cansleep(ess->power, 0);
	}
}

static int es9219_sequence(struct es9219 *ess, const struct reg_sequence *seq,
			    unsigned int n)
{
	unsigned int i;
	int ret, attempt;

	for (i = 0; i < n; i++) {
		for (attempt = 0; attempt < 3; attempt++) {
			ret = regmap_write(ess->map, seq[i].reg, seq[i].def);
			if (!ret)
				break;
			if (ret != -ENXIO && ret != -EREMOTEIO)
				break;
			msleep(50);
		}
		if (ret) {
			dev_err_ratelimited(regmap_get_device(ess->map),
					    "Write reg %u failed: %d\n", seq[i].reg, ret);
			return ret;
		}
		if (seq[i].delay_us)
			fsleep(seq[i].delay_us);
	}
	return 0;
}

static int es9219_off(struct es9219 *ess)
{
	int ret;

	if (!ess->active)
		return 0;
	ret = es9219_sequence(ess, es9219_stop, ARRAY_SIZE(es9219_stop));
	es9219_power(ess, false);
	ess->active = false;
	return ret;
}

static int es9219_mute(struct snd_soc_dai *dai, int mute, int direction)
{
	struct es9219 *ess = snd_soc_component_get_drvdata(dai->component);
	unsigned int left, right;
	int ret;

	if (mute)
		return es9219_off(ess);
	if (ess->active)
		return 0;

	es9219_power(ess, true);
	/* The board needs a second reset edge before the first PCM start. */
	gpiod_set_value_cansleep(ess->reset, 1);
	usleep_range(1000, 1500);
	gpiod_set_value_cansleep(ess->reset, 0);
	usleep_range(2000, 2500);
	ess->active = true;
	/* Reset drops the I2C interface before it can acknowledge the
	 * command. Check the ID again before sending any audio settings.
	 */
	ret = regmap_write(ess->map, 0, 1);
	if (ret && ret != -ENXIO && ret != -EREMOTEIO)
		goto fail;
	usleep_range(3000, 3500);
	ret = regmap_read(ess->map, 64, &left);
	if (ret || (left & 0xfc) != 0x8c) {
		dev_err(dai->dev, "No DAC after software reset: %d\n", ret);
		ret = ret ?: -ENODEV;
		goto fail;
	}
	ret = es9219_sequence(ess, es9219_start, ARRAY_SIZE(es9219_start));
	if (ret)
		goto fail;
	gpiod_set_value_cansleep(ess->sel, 1);
	/* Fixed -18 dB digital attenuation, in addition to the analog limit. */
	ret = regmap_write(ess->map, 15, 36);
	if (!ret)
		ret = regmap_write(ess->map, 16, 36);
	if (!ret)
		ret = regmap_read(ess->map, 15, &left);
	if (!ret)
		ret = regmap_read(ess->map, 16, &right);
	if (!ret && (left != 36 || right != 36))
		ret = -EIO;
	if (!ret) {
		dev_info_once(dai->dev, "DAC stereo volume readback verified\n");
		return 0;
	}
fail:
	es9219_off(ess);
	dev_err_ratelimited(dai->dev, "DAC startup failed: %d\n", ret);
	return ret;
}

static int es9219_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	return fmt == (SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
		       SND_SOC_DAIFMT_CBC_CFC) ? 0 : -EINVAL;
}

static const struct snd_soc_dai_ops es9219_ops = {
	.set_fmt = es9219_fmt,
	.mute_stream = es9219_mute,
	.no_capture_mute = 1,
};

static struct snd_soc_dai_driver es9219_dai = {
	.name = "es9219-hifi",
	.playback = {
		.stream_name = "DAC Playback",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S24_LE,
	},
	.ops = &es9219_ops,
};

static const struct snd_soc_dapm_widget es9219_widgets[] = {
	SND_SOC_DAPM_OUTPUT("Headphone Out"),
};

static const struct snd_soc_dapm_route es9219_routes[] = {
	{ "Headphone Out", NULL, "DAC Playback" },
};

static const struct snd_soc_component_driver es9219_component = {
	.dapm_widgets = es9219_widgets,
	.num_dapm_widgets = ARRAY_SIZE(es9219_widgets),
	.dapm_routes = es9219_routes,
	.num_dapm_routes = ARRAY_SIZE(es9219_routes),
	.use_pmdown_time = 0,
	.endianness = 1,
};

static const struct regmap_config es9219_map = {
	.reg_bits = 8,
	.val_bits = 8,
};

static int es9219_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct es9219 *ess;
	unsigned int id;
	int ret;

	ess = devm_kzalloc(dev, sizeof(*ess), GFP_KERNEL);
	if (!ess)
		return -ENOMEM;
	ess->power = devm_gpiod_get(dev, "power", GPIOD_OUT_LOW);
	if (IS_ERR(ess->power))
		return dev_err_probe(dev, PTR_ERR(ess->power), "Missing power GPIO\n");
	ess->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ess->reset))
		return dev_err_probe(dev, PTR_ERR(ess->reset), "Missing reset GPIO\n");
	ess->mode = devm_gpiod_get(dev, "mode", GPIOD_OUT_LOW);
	if (IS_ERR(ess->mode))
		return dev_err_probe(dev, PTR_ERR(ess->mode), "Missing mode GPIO\n");
	ess->sel = devm_gpiod_get(dev, "select", GPIOD_OUT_LOW);
	if (IS_ERR(ess->sel))
		return dev_err_probe(dev, PTR_ERR(ess->sel), "Missing switch GPIO\n");
	ess->map = devm_regmap_init_i2c(client, &es9219_map);
	if (IS_ERR(ess->map))
		return PTR_ERR(ess->map);
	i2c_set_clientdata(client, ess);

	es9219_power(ess, true);
	ret = regmap_read_poll_timeout(ess->map, 64, id, (id & 0xfc) == 0x8c,
				       1000, 5000);
	es9219_power(ess, false);
	if (ret == -ETIMEDOUT)
		return dev_err_probe(dev, -ENODEV, "Unsupported DAC ID %#x\n", id);
	if (ret)
		return dev_err_probe(dev, ret, "Unable to identify DAC\n");
	dev_info(dev, "ES9219C detected, status %#x\n", id);
	return devm_snd_soc_register_component(dev, &es9219_component, &es9219_dai, 1);
}

static void es9219_shutdown(struct i2c_client *client)
{
	es9219_off(i2c_get_clientdata(client));
}

static const struct of_device_id es9219_match[] = {
	{ .compatible = "ess,es9219c" },
	{}
};
MODULE_DEVICE_TABLE(of, es9219_match);

static struct i2c_driver es9219_driver = {
	.driver = {
		.name = "es9219",
		.of_match_table = es9219_match,
	},
	.probe = es9219_probe,
	.remove = es9219_shutdown,
	.shutdown = es9219_shutdown,
};
module_i2c_driver(es9219_driver);
MODULE_DESCRIPTION("ESS ES9219C stereo headphone DAC");
MODULE_LICENSE("GPL");
