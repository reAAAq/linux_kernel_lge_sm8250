// SPDX-License-Identifier: GPL-2.0-only
/* DW7800 haptic controller, LG timelm hardware configuration. */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/workqueue.h>

#define DW7800_ID		0x00
#define DW7800_FIFO_LEVEL	0x03
#define DW7800_DATA		0x04
#define DW7800_SW_RESET		0x05
#define DW7800_TIMING		0x06
#define DW7800_LDO		0x07
#define DW7800_HW_RESET_DISABLE	0x08

struct dw7800 {
	struct i2c_client *client;
	struct work_struct work;
	unsigned int magnitude;
};

static int dw7800_init(struct dw7800 *dw)
{
	/* LG's 8 kHz streaming mode, 10 ms FIFO timeout, 3 V actuator. */
	static const u8 config[][2] = {
		{ DW7800_SW_RESET, 1 },
		{ DW7800_TIMING, 0x20 },
		{ DW7800_LDO, 9 },
		{ DW7800_HW_RESET_DISABLE, 0 },
	};
	int i, ret;

	usleep_range(5000, 5500);
	for (i = 0; i < ARRAY_SIZE(config); i++) {
		ret = i2c_smbus_write_byte_data(dw->client, config[i][0], config[i][1]);
		if (ret < 0)
			return ret;
		usleep_range(1000, 1500);
	}
	return 0;
}

static void dw7800_work(struct work_struct *work)
{
	struct dw7800 *dw = container_of(work, struct dw7800, work);
	/* One balanced 174 Hz cycle. End only at a cycle boundary. */
	static const s8 half[] = {
		0, 12, 24, 35, 46, 56, 64, 72, 78, 83, 86, 88,
		88, 86, 83, 78, 72, 64, 56, 46, 35, 24, 12,
	};
	u8 buf[1 + 2 * ARRAY_SIZE(half)] = { DW7800_DATA };
	unsigned int magnitude;
	int i, ret;

	while ((magnitude = READ_ONCE(dw->magnitude))) {
		ret = i2c_smbus_read_byte_data(dw->client, DW7800_FIFO_LEVEL);
		if (ret < 0)
			goto error;
		if (ret <= 40) {
			for (i = 0; i < ARRAY_SIZE(half); i++) {
				buf[i + 1] = half[i] * magnitude / 65535;
				buf[i + 1 + ARRAY_SIZE(half)] = -buf[i + 1];
			}
			ret = i2c_master_send(dw->client, buf, sizeof(buf));
			if (ret != sizeof(buf))
				goto error;
		}
		usleep_range(2500, 3000);
	}
	/* Hardware goes idle on FIFO timeout. */
	return;
error:
	dev_err_ratelimited(&dw->client->dev, "FIFO transfer failed: %d\n", ret);
}

static int dw7800_play(struct input_dev *input, void *data, struct ff_effect *fx)
{
	struct dw7800 *dw = data;
	unsigned int mag = max(fx->u.rumble.strong_magnitude,
			       fx->u.rumble.weak_magnitude);

	WRITE_ONCE(dw->magnitude, mag);
	if (mag)
		queue_work(system_highpri_wq, &dw->work);
	return 0;
}

static void dw7800_stop(struct dw7800 *dw)
{
	WRITE_ONCE(dw->magnitude, 0);
	cancel_work_sync(&dw->work);
}

static void dw7800_close(struct input_dev *input)
{
	dw7800_stop(input_get_drvdata(input));
}

static int dw7800_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct input_dev *input;
	struct dw7800 *dw;
	int ret;

	ret = i2c_smbus_read_byte_data(client, DW7800_ID);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Cannot read chip ID\n");
	if (ret != 0xf8)
		return -ENODEV;

	dw = devm_kzalloc(dev, sizeof(*dw), GFP_KERNEL);
	input = devm_input_allocate_device(dev);
	if (!dw || !input)
		return -ENOMEM;
	dw->client = client;
	i2c_set_clientdata(client, dw);
	INIT_WORK(&dw->work, dw7800_work);
	ret = dw7800_init(dw);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot initialize actuator\n");

	input->name = "DW7800 vibrator";
	input->id.bustype = BUS_I2C;
	input->close = dw7800_close;
	input_set_drvdata(input, dw);
	input_set_capability(input, EV_FF, FF_RUMBLE);
	ret = input_ff_create_memless(input, dw, dw7800_play);
	if (ret)
		return ret;
	return input_register_device(input);
}

static int dw7800_suspend(struct device *dev)
{
	dw7800_stop(dev_get_drvdata(dev));
	return 0;
}

static int dw7800_resume(struct device *dev)
{
	return dw7800_init(dev_get_drvdata(dev));
}

static DEFINE_SIMPLE_DEV_PM_OPS(dw7800_pm_ops, dw7800_suspend, dw7800_resume);

static const struct of_device_id dw7800_of_match[] = {
	{ .compatible = "dongwoon,dw7800" },
	{}
};
MODULE_DEVICE_TABLE(of, dw7800_of_match);

static struct i2c_driver dw7800_driver = {
	.driver = {
		.name = "dw7800",
		.of_match_table = dw7800_of_match,
		.pm = pm_sleep_ptr(&dw7800_pm_ops),
	},
	.probe = dw7800_probe,
};
module_i2c_driver(dw7800_driver);

MODULE_DESCRIPTION("Dongwoon DW7800 haptic controller");
MODULE_LICENSE("GPL");
