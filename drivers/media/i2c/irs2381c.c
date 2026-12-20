// SPDX-License-Identifier: GPL-2.0-only
/* Infineon IRS2381C passive receiver identification. No emitter control. */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-cci.h>

static int irs2381c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct regulator *io, *core;
	struct gpio_desc *reset;
	struct regmap *map;
	struct clk *clk;
	u64 id;
	int ret;

	map = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(map))
		return PTR_ERR(map);
	reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(reset))
		return PTR_ERR(reset);
	clk = devm_clk_get(dev, NULL);
	if (IS_ERR(clk))
		return PTR_ERR(clk);
	io = devm_regulator_get(dev, "vddio");
	if (IS_ERR(io))
		return PTR_ERR(io);
	core = devm_regulator_get(dev, "vddd");
	if (IS_ERR(core))
		return PTR_ERR(core);

	ret = regulator_enable(io);
	if (ret)
		return ret;
	ret = regulator_enable(core);
	if (ret)
		goto disable_io;
	usleep_range(10000, 11000);
	ret = clk_prepare_enable(clk);
	if (ret)
		goto disable_core;
	usleep_range(1000, 1500);
	gpiod_set_value_cansleep(reset, 0);
	msleep(100);
	ret = cci_read(map, CCI_REG16(0xa837), &id, NULL);
	gpiod_set_value_cansleep(reset, 1);
	usleep_range(1000, 1500);
	clk_disable_unprepare(clk);
	if (!ret) {
		if (id != 0x4e && id != 0x5f && id != 0x6d)
			ret = dev_err_probe(dev, -ENODEV, "Unknown receiver ID %#llx\n", id);
		else
			dev_info(dev, "IRS2381C receiver %#llx, illumination disabled\n", id);
	}
disable_core:
	regulator_disable(core);
disable_io:
	regulator_disable(io);
	return ret;
}

static const struct of_device_id irs2381c_match[] = {
	{ .compatible = "infineon,irs2381c" },
	{}
};
MODULE_DEVICE_TABLE(of, irs2381c_match);

static struct i2c_driver irs2381c_driver = {
	.driver = {
		.name = "irs2381c",
		.of_match_table = irs2381c_match,
	},
	.probe = irs2381c_probe,
};
module_i2c_driver(irs2381c_driver);
MODULE_DESCRIPTION("Infineon IRS2381C passive identification");
MODULE_LICENSE("GPL");
