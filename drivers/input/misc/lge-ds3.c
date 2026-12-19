// SPDX-License-Identifier: GPL-2.0-only
/* LG Dual Screen 3 accessory identification. Does not switch accessory power. */
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/gpio/consumer.h>
#include <linux/iio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/workqueue.h>

struct ds3 {
	struct device *dev;
	struct input_dev *input;
	struct gpio_desc *hall;
	struct iio_channel *id;
	struct regulator *pullup;
	struct delayed_work detect;
};

static void ds3_detect(struct work_struct *work)
{
	struct ds3 *ds = container_of(to_delayed_work(work), struct ds3, detect);
	bool attached = false;
	int uv, ret, i;

	ret = gpiod_get_value_cansleep(ds->hall);
	if (ret < 0)
		return;
	if (ret) {
		ret = regulator_enable(ds->pullup);
		if (ret) {
			dev_err_ratelimited(ds->dev, "Accessory ID power failed: %d\n", ret);
			return;
		}
		msleep(50);
		for (i = 0; i < 3; i++) {
			ret = iio_read_channel_processed(ds->id, &uv);
			/* QCOM ADC5 reports microvolts. Check the original DS3 ID window. */
			if (!ret && uv >= 500000 && uv <= 850000) {
				attached = gpiod_get_value_cansleep(ds->hall) == 1;
				break;
			}
			msleep(20);
		}
		regulator_disable(ds->pullup);
	}
	input_report_switch(ds->input, SW_DOCK, attached);
	input_sync(ds->input);
}

static irqreturn_t ds3_irq(int irq, void *data)
{
	struct ds3 *ds = data;

	mod_delayed_work(system_freezable_wq, &ds->detect, msecs_to_jiffies(200));
	return IRQ_HANDLED;
}

static int ds3_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ds3 *ds;
	int irq, ret;

	ds = devm_kzalloc(dev, sizeof(*ds), GFP_KERNEL);
	if (!ds)
		return -ENOMEM;
	ds->dev = dev;
	ds->hall = devm_gpiod_get(dev, "hall", GPIOD_IN);
	if (IS_ERR(ds->hall))
		return dev_err_probe(dev, PTR_ERR(ds->hall), "No Hall input\n");
	ds->pullup = devm_regulator_get(dev, "acc");
	if (IS_ERR(ds->pullup))
		return dev_err_probe(dev, PTR_ERR(ds->pullup), "No ID supply\n");
	ds->id = devm_iio_channel_get(dev, "accessory-id");
	if (IS_ERR(ds->id))
		return dev_err_probe(dev, PTR_ERR(ds->id), "No accessory ADC\n");
	ds->input = devm_input_allocate_device(dev);
	if (!ds->input)
		return -ENOMEM;
	ds->input->name = "LG Dual Screen accessory";
	ds->input->id.bustype = BUS_HOST;
	input_set_capability(ds->input, EV_SW, SW_DOCK);
	ret = input_register_device(ds->input);
	if (ret)
		return ret;
	ret = devm_delayed_work_autocancel(dev, &ds->detect, ds3_detect);
	if (ret)
		return ret;
	irq = gpiod_to_irq(ds->hall);
	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(dev, irq, NULL, ds3_irq,
					IRQF_ONESHOT | IRQF_TRIGGER_RISING |
					IRQF_TRIGGER_FALLING, dev_name(dev), ds);
	if (ret)
		return ret;
	queue_delayed_work(system_freezable_wq, &ds->detect, 0);
	return 0;
}

static const struct of_device_id ds3_match[] = {
	{ .compatible = "lge,timelm-ds3" },
	{}
};
MODULE_DEVICE_TABLE(of, ds3_match);

static struct platform_driver ds3_driver = {
	.probe = ds3_probe,
	.driver = {
		.name = "lge-ds3",
		.of_match_table = ds3_match,
	},
};
module_platform_driver(ds3_driver);
MODULE_DESCRIPTION("LG Dual Screen 3 Hall and analog ID detection");
MODULE_LICENSE("GPL");
