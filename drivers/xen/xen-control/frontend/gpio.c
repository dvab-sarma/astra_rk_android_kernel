// SPDX-License-Identifier: GPL-2.0-only
/*
 * xen-control GPIO frontend: a standard Linux gpio_chip ("xen,gpio",
 * #gpio-cells = <2>) whose operations forward to the xen-control backend.
 * IRQ support uses a threaded irqchip, matching how slow-bus GPIO
 * expanders (e.g. gpio-pcf857x.c) already do this in this kernel -
 * xen_control_front_request() can sleep, so the real work happens
 * directly in .irq_enable/.irq_disable/.irq_set_type rather than needing
 * a separate bus_lock/sync_unlock deferral.
 */

#include <linux/gpio/driver.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include "core.h"

/* Soft cap on virtual gpio lines per guest - bump if a real config ever needs more. */
#define XEN_GPIO_MAX_LINES 32

struct xen_gpio_chip {
	struct gpio_chip chip;
	u32 irq_type[XEN_GPIO_MAX_LINES];
};

static struct xen_gpio_chip *xgc;

static int xen_gpio_do_request(u16 id, u8 op, u8 value, struct xen_control_response *rsp)
{
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_GPIO,
		.op = op,
		.id = id,
	};
	int ret;

	req.u.gpio_direction_output.value = value; /* also covers gpio_set_value, same layout */

	ret = xen_control_front_request(&req, rsp);
	return ret ? ret : rsp->status;
}

static int xen_gpio_get_direction(struct gpio_chip *chip, unsigned int offset)
{
	/* Direction isn't cached; callers that need to know call direction_input/output themselves. */
	return -ENOTSUPP;
}

static int xen_gpio_direction_input(struct gpio_chip *chip, unsigned int offset)
{
	struct xen_control_response rsp;

	return xen_gpio_do_request(offset, XEN_CONTROL_GPIO_OP_DIRECTION_INPUT, 0, &rsp);
}

static int xen_gpio_direction_output(struct gpio_chip *chip, unsigned int offset, int value)
{
	struct xen_control_response rsp;

	return xen_gpio_do_request(offset, XEN_CONTROL_GPIO_OP_DIRECTION_OUTPUT, value, &rsp);
}

static int xen_gpio_get(struct gpio_chip *chip, unsigned int offset)
{
	struct xen_control_response rsp;
	int ret;

	ret = xen_gpio_do_request(offset, XEN_CONTROL_GPIO_OP_GET_VALUE, 0, &rsp);
	return ret ? ret : rsp.u.gpio_get_value.value;
}

static int xen_gpio_set(struct gpio_chip *chip, unsigned int offset, int value)
{
	struct xen_control_response rsp;

	return xen_gpio_do_request(offset, XEN_CONTROL_GPIO_OP_SET_VALUE, value, &rsp);
}

static void xen_gpio_event(const struct xen_control_response *ev)
{
	if (!xgc)
		return;
	handle_nested_irq(irq_find_mapping(xgc->chip.irq.domain, ev->id));
}

static void noop(struct irq_data *data) { }

static int xen_gpio_irq_set_type(struct irq_data *data, unsigned int type)
{
	struct xen_gpio_chip *gc = gpiochip_get_data(irq_data_get_irq_chip_data(data));
	irq_hw_number_t hwirq = irqd_to_hwirq(data);

	if (hwirq >= XEN_GPIO_MAX_LINES)
		return -EINVAL;
	gc->irq_type[hwirq] = type;
	return 0;
}

static void xen_gpio_irq_enable(struct irq_data *data)
{
	struct xen_gpio_chip *gc = gpiochip_get_data(irq_data_get_irq_chip_data(data));
	irq_hw_number_t hwirq = irqd_to_hwirq(data);
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_GPIO,
		.op = XEN_CONTROL_GPIO_OP_REQUEST_IRQ,
		.id = hwirq,
	};
	struct xen_control_response rsp;

	gpiochip_enable_irq(&gc->chip, hwirq);
	req.u.gpio_request_irq.type = hwirq < XEN_GPIO_MAX_LINES ? gc->irq_type[hwirq] : 0;
	xen_control_front_request(&req, &rsp);
}

static void xen_gpio_irq_disable(struct irq_data *data)
{
	struct xen_gpio_chip *gc = gpiochip_get_data(irq_data_get_irq_chip_data(data));
	irq_hw_number_t hwirq = irqd_to_hwirq(data);
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_GPIO,
		.op = XEN_CONTROL_GPIO_OP_FREE_IRQ,
		.id = hwirq,
	};
	struct xen_control_response rsp;

	xen_control_front_request(&req, &rsp);
	gpiochip_disable_irq(&gc->chip, hwirq);
}

static const struct irq_chip xen_gpio_irq_chip = {
	.name		= "xen-gpio",
	.irq_enable	= xen_gpio_irq_enable,
	.irq_disable	= xen_gpio_irq_disable,
	.irq_ack	= noop,
	.irq_mask	= noop,
	.irq_unmask	= noop,
	.irq_set_type	= xen_gpio_irq_set_type,
	.flags		= IRQCHIP_IMMUTABLE,
	GPIOCHIP_IRQ_RESOURCE_HELPERS,
};

static int xen_gpio_front_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct gpio_irq_chip *girq;

	xgc = devm_kzalloc(dev, sizeof(*xgc), GFP_KERNEL);
	if (!xgc)
		return -ENOMEM;

	xgc->chip.label = "xen-gpio";
	xgc->chip.parent = dev;
	xgc->chip.owner = THIS_MODULE;
	xgc->chip.get_direction = xen_gpio_get_direction;
	xgc->chip.direction_input = xen_gpio_direction_input;
	xgc->chip.direction_output = xen_gpio_direction_output;
	xgc->chip.get = xen_gpio_get;
	xgc->chip.set = xen_gpio_set;
	xgc->chip.base = -1;
	xgc->chip.ngpio = XEN_GPIO_MAX_LINES;
	xgc->chip.can_sleep = true;
	xgc->chip.fwnode = dev_fwnode(dev);

	girq = &xgc->chip.irq;
	gpio_irq_chip_set_chip(girq, &xen_gpio_irq_chip);
	girq->parent_handler = NULL;
	girq->num_parents = 0;
	girq->parents = NULL;
	girq->default_type = IRQ_TYPE_NONE;
	girq->handler = handle_level_irq;
	girq->threaded = true;

	xen_control_front_register_event_handler(XEN_CONTROL_CLASS_GPIO, xen_gpio_event);

	return devm_gpiochip_add_data(dev, &xgc->chip, xgc);
}

static const struct of_device_id xen_gpio_front_of_match[] = {
	{ .compatible = "xen,gpio" },
	{ }
};
MODULE_DEVICE_TABLE(of, xen_gpio_front_of_match);

static struct platform_driver xen_gpio_front_driver = {
	.probe = xen_gpio_front_probe,
	.driver = {
		.name = "xen-gpio-frontend",
		.of_match_table = xen_gpio_front_of_match,
	},
};
module_platform_driver(xen_gpio_front_driver);

MODULE_DESCRIPTION("Xen-control GPIO frontend class");
MODULE_LICENSE("GPL");
