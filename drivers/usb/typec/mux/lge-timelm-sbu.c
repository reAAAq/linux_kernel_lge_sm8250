// SPDX-License-Identifier: GPL-2.0-only
/* LG V60 SBU routing. Only the idle and DisplayPort AUX paths are supported. */
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/usb/typec_dp.h>
#include <linux/usb/typec_mux.h>

struct timelm_sbu {
	struct gpio_desc *enable;
	struct gpio_desc *aux;
	struct gpio_desc *uart;
	struct typec_mux_dev *mux;
	struct mutex lock;
	bool active;
};

static void timelm_sbu_route(struct timelm_sbu *sbu, bool active)
{
	guard(mutex)(&sbu->lock);
	if (sbu->active == active)
		return;

	/* Isolate the lines before changing the LG board switch. */
	gpiod_set_value_cansleep(sbu->enable, 0);
	gpiod_set_value_cansleep(sbu->uart, 0);
	gpiod_set_value_cansleep(sbu->aux, active);
	if (active)
		gpiod_set_value_cansleep(sbu->enable, 1);
	sbu->active = active;
}

static int timelm_sbu_set(struct typec_mux_dev *mux, struct typec_mux_state *state)
{
	struct timelm_sbu *sbu = typec_mux_get_drvdata(mux);
	bool dp = state->alt && state->alt->svid == USB_TYPEC_DP_SID;

	/* QMP controls orientation. The board GPIOs only gate AUX. */
	timelm_sbu_route(sbu, dp && (state->mode == TYPEC_DP_STATE_C ||
				     state->mode == TYPEC_DP_STATE_D ||
				     state->mode == TYPEC_DP_STATE_E));
	return 0;
}

static int timelm_sbu_probe(struct platform_device *pdev)
{
	struct typec_mux_desc desc = { };
	struct device *dev = &pdev->dev;
	struct timelm_sbu *sbu;

	sbu = devm_kzalloc(dev, sizeof(*sbu), GFP_KERNEL);
	if (!sbu)
		return -ENOMEM;
	mutex_init(&sbu->lock);
	sbu->enable = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(sbu->enable))
		return dev_err_probe(dev, PTR_ERR(sbu->enable), "SBU output enable\n");
	sbu->uart = devm_gpiod_get(dev, "uart-select", GPIOD_OUT_LOW);
	if (IS_ERR(sbu->uart))
		return dev_err_probe(dev, PTR_ERR(sbu->uart), "SBU UART select\n");
	sbu->aux = devm_gpiod_get(dev, "aux-select", GPIOD_OUT_LOW);
	if (IS_ERR(sbu->aux))
		return dev_err_probe(dev, PTR_ERR(sbu->aux), "SBU AUX select\n");

	platform_set_drvdata(pdev, sbu);
	desc.drvdata = sbu;
	desc.fwnode = dev_fwnode(dev);
	desc.set = timelm_sbu_set;
	sbu->mux = typec_mux_register(dev, &desc);
	return PTR_ERR_OR_ZERO(sbu->mux);
}

static void timelm_sbu_shutdown(struct platform_device *pdev)
{
	timelm_sbu_route(platform_get_drvdata(pdev), false);
}

static void timelm_sbu_remove(struct platform_device *pdev)
{
	struct timelm_sbu *sbu = platform_get_drvdata(pdev);

	typec_mux_unregister(sbu->mux);
	timelm_sbu_shutdown(pdev);
}

static const struct of_device_id timelm_sbu_ids[] = {
	{ .compatible = "lge,timelm-sbu" },
	{ }
};
MODULE_DEVICE_TABLE(of, timelm_sbu_ids);

static struct platform_driver timelm_sbu_driver = {
	.probe = timelm_sbu_probe,
	.remove = timelm_sbu_remove,
	.shutdown = timelm_sbu_shutdown,
	.driver = {
		.name = "lge-timelm-sbu",
		.of_match_table = timelm_sbu_ids,
	},
};
module_platform_driver(timelm_sbu_driver);

MODULE_DESCRIPTION("LG V60 USB Type-C DisplayPort AUX mux");
MODULE_LICENSE("GPL");
