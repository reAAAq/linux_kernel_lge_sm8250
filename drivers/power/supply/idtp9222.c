// SPDX-License-Identifier: GPL-2.0-only
/* LG timelm IDT P9222 wireless power receiver. SMB5 owns charge limits. */
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define P9222_OPMODE		0x4c
#define P9222_WPC		BIT(5)
#define P9222_PMA		BIT(6)
#define P9222_VADC		0x42
#define P9222_IADC		0x44

struct p9222 {
	struct power_supply *psy, *usb, *battery;
	struct gpio_desc *detached, *disable;
	struct regmap *map;
	struct delayed_work poll;
	bool present;
	bool online;
	bool hot;
};

static int p9222_get(struct power_supply *psy, enum power_supply_property prop,
		     union power_supply_propval *val)
{
	struct p9222 *rx = power_supply_get_drvdata(psy);
	__le16 raw;
	int ret;

	switch (prop) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = READ_ONCE(rx->present);
		return 0;
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = READ_ONCE(rx->online);
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		if (!READ_ONCE(rx->online))
			return -ENODATA;
		ret = regmap_bulk_read(rx->map, prop == POWER_SUPPLY_PROP_VOLTAGE_NOW ?
				       P9222_VADC : P9222_IADC, &raw, sizeof(raw));
		if (ret)
			return ret;
		val->intval = le16_to_cpu(raw) * 1000;
		return 0;
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property p9222_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
};

static const struct power_supply_desc p9222_desc = {
	.name = "idtp9222",
	.type = POWER_SUPPLY_TYPE_WIRELESS,
	.properties = p9222_props,
	.num_properties = ARRAY_SIZE(p9222_props),
	.get_property = p9222_get,
};

static void p9222_poll(struct work_struct *work)
{
	struct p9222 *rx = container_of(to_delayed_work(work), struct p9222, poll);
	union power_supply_propval temp, usb;
	bool inhibit = true, online = false, present;
	unsigned int mode;
	int detached;

	detached = gpiod_get_value_cansleep(rx->detached);
	present = detached == 0;

	/* LG specifies a 45 C cutoff. Fail closed on a missing reading. */
	if (detached >= 0 &&
	    !power_supply_get_property(rx->usb, POWER_SUPPLY_PROP_ONLINE, &usb) &&
	    !power_supply_get_property(rx->battery, POWER_SUPPLY_PROP_TEMP, &temp)) {
		if (temp.intval >= 450)
			rx->hot = true;
		else if (temp.intval < 420)
			rx->hot = false;
		inhibit = usb.intval || rx->hot || temp.intval <= 0;
	}
	gpiod_set_value_cansleep(rx->disable, inhibit);
	if (present && !inhibit && !regmap_read(rx->map, P9222_OPMODE, &mode))
		online = mode != 0xff && (mode & (P9222_WPC | P9222_PMA));

	if (present != rx->present || online != rx->online) {
		WRITE_ONCE(rx->present, present);
		WRITE_ONCE(rx->online, online);
		power_supply_changed(rx->psy);
	}
	schedule_delayed_work(&rx->poll, msecs_to_jiffies(present ? 1000 : 5000));
}

static irqreturn_t p9222_event(int irq, void *data)
{
	struct p9222 *rx = data;

	mod_delayed_work(system_wq, &rx->poll, msecs_to_jiffies(80));
	return IRQ_HANDLED;
}

static void p9222_disable(void *data)
{
	struct p9222 *rx = data;

	disable_delayed_work_sync(&rx->poll);
	gpiod_set_value_cansleep(rx->disable, 1);
}

static int p9222_suspend(struct device *dev)
{
	p9222_disable(dev_get_drvdata(dev));
	return 0;
}

static int p9222_resume(struct device *dev)
{
	struct p9222 *rx = dev_get_drvdata(dev);

	enable_delayed_work(&rx->poll);
	schedule_delayed_work(&rx->poll, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(p9222_pm_ops, p9222_suspend, p9222_resume);

static const struct regmap_config p9222_map = {
	.reg_bits = 16,
	.reg_format_endian = REGMAP_ENDIAN_BIG,
	.val_bits = 8,
};

static int p9222_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config cfg = { .fwnode = dev_fwnode(dev) };
	struct p9222 *rx;
	int irq, ret;

	rx = devm_kzalloc(dev, sizeof(*rx), GFP_KERNEL);
	if (!rx)
		return -ENOMEM;
	rx->map = devm_regmap_init_i2c(client, &p9222_map);
	if (IS_ERR(rx->map))
		return PTR_ERR(rx->map);
	rx->usb = devm_power_supply_get_by_reference(dev, "usb-supply");
	if (IS_ERR_OR_NULL(rx->usb))
		return rx->usb ? PTR_ERR(rx->usb) : -EPROBE_DEFER;
	rx->battery = devm_power_supply_get_by_reference(dev, "battery-supply");
	if (IS_ERR_OR_NULL(rx->battery))
		return rx->battery ? PTR_ERR(rx->battery) : -EPROBE_DEFER;

	rx->detached = devm_gpiod_get(dev, "detached", GPIOD_IN);
	if (IS_ERR(rx->detached))
		return dev_err_probe(dev, PTR_ERR(rx->detached), "No pad detect\n");
	rx->disable = devm_gpiod_get(dev, "disable", GPIOD_OUT_HIGH);
	if (IS_ERR(rx->disable))
		return dev_err_probe(dev, PTR_ERR(rx->disable), "No inhibit pin\n");
	INIT_DELAYED_WORK(&rx->poll, p9222_poll);
	i2c_set_clientdata(client, rx);
	cfg.drv_data = rx;
	rx->psy = devm_power_supply_register(dev, &p9222_desc, &cfg);
	if (IS_ERR(rx->psy))
		return PTR_ERR(rx->psy);
	ret = devm_add_action_or_reset(dev, p9222_disable, rx);
	if (ret)
		return ret;
	irq = gpiod_to_irq(rx->detached);
	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(dev, irq, NULL, p9222_event,
					IRQF_ONESHOT | IRQF_TRIGGER_RISING |
					IRQF_TRIGGER_FALLING, dev_name(dev), rx);
	if (ret)
		return ret;
	schedule_delayed_work(&rx->poll, 0);
	return 0;
}

static const struct of_device_id p9222_match[] = {
	{ .compatible = "idt,p9222" },
	{}
};
MODULE_DEVICE_TABLE(of, p9222_match);

static struct i2c_driver p9222_driver = {
	.driver = {
		.name = "idtp9222",
		.of_match_table = p9222_match,
		.pm = pm_sleep_ptr(&p9222_pm_ops),
	},
	.probe = p9222_probe,
};
module_i2c_driver(p9222_driver);
MODULE_DESCRIPTION("IDT P9222 wireless power receiver");
MODULE_LICENSE("GPL");
