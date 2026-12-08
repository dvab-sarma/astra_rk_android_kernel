// SPDX-License-Identifier: GPL-2.0-only
/*
 * xen-control RESET backend class: owns the real reset lines listed in a
 * "xen,reset-backend" DT node's resets=/reset-names= arrays. Virtual id
 * N is array index N.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include "core.h"

struct xen_reset_backend {
	struct reset_control **resets;
	unsigned int nr_resets;
};

static struct xen_reset_backend *xrb;

static int xen_reset_back_handle(const struct xen_control_request *req,
				 struct xen_control_response *rsp)
{
	struct reset_control *rst;
	int ret;

	if (!xrb || req->id >= xrb->nr_resets)
		return -ENODEV;
	rst = xrb->resets[req->id];

	switch (req->op) {
	case XEN_CONTROL_RESET_OP_ASSERT:
		return reset_control_assert(rst);
	case XEN_CONTROL_RESET_OP_DEASSERT:
		return reset_control_deassert(rst);
	case XEN_CONTROL_RESET_OP_STATUS:
		ret = reset_control_status(rst);
		if (ret < 0)
			return ret;
		rsp->u.reset_status.asserted = !!ret;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static const struct xen_control_class_ops xen_reset_back_ops = {
	.handle = xen_reset_back_handle,
};

static int xen_reset_back_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct xen_reset_backend *b;
	int count, i, ret;

	count = of_property_count_strings(dev->of_node, "reset-names");
	if (count <= 0)
		return -EINVAL;

	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;

	b->resets = devm_kcalloc(dev, count, sizeof(*b->resets), GFP_KERNEL);
	if (!b->resets)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		b->resets[i] = devm_reset_control_get_exclusive_by_index(dev, i);
		if (IS_ERR(b->resets[i])) {
			ret = PTR_ERR(b->resets[i]);
			dev_err(dev, "failed to get reset %d: %d\n", i, ret);
			return ret;
		}
	}
	b->nr_resets = count;

	ret = xen_control_back_register_class(XEN_CONTROL_CLASS_RESET, &xen_reset_back_ops);
	if (ret)
		return ret;

	xrb = b;
	dev_info(dev, "xen-control reset backend: %d reset(s) exposed\n", count);
	return 0;
}

static void xen_reset_back_remove(struct platform_device *pdev)
{
	xen_control_back_unregister_class(XEN_CONTROL_CLASS_RESET);
	xrb = NULL;
}

static const struct of_device_id xen_reset_back_of_match[] = {
	{ .compatible = "xen,reset-backend" },
	{ }
};
MODULE_DEVICE_TABLE(of, xen_reset_back_of_match);

static struct platform_driver xen_reset_back_driver = {
	.probe = xen_reset_back_probe,
	.remove = xen_reset_back_remove,
	.driver = {
		.name = "xen-reset-backend",
		.of_match_table = xen_reset_back_of_match,
	},
};
module_platform_driver(xen_reset_back_driver);

MODULE_DESCRIPTION("Xen-control RESET backend class");
MODULE_LICENSE("GPL");
