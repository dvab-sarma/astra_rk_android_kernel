// SPDX-License-Identifier: GPL-2.0-only
/*
 * xen-control REGULATOR backend class: owns the real regulators listed in
 * a "xen,regulator-backend" DT node's regulators=/regulator-names=
 * arrays. Virtual id N is array index N.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include "core.h"

struct xen_regulator_backend {
	struct regulator **regs;
	unsigned int nr_regs;
};

static struct xen_regulator_backend *xrb;

static int xen_regulator_back_handle(const struct xen_control_request *req,
				     struct xen_control_response *rsp)
{
	struct regulator *reg;
	int ret;

	if (!xrb || req->id >= xrb->nr_regs)
		return -ENODEV;
	reg = xrb->regs[req->id];

	switch (req->op) {
	case XEN_CONTROL_REGULATOR_OP_ENABLE:
		return regulator_enable(reg);
	case XEN_CONTROL_REGULATOR_OP_DISABLE:
		return regulator_disable(reg);
	case XEN_CONTROL_REGULATOR_OP_IS_ENABLED:
		ret = regulator_is_enabled(reg);
		if (ret < 0)
			return ret;
		rsp->u.regulator_is_enabled.enabled = !!ret;
		return 0;
	case XEN_CONTROL_REGULATOR_OP_SET_VOLTAGE:
		return regulator_set_voltage(reg, req->u.regulator_set_voltage.min_uv,
					     req->u.regulator_set_voltage.max_uv);
	case XEN_CONTROL_REGULATOR_OP_GET_VOLTAGE:
		ret = regulator_get_voltage(reg);
		if (ret < 0)
			return ret;
		rsp->u.regulator_get_voltage.uv = ret;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static const struct xen_control_class_ops xen_regulator_back_ops = {
	.handle = xen_regulator_back_handle,
};

static int xen_regulator_back_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct xen_regulator_backend *b;
	int count, i, ret;

	count = of_property_count_strings(dev->of_node, "regulator-names");
	if (count <= 0)
		return -EINVAL;

	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;

	b->regs = devm_kcalloc(dev, count, sizeof(*b->regs), GFP_KERNEL);
	if (!b->regs)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		const char *name;

		ret = of_property_read_string_index(dev->of_node, "regulator-names", i, &name);
		if (ret)
			return ret;

		b->regs[i] = devm_regulator_get(dev, name);
		if (IS_ERR(b->regs[i])) {
			ret = PTR_ERR(b->regs[i]);
			dev_err(dev, "failed to get regulator \"%s\": %d\n", name, ret);
			return ret;
		}
	}
	b->nr_regs = count;

	ret = xen_control_back_register_class(XEN_CONTROL_CLASS_REGULATOR, &xen_regulator_back_ops);
	if (ret)
		return ret;

	xrb = b;
	dev_info(dev, "xen-control regulator backend: %d regulator(s) exposed\n", count);
	return 0;
}

static void xen_regulator_back_remove(struct platform_device *pdev)
{
	xen_control_back_unregister_class(XEN_CONTROL_CLASS_REGULATOR);
	xrb = NULL;
}

static const struct of_device_id xen_regulator_back_of_match[] = {
	{ .compatible = "xen,regulator-backend" },
	{ }
};
MODULE_DEVICE_TABLE(of, xen_regulator_back_of_match);

static struct platform_driver xen_regulator_back_driver = {
	.probe = xen_regulator_back_probe,
	.remove = xen_regulator_back_remove,
	.driver = {
		.name = "xen-regulator-backend",
		.of_match_table = xen_regulator_back_of_match,
	},
};
module_platform_driver(xen_regulator_back_driver);

MODULE_DESCRIPTION("Xen-control REGULATOR backend class");
MODULE_LICENSE("GPL");
