// SPDX-License-Identifier: GPL-2.0-only
/*
 * xen-control CLK frontend: a standard Linux clock provider
 * ("xen,clk", #clock-cells = <1>) whose clk_ops forward every real
 * operation to the xen-control backend over xen_control_front_request().
 * Virtual clock ids are assigned entirely by the backend; this driver
 * never interprets them beyond passing the index through.
 */

#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include "core.h"

struct xen_clk {
	struct clk_hw hw;
	u16 id;
};

#define to_xen_clk(_hw) container_of(_hw, struct xen_clk, hw)

static int xen_clk_prepare(struct clk_hw *hw)
{
	struct xen_clk *xc = to_xen_clk(hw);
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_CLK,
		.op = XEN_CONTROL_CLK_OP_PREPARE_ENABLE,
		.id = xc->id,
	};
	struct xen_control_response rsp;
	int ret;

	ret = xen_control_front_request(&req, &rsp);
	return ret ? ret : rsp.status;
}

static void xen_clk_unprepare(struct clk_hw *hw)
{
	struct xen_clk *xc = to_xen_clk(hw);
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_CLK,
		.op = XEN_CONTROL_CLK_OP_DISABLE_UNPREPARE,
		.id = xc->id,
	};
	struct xen_control_response rsp;

	xen_control_front_request(&req, &rsp);
}

static int xen_clk_set_rate(struct clk_hw *hw, unsigned long rate,
			    unsigned long parent_rate)
{
	struct xen_clk *xc = to_xen_clk(hw);
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_CLK,
		.op = XEN_CONTROL_CLK_OP_SET_RATE,
		.id = xc->id,
	};
	struct xen_control_response rsp;
	int ret;

	req.u.clk_set_rate.rate = rate;
	ret = xen_control_front_request(&req, &rsp);
	return ret ? ret : rsp.status;
}

static unsigned long xen_clk_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	struct xen_clk *xc = to_xen_clk(hw);
	struct xen_control_request req = {
		.class = XEN_CONTROL_CLASS_CLK,
		.op = XEN_CONTROL_CLK_OP_GET_RATE,
		.id = xc->id,
	};
	struct xen_control_response rsp;

	if (xen_control_front_request(&req, &rsp) || rsp.status)
		return 0;
	return rsp.u.clk_get_rate.rate;
}

/* The clk core requires this whenever .set_rate is present; the real clamping happens on the backend's real clock, so just accept whatever's asked. */
static int xen_clk_determine_rate(struct clk_hw *hw, struct clk_rate_request *req)
{
	return 0;
}

static const struct clk_ops xen_clk_ops = {
	.prepare = xen_clk_prepare,
	.unprepare = xen_clk_unprepare,
	.set_rate = xen_clk_set_rate,
	.recalc_rate = xen_clk_recalc_rate,
	.determine_rate = xen_clk_determine_rate,
};

/* Soft cap on virtual clock ids per guest - bump if a real config ever needs more. */
#define XEN_CLK_MAX_IDS 64

struct xen_clk_provider {
	struct device *dev;
	struct xen_clk *clks[XEN_CLK_MAX_IDS];
};

static struct clk_hw *xen_clk_of_get(struct of_phandle_args *clkspec, void *data)
{
	struct xen_clk_provider *p = data;
	u32 id = clkspec->args[0];
	struct xen_clk *xc;
	char name[24];
	int ret;

	if (id >= XEN_CLK_MAX_IDS)
		return ERR_PTR(-EINVAL);
	if (p->clks[id])
		return &p->clks[id]->hw;

	xc = devm_kzalloc(p->dev, sizeof(*xc), GFP_KERNEL);
	if (!xc)
		return ERR_PTR(-ENOMEM);
	xc->id = id;

	snprintf(name, sizeof(name), "xen-clk-%u", id);
	xc->hw.init = CLK_HW_INIT_NO_PARENT(name, &xen_clk_ops, 0);

	ret = devm_clk_hw_register(p->dev, &xc->hw);
	if (ret)
		return ERR_PTR(ret);

	p->clks[id] = xc;
	return &xc->hw;
}

static int xen_clk_front_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct xen_clk_provider *p;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->dev = dev;

	return of_clk_add_hw_provider(dev->of_node, xen_clk_of_get, p);
}

static void xen_clk_front_remove(struct platform_device *pdev)
{
	of_clk_del_provider(pdev->dev.of_node);
}

static const struct of_device_id xen_clk_front_of_match[] = {
	{ .compatible = "xen,clk" },
	{ }
};
MODULE_DEVICE_TABLE(of, xen_clk_front_of_match);

static struct platform_driver xen_clk_front_driver = {
	.probe = xen_clk_front_probe,
	.remove = xen_clk_front_remove,
	.driver = {
		.name = "xen-clk-frontend",
		.of_match_table = xen_clk_front_of_match,
	},
};
module_platform_driver(xen_clk_front_driver);

MODULE_DESCRIPTION("Xen-control CLK frontend class");
MODULE_LICENSE("GPL");
