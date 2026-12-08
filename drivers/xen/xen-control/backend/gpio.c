// SPDX-License-Identifier: GPL-2.0-only
/*
 * xen-control GPIO backend class: owns the real GPIO lines listed in a
 * "xen,gpio-backend" DT node's gpios=/gpio-names= arrays. Virtual line N
 * (as referenced by a guest's xen_gpio provider node) is array index N -
 * only lines this node's owner (PVM) chose to list are ever reachable.
 * IRQ forwarding is set up lazily, only if a guest actually requests it.
 */

#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include "core.h"

struct xen_gpio_line {
	struct gpio_desc *desc;
	int irq;	/* -1 until XEN_CONTROL_GPIO_OP_REQUEST_IRQ is honoured */
};

struct xen_gpio_backend {
	struct xen_gpio_line *lines;
	unsigned int nr_lines;
};

static struct xen_gpio_backend *xgb;

static irqreturn_t xen_gpio_back_irq(int irq, void *data)
{
	struct xen_gpio_line *line = data;
	struct xen_control_response ev = {
		.class = XEN_CONTROL_CLASS_GPIO,
		.op = XEN_CONTROL_GPIO_OP_REQUEST_IRQ,
		.id = line - xgb->lines,
	};

	xen_control_back_send_event(&ev);
	return IRQ_HANDLED;
}

static int xen_gpio_back_handle(const struct xen_control_request *req,
				struct xen_control_response *rsp)
{
	struct xen_gpio_line *line;
	int ret;

	if (!xgb || req->id >= xgb->nr_lines)
		return -ENODEV;
	line = &xgb->lines[req->id];

	switch (req->op) {
	case XEN_CONTROL_GPIO_OP_REQUEST:
	case XEN_CONTROL_GPIO_OP_FREE:
		/* The line is already owned by this backend from probe() onward. */
		return 0;
	case XEN_CONTROL_GPIO_OP_DIRECTION_INPUT:
		return gpiod_direction_input(line->desc);
	case XEN_CONTROL_GPIO_OP_DIRECTION_OUTPUT:
		return gpiod_direction_output(line->desc, req->u.gpio_direction_output.value);
	case XEN_CONTROL_GPIO_OP_GET_VALUE:
		ret = gpiod_get_value_cansleep(line->desc);
		if (ret < 0)
			return ret;
		rsp->u.gpio_get_value.value = ret;
		return 0;
	case XEN_CONTROL_GPIO_OP_SET_VALUE:
		gpiod_set_value_cansleep(line->desc, req->u.gpio_set_value.value);
		return 0;
	case XEN_CONTROL_GPIO_OP_REQUEST_IRQ:
		if (line->irq >= 0)
			return 0;
		ret = gpiod_to_irq(line->desc);
		if (ret < 0)
			return ret;
		irq_set_irq_type(ret, req->u.gpio_request_irq.type);
		ret = request_threaded_irq(ret, NULL, xen_gpio_back_irq,
					   IRQF_ONESHOT, "xen-control-gpio", line);
		if (ret)
			return ret;
		line->irq = ret;
		return 0;
	case XEN_CONTROL_GPIO_OP_FREE_IRQ:
		if (line->irq >= 0) {
			free_irq(line->irq, line);
			line->irq = -1;
		}
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static const struct xen_control_class_ops xen_gpio_back_ops = {
	.handle = xen_gpio_back_handle,
};

static int xen_gpio_back_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct xen_gpio_backend *b;
	int count, i, ret;

	count = gpiod_count(dev, NULL);
	if (count <= 0)
		return -EINVAL;

	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;

	b->lines = devm_kcalloc(dev, count, sizeof(*b->lines), GFP_KERNEL);
	if (!b->lines)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		b->lines[i].desc = devm_gpiod_get_index(dev, NULL, i, GPIOD_ASIS);
		if (IS_ERR(b->lines[i].desc)) {
			ret = PTR_ERR(b->lines[i].desc);
			dev_err(dev, "failed to get gpio %d: %d\n", i, ret);
			return ret;
		}
		b->lines[i].irq = -1;
	}
	b->nr_lines = count;

	ret = xen_control_back_register_class(XEN_CONTROL_CLASS_GPIO, &xen_gpio_back_ops);
	if (ret)
		return ret;

	xgb = b;
	dev_info(dev, "xen-control gpio backend: %d line(s) exposed\n", count);
	return 0;
}

static void xen_gpio_back_remove(struct platform_device *pdev)
{
	unsigned int i;

	if (xgb) {
		for (i = 0; i < xgb->nr_lines; i++)
			if (xgb->lines[i].irq >= 0)
				free_irq(xgb->lines[i].irq, &xgb->lines[i]);
	}
	xen_control_back_unregister_class(XEN_CONTROL_CLASS_GPIO);
	xgb = NULL;
}

static const struct of_device_id xen_gpio_back_of_match[] = {
	{ .compatible = "xen,gpio-backend" },
	{ }
};
MODULE_DEVICE_TABLE(of, xen_gpio_back_of_match);

static struct platform_driver xen_gpio_back_driver = {
	.probe = xen_gpio_back_probe,
	.remove = xen_gpio_back_remove,
	.driver = {
		.name = "xen-gpio-backend",
		.of_match_table = xen_gpio_back_of_match,
	},
};
module_platform_driver(xen_gpio_back_driver);

MODULE_DESCRIPTION("Xen-control GPIO backend class");
MODULE_LICENSE("GPL");
