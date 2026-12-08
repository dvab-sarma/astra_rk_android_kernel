/* SPDX-License-Identifier: MIT */
#ifndef __XEN_PUBLIC_IO_CONTROLIF_H__
#define __XEN_PUBLIC_IO_CONTROLIF_H__

#include <xen/interface/io/ring.h>
#include <xen/interface/grant_table.h>

/*
 * xen-control: one paravirtualized channel for a small set of host-owned
 * control-plane resources (clocks, GPIO lines, regulators, reset lines)
 * that cannot safely be handed to a guest as raw hardware. The backend
 * owns the real resource and its virtual-id mapping; the frontend only
 * ever sees small integers it was told about via its own guest device
 * tree, so it cannot address anything the backend didn't choose to expose.
 */

#define XEN_CONTROL_CLASS_CLK		0
#define XEN_CONTROL_CLASS_GPIO		1
#define XEN_CONTROL_CLASS_REGULATOR	2
#define XEN_CONTROL_CLASS_RESET		3

#define XEN_CONTROL_CLK_OP_PREPARE_ENABLE	0
#define XEN_CONTROL_CLK_OP_DISABLE_UNPREPARE	1
#define XEN_CONTROL_CLK_OP_SET_RATE		2
#define XEN_CONTROL_CLK_OP_GET_RATE		3

#define XEN_CONTROL_GPIO_OP_REQUEST		0
#define XEN_CONTROL_GPIO_OP_FREE		1
#define XEN_CONTROL_GPIO_OP_DIRECTION_INPUT	2
#define XEN_CONTROL_GPIO_OP_DIRECTION_OUTPUT	3
#define XEN_CONTROL_GPIO_OP_GET_VALUE		4
#define XEN_CONTROL_GPIO_OP_SET_VALUE		5
#define XEN_CONTROL_GPIO_OP_REQUEST_IRQ		6
#define XEN_CONTROL_GPIO_OP_FREE_IRQ		7

#define XEN_CONTROL_REGULATOR_OP_ENABLE	0
#define XEN_CONTROL_REGULATOR_OP_DISABLE	1
#define XEN_CONTROL_REGULATOR_OP_IS_ENABLED	2
#define XEN_CONTROL_REGULATOR_OP_SET_VOLTAGE	3
#define XEN_CONTROL_REGULATOR_OP_GET_VOLTAGE	4

#define XEN_CONTROL_RESET_OP_ASSERT		0
#define XEN_CONTROL_RESET_OP_DEASSERT		1
#define XEN_CONTROL_RESET_OP_STATUS		2

/* Reserved req_id marking an unsolicited backend->frontend event (a GPIO IRQ firing), never a real response. */
#define XEN_CONTROL_EVENT_REQ_ID	0xffffffff

struct xen_control_request {
	uint32_t req_id;	/* private to guest, echoed in the response */
	uint8_t  class;		/* XEN_CONTROL_CLASS_* */
	uint8_t  op;		/* class-specific *_OP_* */
	uint16_t id;		/* virtual resource id within this class, backend-assigned meaning */
	union {
		struct {
			uint64_t rate;
		} clk_set_rate;
		struct {
			uint8_t value;
		} gpio_direction_output;
		struct {
			uint8_t value;
		} gpio_set_value;
		struct {
			uint32_t type; /* IRQ_TYPE_* from linux/irq.h, passed through as-is */
		} gpio_request_irq;
		struct {
			uint32_t min_uv;
			uint32_t max_uv;
		} regulator_set_voltage;
		uint8_t pad[24];
	} u;
};

struct xen_control_response {
	uint32_t req_id;
	uint8_t  class;
	uint8_t  op;
	uint16_t id;
	int32_t  status;	/* 0, or -Exxx */
	union {
		struct {
			uint64_t rate;
		} clk_get_rate;
		struct {
			uint8_t value;
		} gpio_get_value;
		struct {
			uint8_t enabled;
		} regulator_is_enabled;
		struct {
			uint32_t uv;
		} regulator_get_voltage;
		struct {
			uint8_t asserted;
		} reset_status;
		uint8_t pad[16];
	} u;
};

DEFINE_RING_TYPES(xen_control, struct xen_control_request,
		  struct xen_control_response);

#endif /* __XEN_PUBLIC_IO_CONTROLIF_H__ */
