// SPDX-License-Identifier: GPL-2.0-only
/*
 * xen-control RESET frontend: a standard Linux reset controller
 * ("xen,reset", #reset-cells = <1>) whose operations forward to the
 * xen-control backend. Virtual reset id N is the raw cell value - no
 * custom xlate needed, the reset core's default 1-cell xlate is exactly
 * this.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reset-controller.h>
#include "core.h"

static int xen_reset_do(unsigned long id, u8 op, struct xen_control_response *rsp)
{
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_RESET,
		.op = op,
		.id = id,
	};
	int ret;

	ret = xen_control_front_request(&req, rsp);
	return ret ? ret : rsp->status;
}

static int xen_reset_assert(struct reset_controller_dev *rcdev, unsigned long id)
{
	struct xen_control_response rsp;

	return xen_reset_do(id, XEN_CONTROL_RESET_OP_ASSERT, &rsp);
}

static int xen_reset_deassert(struct reset_controller_dev *rcdev, unsigned long id)
{
	struct xen_control_response rsp;

	return xen_reset_do(id, XEN_CONTROL_RESET_OP_DEASSERT, &rsp);
}

static int xen_reset_status(struct reset_controller_dev *rcdev, unsigned long id)
{
	struct xen_control_response rsp;
	int ret;

	ret = xen_reset_do(id, XEN_CONTROL_RESET_OP_STATUS, &rsp);
	return ret ? ret : rsp.u.reset_status.asserted;
}

static const struct reset_control_ops xen_reset_ops = {
	.assert = xen_reset_assert,
	.deassert = xen_reset_deassert,
	.status = xen_reset_status,
};

static int xen_reset_front_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct reset_controller_dev *rcdev;

	rcdev = devm_kzalloc(dev, sizeof(*rcdev), GFP_KERNEL);
	if (!rcdev)
		return -ENOMEM;

	rcdev->ops = &xen_reset_ops;
	rcdev->owner = THIS_MODULE;
	rcdev->dev = dev;
	rcdev->of_node = dev->of_node;
	rcdev->of_reset_n_cells = 1;
	/* of_xlate/fwnode_xlate left NULL: the reset core's default simple
	 * 1-cell xlate is exactly "id = args[0]", which is all we need. */
	rcdev->nr_resets = U16_MAX; /* virtual ids are backend-scoped, not bounded here */

	return devm_reset_controller_register(dev, rcdev);
}

static const struct of_device_id xen_reset_front_of_match[] = {
	{ .compatible = "xen,reset" },
	{ }
};
MODULE_DEVICE_TABLE(of, xen_reset_front_of_match);

static struct platform_driver xen_reset_front_driver = {
	.probe = xen_reset_front_probe,
	.driver = {
		.name = "xen-reset-frontend",
		.of_match_table = xen_reset_front_of_match,
	},
};
module_platform_driver(xen_reset_front_driver);

MODULE_DESCRIPTION("Xen-control RESET frontend class");
MODULE_LICENSE("GPL");
