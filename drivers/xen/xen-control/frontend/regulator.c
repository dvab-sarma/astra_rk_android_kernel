// SPDX-License-Identifier: GPL-2.0-only
/*
 * xen-control REGULATOR frontend: one "xen,regulator" DT node per virtual
 * regulator (reg = <N> gives the virtual id - regulator consumers are
 * referenced by phandle, not an indexed cell like clk/gpio, so this can't
 * be a single multi-instance provider the way clk/gpio are). Constraints
 * are left permissive here deliberately - the backend enforces against
 * the real regulator's own constraints; this frontend only forwards.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include "core.h"

struct xen_regulator {
	struct regulator_dev *rdev;
	u16 id;
};

static int xen_regulator_enable(struct regulator_dev *rdev)
{
	struct xen_regulator *xr = rdev_get_drvdata(rdev);
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_REGULATOR,
		.op = XEN_CONTROL_REGULATOR_OP_ENABLE,
		.id = xr->id,
	};
	struct xen_control_response rsp;
	int ret;

	ret = xen_control_front_request(&req, &rsp);
	return ret ? ret : rsp.status;
}

static int xen_regulator_disable(struct regulator_dev *rdev)
{
	struct xen_regulator *xr = rdev_get_drvdata(rdev);
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_REGULATOR,
		.op = XEN_CONTROL_REGULATOR_OP_DISABLE,
		.id = xr->id,
	};
	struct xen_control_response rsp;
	int ret;

	ret = xen_control_front_request(&req, &rsp);
	return ret ? ret : rsp.status;
}

static int xen_regulator_is_enabled(struct regulator_dev *rdev)
{
	struct xen_regulator *xr = rdev_get_drvdata(rdev);
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_REGULATOR,
		.op = XEN_CONTROL_REGULATOR_OP_IS_ENABLED,
		.id = xr->id,
	};
	struct xen_control_response rsp;
	int ret;

	ret = xen_control_front_request(&req, &rsp);
	if (ret)
		return ret;
	if (rsp.status)
		return rsp.status;
	return rsp.u.regulator_is_enabled.enabled;
}

static int xen_regulator_set_voltage(struct regulator_dev *rdev, int min_uV,
				     int max_uV, unsigned int *selector)
{
	struct xen_regulator *xr = rdev_get_drvdata(rdev);
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_REGULATOR,
		.op = XEN_CONTROL_REGULATOR_OP_SET_VOLTAGE,
		.id = xr->id,
	};
	struct xen_control_response rsp;
	int ret;

	req.u.regulator_set_voltage.min_uv = min_uV;
	req.u.regulator_set_voltage.max_uv = max_uV;
	ret = xen_control_front_request(&req, &rsp);
	return ret ? ret : rsp.status;
}

static int xen_regulator_get_voltage(struct regulator_dev *rdev)
{
	struct xen_regulator *xr = rdev_get_drvdata(rdev);
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_REGULATOR,
		.op = XEN_CONTROL_REGULATOR_OP_GET_VOLTAGE,
		.id = xr->id,
	};
	struct xen_control_response rsp;
	int ret;

	ret = xen_control_front_request(&req, &rsp);
	if (ret)
		return ret;
	if (rsp.status)
		return rsp.status;
	return rsp.u.regulator_get_voltage.uv;
}

static const struct regulator_ops xen_regulator_ops = {
	.enable = xen_regulator_enable,
	.disable = xen_regulator_disable,
	.is_enabled = xen_regulator_is_enabled,
	.set_voltage = xen_regulator_set_voltage,
	.get_voltage = xen_regulator_get_voltage,
};

static int xen_regulator_front_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct xen_regulator *xr;
	struct regulator_desc *desc;
	struct regulator_init_data *init_data;
	struct regulator_config config = { };
	u32 id;

	if (of_property_read_u32(dev->of_node, "reg", &id))
		return -EINVAL;

	xr = devm_kzalloc(dev, sizeof(*xr), GFP_KERNEL);
	if (!xr)
		return -ENOMEM;
	xr->id = id;

	desc = devm_kzalloc(dev, sizeof(*desc), GFP_KERNEL);
	if (!desc)
		return -ENOMEM;
	desc->name = devm_kasprintf(dev, GFP_KERNEL, "xen-regulator-%u", id);
	desc->type = REGULATOR_VOLTAGE;
	desc->owner = THIS_MODULE;
	desc->ops = &xen_regulator_ops;
	desc->continuous_voltage_range = true;

	/* Permissive: the backend enforces against the real regulator's own constraints. */
	init_data = devm_kzalloc(dev, sizeof(*init_data), GFP_KERNEL);
	if (!init_data)
		return -ENOMEM;
	init_data->constraints.min_uV = 0;
	init_data->constraints.max_uV = INT_MAX;
	init_data->constraints.valid_ops_mask = REGULATOR_CHANGE_STATUS | REGULATOR_CHANGE_VOLTAGE;

	config.dev = dev;
	config.init_data = init_data;
	config.of_node = dev->of_node;
	config.driver_data = xr;

	xr->rdev = devm_regulator_register(dev, desc, &config);
	return PTR_ERR_OR_ZERO(xr->rdev);
}

static const struct of_device_id xen_regulator_front_of_match[] = {
	{ .compatible = "xen,regulator" },
	{ }
};
MODULE_DEVICE_TABLE(of, xen_regulator_front_of_match);

static struct platform_driver xen_regulator_front_driver = {
	.probe = xen_regulator_front_probe,
	.driver = {
		.name = "xen-regulator-frontend",
		.of_match_table = xen_regulator_front_of_match,
	},
};
module_platform_driver(xen_regulator_front_driver);

MODULE_DESCRIPTION("Xen-control REGULATOR frontend class");
MODULE_LICENSE("GPL");
