// SPDX-License-Identifier: GPL-2.0-only
/*
 * NXP TFA9878 N1A1, limited-gain stereo playback on LG timelm.
 * Only the two-slot 48 kHz interface is supported. Never select boost,
 * unlock the device, change calibration or write protected registers.
 */
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define TFA_SYS		0x00
#define TFA_PWDN	BIT(0)
#define TFA_AMPE	BIT(3)
#define TFA_DCA		BIT(4)
#define TFA_CFG		0x01
#define TFA_MANSCONF	BIT(2)
#define TFA_REV		0x03
#define TFA_STATUS	0x10
#define TFA_CLKS	BIT(6)
#define TFA_OTDS	BIT(2)
#define TFA_OCDS	BIT(3)
#define TFA_UVDS	BIT(4)
#define TFA_MANALARM	BIT(5)
#define TFA_NOCLK	BIT(8)
#define TFA_BODNOK	BIT(9)
#define TFA_TDMERR	BIT(10)
#define TFA_OK		(TFA_CLKS | TFA_OTDS | TFA_UVDS)
#define TFA_FAULT	(TFA_OCDS | TFA_MANALARM | TFA_NOCLK | TFA_BODNOK | TFA_TDMERR)
#define TFA_OVDS	BIT(8)
#define TFA_STATE	0x13
#define TFA_OPERATING	BIT(15)
#define TFA_LEVEL	0x52
#define TFA_GAIN	GENMASK(12, 5)
#define TFA_TDM		0x20
#define TFA_MTPEX	BIT(1)
#define TFA_MTP		0xf0

struct tfa9878 {
	struct regmap *map;
	struct delayed_work monitor;
	u32 slot;
};

static int tfa9878_off(struct tfa9878 *tfa)
{
	struct regmap *map = tfa->map;
	int err, ret;

	err = regmap_update_bits(map, TFA_LEVEL, TFA_GAIN, 0);
	usleep_range(1000, 1500);
	ret = regmap_update_bits(map, TFA_SYS, TFA_PWDN | TFA_AMPE | TFA_DCA,
				 TFA_PWDN);
	if (ret)
		return ret;
	return err;
}

static int tfa9878_health(struct tfa9878 *tfa)
{
	unsigned int status, state;
	int ret;

	ret = regmap_read(tfa->map, TFA_STATUS, &status);
	if (ret)
		return ret;
	ret = regmap_read(tfa->map, TFA_STATE, &state);
	if (ret)
		return ret;

	/* OTDS, UVDS and OVDS read high in normal operation on N1A1. */
	if ((status & (TFA_OK | TFA_FAULT)) != TFA_OK ||
	    (state & (TFA_OPERATING | TFA_OVDS)) != (TFA_OPERATING | TFA_OVDS)) {
		dev_err_ratelimited(regmap_get_device(tfa->map),
				    "Fault: status %#x state %#x\n", status, state);
		return -EIO;
	}
	return 0;
}

static void tfa9878_monitor(struct work_struct *work)
{
	struct tfa9878 *tfa = container_of(to_delayed_work(work),
					  struct tfa9878, monitor);
	int ret;

	ret = tfa9878_health(tfa);
	if (ret) {
		/* Leave this channel off until the next explicit unmute. */
		int err = tfa9878_off(tfa);

		dev_err_ratelimited(regmap_get_device(tfa->map),
				    "Playback fault %d, shutdown result %d\n", ret, err);
		return;
	}
	schedule_delayed_work(&tfa->monitor, msecs_to_jiffies(100));
}

static int tfa9878_mute(struct snd_soc_dai *dai, int mute, int direction)
{
	struct tfa9878 *tfa = snd_soc_component_get_drvdata(dai->component);
	struct regmap *map = tfa->map;
	unsigned int status;
	int ret;

	cancel_delayed_work_sync(&tfa->monitor);
	if (mute)
		return tfa9878_off(tfa);

	ret = regmap_update_bits(map, TFA_CFG, TFA_MANSCONF, TFA_MANSCONF);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, TFA_SYS, TFA_PWDN | TFA_AMPE | TFA_DCA, 0);
	if (ret)
		goto stop;
	ret = regmap_read_poll_timeout(map, TFA_STATUS, status,
				       status & TFA_CLKS, 1000, 50000);
	if (ret)
		goto stop;

	ret = regmap_update_bits(map, TFA_SYS, TFA_AMPE, TFA_AMPE);
	if (ret)
		goto stop;
	ret = regmap_read_poll_timeout(map, TFA_STATE, status,
				       status & TFA_OPERATING, 1000, 50000);
	if (ret)
		goto stop;
	ret = tfa9878_health(tfa);
	if (ret)
		goto stop;
	/* Limit gain to 16 steps, far below the 0xc3 factory music setting. */
	ret = regmap_update_bits(map, TFA_LEVEL, TFA_GAIN, 16 << 5);
	if (!ret) {
		schedule_delayed_work(&tfa->monitor, msecs_to_jiffies(100));
		return 0;
	}
stop:
	tfa9878_off(tfa);
	dev_err_ratelimited(dai->dev, "Amplifier startup failed: %d\n", ret);
	return ret;
}

static int tfa9878_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params, struct snd_soc_dai *dai)
{
	struct tfa9878 *tfa = snd_soc_component_get_drvdata(dai->component);
	struct regmap *map = tfa->map;
	unsigned int v;
	int i, ret;
	/* 64 BCLK/frame, 32 bits/slot, LG stereo profile with DCDC off. */
	const struct {
		u8 reg;
		u16 mask;
		u16 bits;
	} config[] = {
		{ 0x02, 0x07ff, 0x0628 },
		/* LG N1A1 stereo profile: BCLK reference, no FS sync. */
		{ 0x04, 0x0103, 0x0001 },
		{ 0x20, 0xf01f, 0x2002 },
		{ 0x21, 0x01f0, 0x01f0 },
		{ 0x22, 0x007c, 0x007c },
		/* Both amps listen on SD1. Leave the shared SD0 return bus idle. */
		{ 0x23, 0x001b, 0x0001 },
		{ 0x26, 0x00ff, tfa->slot | ((1 - tfa->slot) << 4) },
		{ 0x5f, 0x03c0, 0x0380 },
		/* LG stereobypass idle, low noise and low power selections. */
		{ 0x60, 0xc000, 0x4000 },
		{ 0x62, 0xc000, 0x0000 },
		{ 0x64, 0xc000, 0x4000 },
		{ TFA_TDM, BIT(0), BIT(0) },
	};

	if (params_rate(params) != 48000 || params_channels(params) != 2 ||
	    params_format(params) != SNDRV_PCM_FORMAT_S24_LE)
		return -EINVAL;

	cancel_delayed_work_sync(&tfa->monitor);
	ret = tfa9878_off(tfa);
	if (ret)
		return ret;
	ret = regmap_read(map, TFA_MTP, &v);
	if (ret)
		return ret;
	if (!(v & TFA_MTPEX))
		return dev_err_probe(dai->dev, -ENODATA, "Missing speaker calibration\n");

	for (i = 0; i < ARRAY_SIZE(config); i++) {
		ret = regmap_update_bits(map, config[i].reg, config[i].mask,
					 config[i].bits);
		if (ret)
			return ret;
	}
	return 0;
}

static int tfa9878_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	return fmt == (SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
		       SND_SOC_DAIFMT_CBC_CFC) ? 0 : -EINVAL;
}

static const struct snd_soc_dai_ops tfa9878_ops = {
	.set_fmt = tfa9878_fmt,
	.hw_params = tfa9878_hw_params,
	.mute_stream = tfa9878_mute,
	.no_capture_mute = 1,
};

static struct snd_soc_dai_driver tfa9878_dai = {
	.name = "tfa9878-hifi",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S24_LE,
	},
	.ops = &tfa9878_ops,
};

static const struct snd_soc_dapm_widget tfa9878_widgets[] = {
	SND_SOC_DAPM_OUTPUT("OUT"),
};

static const struct snd_soc_dapm_route tfa9878_routes[] = {
	{ "OUT", NULL, "Playback" },
};

static const struct snd_soc_component_driver tfa9878_component = {
	.dapm_widgets = tfa9878_widgets,
	.num_dapm_widgets = ARRAY_SIZE(tfa9878_widgets),
	.dapm_routes = tfa9878_routes,
	.num_dapm_routes = ARRAY_SIZE(tfa9878_routes),
	.use_pmdown_time = 0,
	.endianness = 1,
};

static const struct regmap_config tfa9878_regmap = {
	.reg_bits = 8,
	.val_bits = 16,
	.val_format_endian = REGMAP_ENDIAN_BIG,
};

static void tfa9878_shutdown(struct i2c_client *client)
{
	struct tfa9878 *tfa = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&tfa->monitor);
	tfa9878_off(tfa);
}

static int tfa9878_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct gpio_desc *rst;
	struct tfa9878 *tfa;
	unsigned int rev;
	int ret;

	tfa = devm_kzalloc(dev, sizeof(*tfa), GFP_KERNEL);
	if (!tfa)
		return -ENOMEM;
	if (device_property_read_u32(dev, "nxp,tdm-slot", &tfa->slot) ||
	    tfa->slot > 1)
		return -EINVAL;
	rst = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst), "Cannot release reset\n");
	usleep_range(5000, 5500);
	tfa->map = devm_regmap_init_i2c(client, &tfa9878_regmap);
	if (IS_ERR(tfa->map))
		return PTR_ERR(tfa->map);
	ret = devm_delayed_work_autocancel(dev, &tfa->monitor, tfa9878_monitor);
	if (ret)
		return ret;
	i2c_set_clientdata(client, tfa);
	ret = regmap_read(tfa->map, TFA_REV, &rev);
	if (ret)
		return dev_err_probe(dev, ret, "Unable to read revision\n");
	if (rev != 0x1a78)
		return -ENODEV;
	ret = tfa9878_off(tfa);
	if (ret)
		return ret;
	return devm_snd_soc_register_component(dev, &tfa9878_component,
					       &tfa9878_dai, 1);
}

static const struct of_device_id tfa9878_of_match[] = {
	{ .compatible = "nxp,tfa9878" },
	{}
};
MODULE_DEVICE_TABLE(of, tfa9878_of_match);

static struct i2c_driver tfa9878_driver = {
	.driver = {
		.name = "tfa9878",
		.of_match_table = tfa9878_of_match,
	},
	.probe = tfa9878_probe,
	.remove = tfa9878_shutdown,
	.shutdown = tfa9878_shutdown,
};
module_i2c_driver(tfa9878_driver);
MODULE_DESCRIPTION("NXP TFA9878 N1A1 stereo amplifier");
MODULE_LICENSE("GPL");
