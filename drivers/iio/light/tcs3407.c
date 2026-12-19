// SPDX-License-Identifier: GPL-2.0-only
/* ams TCS3407 and TMD4907 direct-mode clear and RGB channels. */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/module.h>
#include <linux/regmap.h>

#define TCS3407_ENABLE	0x80
#define TCS3407_PON	BIT(0)
#define TCS3407_AEN	BIT(1)
#define TCS3407_ATIME	0x81
#define TCS3407_REV	0x91
#define TCS3407_ID	0x92
#define TCS3407_DATA	0x95
#define TCS3407_ASTEP	0xca

struct tcs3407 {
	struct mutex lock;
	struct regmap *map;
};

static int tcs3407_read_raw(struct iio_dev *indio, const struct iio_chan_spec *chan,
			    int *val, int *val2, long mask)
{
	struct tcs3407 *als = iio_priv(indio);
	struct regmap *map = als->map;
	__le16 raw[4];
	int ret, off;

	if (mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;

	guard(mutex)(&als->lock);
	ret = regmap_write(map, TCS3407_ENABLE, TCS3407_PON);
	if (ret)
		return ret;
	usleep_range(3000, 4000);
	/* 18 integration steps of 1000 ticks, approximately 50 ms. */
	ret = regmap_write(map, TCS3407_ASTEP, 0xe7);
	if (!ret)
		ret = regmap_write(map, TCS3407_ASTEP + 1, 0x03);
	if (!ret)
		ret = regmap_write(map, TCS3407_ATIME, 17);
	if (!ret)
		ret = regmap_write(map, TCS3407_ENABLE, TCS3407_PON | TCS3407_AEN);
	if (!ret) {
		/* Read DATA0 first to latch the remaining ADC channels. */
		msleep(110);
		ret = regmap_bulk_read(map, TCS3407_DATA, raw, sizeof(raw));
	}
	off = regmap_write(map, TCS3407_ENABLE, 0);
	if (ret || off)
		return ret ? ret : off;
	*val = le16_to_cpu(raw[chan->address / 2]);
	return IIO_VAL_INT;
}

static const struct iio_info tcs3407_info = {
	.read_raw = tcs3407_read_raw,
};

#define TCS3407_CHAN(color, offset) {				\
	.type = IIO_INTENSITY,					\
	.modified = 1,						\
	.channel2 = IIO_MOD_LIGHT_##color,			\
	.address = offset,					\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),		\
}

static const struct iio_chan_spec tcs3407_channels[] = {
	TCS3407_CHAN(CLEAR, 0),
	TCS3407_CHAN(RED, 2),
	TCS3407_CHAN(GREEN, 4),
	TCS3407_CHAN(BLUE, 6),
};

static const struct regmap_config tcs3407_map = {
	.reg_bits = 8,
	.val_bits = 8,
};

static int tcs3407_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct iio_dev *indio;
	struct tcs3407 *als;
	unsigned int id, rev;
	int ret;

	indio = devm_iio_device_alloc(dev, sizeof(*als));
	if (!indio)
		return -ENOMEM;
	als = iio_priv(indio);
	als->map = devm_regmap_init_i2c(client, &tcs3407_map);
	if (IS_ERR(als->map))
		return PTR_ERR(als->map);
	ret = regmap_read(als->map, TCS3407_ID, &id);
	if (!ret)
		ret = regmap_read(als->map, TCS3407_REV, &rev);
	if (ret)
		return dev_err_probe(dev, ret, "Unable to read device ID\n");
	if (id != 0x18)
		return -ENODEV;
	switch (rev) {
	case 0x51:
	case 0x01:
		indio->name = "tcs3407";
		break;
	case 0x53:
	case 0x48:
		indio->name = "tmd4907";
		break;
	default:
		return dev_err_probe(dev, -ENODEV, "Unknown revision %#x\n", rev);
	}
	mutex_init(&als->lock);
	indio->info = &tcs3407_info;
	indio->modes = INDIO_DIRECT_MODE;
	indio->channels = tcs3407_channels;
	indio->num_channels = ARRAY_SIZE(tcs3407_channels);
	return devm_iio_device_register(dev, indio);
}

static const struct of_device_id tcs3407_match[] = {
	{ .compatible = "ams,tcs3407" },
	{ .compatible = "ams,tmd4907" },
	{}
};
MODULE_DEVICE_TABLE(of, tcs3407_match);

static struct i2c_driver tcs3407_driver = {
	.driver = {
		.name = "tcs3407",
		.of_match_table = tcs3407_match,
	},
	.probe = tcs3407_probe,
};
module_i2c_driver(tcs3407_driver);
MODULE_DESCRIPTION("ams TCS3407/TMD4907 ambient light sensor");
MODULE_LICENSE("GPL");
