/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _XEN_CONTROL_FRONT_CORE_H
#define _XEN_CONTROL_FRONT_CORE_H

#include <xen/interface/io/controlif.h>

/*
 * Single blocking call any resource-class frontend (clk, gpio, regulator,
 * reset) uses to talk to the backend. Caller fills req->class/op/id/u.*;
 * this submits it, blocks on a waitqueue until the IRQ handler wakes it
 * with the matching response (never a busy loop), and copies the
 * response into *rsp. Returns a negative errno on transport failure, or
 * 0 with rsp->status holding the backend's own per-request result.
 */
int xen_control_front_request(const struct xen_control_request *req,
			      struct xen_control_response *rsp);

/* True once the frontend is connected to a backend and requests may be sent. */
bool xen_control_front_connected(void);

/*
 * Register to receive unsolicited backend->frontend events for one class
 * (currently only GPIO uses this, for IRQ forwarding). Called from the
 * IRQ handler, so it must not sleep.
 */
void xen_control_front_register_event_handler(u8 class,
					      void (*handler)(const struct xen_control_response *ev));

#endif /* _XEN_CONTROL_FRONT_CORE_H */
