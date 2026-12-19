// SPDX-License-Identifier: GPL-2.0-only
/* Egis ET713 power and IRQ transport. Sensor data is owned by the TEE. */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

struct et713 {
	struct gpio_desc *reset;
	struct regulator *vcc;
	int irq;
	atomic_t interrupts;
};

static ssize_t irq_count_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct et713 *fp = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", atomic_read(&fp->interrupts));
}
static DEVICE_ATTR_RO(irq_count);

static struct attribute *et713_attrs[] = {
	&dev_attr_irq_count.attr,
	NULL,
};
ATTRIBUTE_GROUPS(et713);

static irqreturn_t et713_irq(int irq, void *data)
{
	struct device *dev = data;
	struct et713 *fp = dev_get_drvdata(dev);

	atomic_inc(&fp->interrupts);
	sysfs_notify(&dev->kobj, NULL, "irq_count");
	return IRQ_HANDLED;
}

static int et713_resume(struct device *dev)
{
	struct et713 *fp = dev_get_drvdata(dev);
	int ret;

	ret = regulator_enable(fp->vcc);
	if (ret)
		return ret;
	msleep(30);
	gpiod_set_value_cansleep(fp->reset, 0);
	msleep(20);
	enable_irq(fp->irq);
	return 0;
}

static int et713_suspend(struct device *dev)
{
	struct et713 *fp = dev_get_drvdata(dev);
	int ret;

	disable_irq(fp->irq);
	gpiod_set_value_cansleep(fp->reset, 1);
	ret = regulator_disable(fp->vcc);
	if (ret) {
		gpiod_set_value_cansleep(fp->reset, 0);
		enable_irq(fp->irq);
	}
	return ret;
}

static const struct dev_pm_ops et713_pm_ops = {
	RUNTIME_PM_OPS(et713_suspend, et713_resume, NULL)
	SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
};

static int et713_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct et713 *fp;
	int ret;

	fp = devm_kzalloc(dev, sizeof(*fp), GFP_KERNEL);
	if (!fp)
		return -ENOMEM;
	fp->vcc = devm_regulator_get(dev, "vcc");
	if (IS_ERR(fp->vcc))
		return dev_err_probe(dev, PTR_ERR(fp->vcc), "No VCC\n");
	fp->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(fp->reset))
		return dev_err_probe(dev, PTR_ERR(fp->reset), "No reset\n");
	fp->irq = platform_get_irq(pdev, 0);
	if (fp->irq < 0)
		return fp->irq;
	platform_set_drvdata(pdev, fp);
	ret = devm_request_threaded_irq(dev, fp->irq, NULL, et713_irq,
					IRQF_ONESHOT | IRQF_NO_AUTOEN, dev_name(dev), dev);
	if (ret)
		return ret;
	/* Remain reset and unpowered until an explicit runtime PM request. */
	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);
	return 0;
}

static void et713_remove(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;

	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev))
		et713_suspend(dev);
}

static const struct of_device_id et713_match[] = {
	{ .compatible = "egistec,et713" },
	{}
};
MODULE_DEVICE_TABLE(of, et713_match);

static struct platform_driver et713_driver = {
	.probe = et713_probe,
	.remove = et713_remove,
	.driver = {
		.name = "et713",
		.of_match_table = et713_match,
		.dev_groups = et713_groups,
		.pm = pm_ptr(&et713_pm_ops),
	},
};
module_platform_driver(et713_driver);
MODULE_DESCRIPTION("Egis ET713 reset, power and interrupt management");
MODULE_LICENSE("GPL");
