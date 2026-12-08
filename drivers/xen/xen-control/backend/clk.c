// SPDX-License-Identifier: GPL-2.0-only
/*
 * xen-control CLK backend class: owns the real clocks listed in a
 * "xen,clk-backend" DT node's clocks=/clock-names= arrays and translates
 * xen-control requests into real clk API calls against them. Virtual id
 * N (as referenced by a guest's xen_clk provider node) is array index N
 * here - the only thing that decides which real clock a guest may ever
 * reach is what this node's owner (PVM) chose to list.
 */

#include <linux/clk.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_clk.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include "core.h"

struct xen_clk_backend {
	struct clk **clks;
	unsigned int nr_clks;
};

static struct xen_clk_backend *xcb;

static int xen_clk_back_handle(const struct xen_control_request *req,
			       struct xen_control_response *rsp)
{
	struct clk *clk;
	int ret;

	if (!xcb || req->id >= xcb->nr_clks)
		return -ENODEV;
	clk = xcb->clks[req->id];

	switch (req->op) {
	case XEN_CONTROL_CLK_OP_PREPARE_ENABLE:
		return clk_prepare_enable(clk);
	case XEN_CONTROL_CLK_OP_DISABLE_UNPREPARE:
		clk_disable_unprepare(clk);
		return 0;
	case XEN_CONTROL_CLK_OP_SET_RATE:
		return clk_set_rate(clk, req->u.clk_set_rate.rate);
	case XEN_CONTROL_CLK_OP_GET_RATE:
		ret = clk_get_rate(clk);
		if (ret < 0)
			return ret;
		rsp->u.clk_get_rate.rate = ret;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static const struct xen_control_class_ops xen_clk_back_ops = {
	.handle = xen_clk_back_handle,
};

static int xen_clk_back_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct xen_clk_backend *b;
	int count, i, ret;

	count = of_clk_get_parent_count(dev->of_node);
	if (count <= 0)
		return -EINVAL;

	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;

	b->clks = devm_kcalloc(dev, count, sizeof(*b->clks), GFP_KERNEL);
	if (!b->clks)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		b->clks[i] = of_clk_get(dev->of_node, i);
		if (IS_ERR(b->clks[i])) {
			ret = PTR_ERR(b->clks[i]);
			dev_err(dev, "failed to get clock %d: %d\n", i, ret);
			return ret;
		}
	}
	b->nr_clks = count;

	/*
	 * phys= is not auto-attached the way power-domains/pinctrl are.
	 * Power every phy listed on this node (USB2 host-ports today).
	 * Optional: a node with no phys= still probes as a clock backend.
	 */
	{
		int nphys = of_count_phandle_with_args(dev->of_node, "phys",
						       "#phy-cells");
		int p;

		for (p = 0; p < nphys; p++) {
			struct phy *phy = devm_of_phy_get_by_index(dev,
								   dev->of_node,
								   p);

			if (IS_ERR(phy))
				return PTR_ERR(phy);
			ret = phy_power_on(phy);
			if (ret) {
				dev_err(dev, "failed to power on phy %d: %d\n",
					p, ret);
				return ret;
			}
		}
	}

	ret = xen_control_back_register_class(XEN_CONTROL_CLASS_CLK, &xen_clk_back_ops);
	if (ret)
		return ret;

	xcb = b;
	dev_info(dev, "xen-control clk backend: %d clock(s) exposed\n", count);
	return 0;
}

static void xen_clk_back_remove(struct platform_device *pdev)
{
	xen_control_back_unregister_class(XEN_CONTROL_CLASS_CLK);
	xcb = NULL;
}

static const struct of_device_id xen_clk_back_of_match[] = {
	{ .compatible = "xen,clk-backend" },
	{ }
};
MODULE_DEVICE_TABLE(of, xen_clk_back_of_match);

static struct platform_driver xen_clk_back_driver = {
	.probe = xen_clk_back_probe,
	.remove = xen_clk_back_remove,
	.driver = {
		.name = "xen-clk-backend",
		.of_match_table = xen_clk_back_of_match,
	},
};
module_platform_driver(xen_clk_back_driver);

MODULE_DESCRIPTION("Xen-control CLK backend class");
MODULE_LICENSE("GPL");
