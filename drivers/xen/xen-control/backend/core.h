/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _XEN_CONTROL_BACK_CORE_H
#define _XEN_CONTROL_BACK_CORE_H

#include <xen/interface/io/controlif.h>

/*
 * One resource class (clk, gpio, regulator, reset) implements this and
 * registers it with xen_control_back_register_class(). The class owns the
 * real hardware lookup (its own platform_driver against a "xen,*-backend"
 * DT node) and only ever has to translate a request into a real kernel
 * call - it never touches xenbus, grants, or event channels directly.
 */
struct xen_control_class_ops {
	int (*handle)(const struct xen_control_request *req,
		      struct xen_control_response *rsp);
};

int xen_control_back_register_class(u8 class, const struct xen_control_class_ops *ops);
void xen_control_back_unregister_class(u8 class);

/* Push an unsolicited event (currently only a GPIO IRQ) to a connected frontend, if any. Returns -ENODEV if none is connected. */
int xen_control_back_send_event(struct xen_control_response *rsp);

#endif /* _XEN_CONTROL_BACK_CORE_H */
