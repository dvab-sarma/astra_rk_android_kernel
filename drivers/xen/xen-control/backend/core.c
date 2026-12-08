// SPDX-License-Identifier: GPL-2.0-only
/*
 * xen-control backend core: xenbus registration, ring/event-channel setup,
 * and request dispatch by resource class. Only one frontend (one guest) is
 * supported per backend instance, matching this project's single-AVM setup.
 */

#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/interrupt.h>
#include <xen/events.h>
#include <xen/grant_table.h>
#include <xen/xenbus.h>
#include "core.h"

struct xen_control_back {
	struct xenbus_device *dev;
	struct xen_control_back_ring ring;
	int irq;
};

static struct xen_control_back *xc_be;
static DEFINE_MUTEX(xc_be_lock);
static const struct xen_control_class_ops *xc_classes[4];

int xen_control_back_register_class(u8 class, const struct xen_control_class_ops *ops)
{
	if (class >= ARRAY_SIZE(xc_classes))
		return -EINVAL;
	if (xc_classes[class])
		return -EBUSY;
	xc_classes[class] = ops;
	return 0;
}
EXPORT_SYMBOL_GPL(xen_control_back_register_class);

void xen_control_back_unregister_class(u8 class)
{
	if (class < ARRAY_SIZE(xc_classes))
		xc_classes[class] = NULL;
}
EXPORT_SYMBOL_GPL(xen_control_back_unregister_class);

int xen_control_back_send_event(struct xen_control_response *rsp)
{
	struct xen_control_response *dst;
	int notify;

	mutex_lock(&xc_be_lock);
	if (!xc_be) {
		mutex_unlock(&xc_be_lock);
		return -ENODEV;
	}

	dst = RING_GET_RESPONSE(&xc_be->ring, xc_be->ring.rsp_prod_pvt);
	*dst = *rsp;
	dst->req_id = XEN_CONTROL_EVENT_REQ_ID;
	xc_be->ring.rsp_prod_pvt++;

	RING_PUSH_RESPONSES_AND_CHECK_NOTIFY(&xc_be->ring, notify);
	if (notify)
		notify_remote_via_irq(xc_be->irq);
	mutex_unlock(&xc_be_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xen_control_back_send_event);

static void process_request(struct xen_control_back *be,
			    const struct xen_control_request *req)
{
	struct xen_control_response *rsp;
	const struct xen_control_class_ops *ops;
	int notify;

	rsp = RING_GET_RESPONSE(&be->ring, be->ring.rsp_prod_pvt++);
	rsp->req_id = req->req_id;
	rsp->class = req->class;
	rsp->op = req->op;
	rsp->id = req->id;
	memset(&rsp->u, 0, sizeof(rsp->u));

	ops = req->class < ARRAY_SIZE(xc_classes) ? xc_classes[req->class] : NULL;
	rsp->status = ops ? ops->handle(req, rsp) : -ENODEV;

	RING_PUSH_RESPONSES_AND_CHECK_NOTIFY(&be->ring, notify);
	if (notify)
		notify_remote_via_irq(be->irq);
}

static irqreturn_t xen_control_back_irq(int irq, void *data)
{
	struct xen_control_back *be = data;
	struct xen_control_request req;
	int more;
	unsigned int eoi_flags = XEN_EOI_FLAG_SPURIOUS;

	mutex_lock(&xc_be_lock);
	do {
		while (RING_HAS_UNCONSUMED_REQUESTS(&be->ring)) {
			req = *RING_GET_REQUEST(&be->ring, be->ring.req_cons);
			be->ring.req_cons++;
			process_request(be, &req);
			eoi_flags = 0;
		}
		RING_FINAL_CHECK_FOR_REQUESTS(&be->ring, more);
	} while (more);
	mutex_unlock(&xc_be_lock);

	/*
	 * backend_connect() binds this channel with the late-EOI irq
	 * chip (bind_interdomain_evtchn_to_irq_lateeoi). That chip
	 * leaves the event channel masked until xen_irq_lateeoi()
	 * runs; without this call, the first interrupt (often a
	 * handshake notify with an empty ring) permanently silences
	 * the channel, so every later frontend request waits forever
	 * and AVM freezes in do_initcalls() at dw8250 probe.
	 */
	xen_irq_lateeoi(irq, eoi_flags);
	return IRQ_HANDLED;
}

static int backend_connect(struct xenbus_device *dev)
{
	struct xen_control_back *be;
	struct xen_control_sring *sring;
	evtchn_port_t evtchn;
	grant_ref_t ring_ref;
	int err;

	be = kzalloc(sizeof(*be), GFP_KERNEL);
	if (!be)
		return -ENOMEM;
	be->irq = -1;
	be->dev = dev;

	err = xenbus_scanf(XBT_NIL, dev->otherend, "port", "%u", &evtchn);
	if (err != 1) {
		err = -EINVAL;
		xenbus_dev_fatal(dev, err, "reading %s/port", dev->otherend);
		goto error;
	}

	err = xenbus_scanf(XBT_NIL, dev->otherend, "ring-ref", "%u", &ring_ref);
	if (err != 1) {
		err = -EINVAL;
		xenbus_dev_fatal(dev, err, "reading %s/ring-ref", dev->otherend);
		goto error;
	}

	err = xenbus_map_ring_valloc(dev, &ring_ref, 1, (void **)&sring);
	if (err < 0)
		goto error;

	BACK_RING_INIT(&be->ring, sring, XEN_PAGE_SIZE);

	/*
	 * The ring must be mapped and initialized before the IRQ is bound -
	 * request_threaded_irq() can fire the handler almost immediately
	 * (e.g. a notify already pending on this event channel from the
	 * frontend), and xen_control_back_irq() dereferences be->ring.sring
	 * unconditionally. Binding the IRQ first left a real window where an
	 * early interrupt hit a NULL sring, crashing dom0 with a NULL
	 * pointer dereference in the IRQ thread.
	 */
	err = bind_interdomain_evtchn_to_irq_lateeoi(dev, evtchn);
	if (err < 0)
		goto error_unmap;
	be->irq = err;

	err = request_threaded_irq(be->irq, NULL, xen_control_back_irq,
				   IRQF_ONESHOT, "xen-control-back", be);
	if (err < 0)
		goto error_unmap;

	mutex_lock(&xc_be_lock);
	xc_be = be;
	mutex_unlock(&xc_be_lock);

	dev_set_drvdata(&dev->dev, be);
	return 0;

error_unmap:
	if (be->irq >= 0)
		unbind_from_irqhandler(be->irq, be);
	xenbus_unmap_ring_vfree(dev, be->ring.sring);
	kfree(be);
	return err;

error:
	kfree(be);
	return err;
}

static void backend_disconnect(struct xenbus_device *dev)
{
	struct xen_control_back *be = dev_get_drvdata(&dev->dev);

	if (!be)
		return;

	mutex_lock(&xc_be_lock);
	xc_be = NULL;
	mutex_unlock(&xc_be_lock);

	unbind_from_irqhandler(be->irq, be);
	xenbus_unmap_ring_vfree(dev, be->ring.sring);
	dev_set_drvdata(&dev->dev, NULL);
	kfree(be);
}

static void set_backend_state(struct xenbus_device *dev, enum xenbus_state state)
{
	while (dev->state != state) {
		switch (dev->state) {
		case XenbusStateClosed:
			switch (state) {
			case XenbusStateInitWait:
			case XenbusStateConnected:
				xenbus_switch_state(dev, XenbusStateInitWait);
				break;
			case XenbusStateClosing:
				xenbus_switch_state(dev, XenbusStateClosing);
				break;
			default:
				WARN_ON(1);
			}
			break;
		case XenbusStateInitWait:
		case XenbusStateInitialised:
			switch (state) {
			case XenbusStateConnected:
				if (backend_connect(dev))
					return;
				xenbus_switch_state(dev, XenbusStateConnected);
				break;
			case XenbusStateClosing:
			case XenbusStateClosed:
				xenbus_switch_state(dev, XenbusStateClosing);
				break;
			default:
				WARN_ON(1);
			}
			break;
		case XenbusStateConnected:
			switch (state) {
			case XenbusStateInitWait:
			case XenbusStateClosing:
			case XenbusStateClosed:
				backend_disconnect(dev);
				xenbus_switch_state(dev, XenbusStateClosing);
				break;
			default:
				WARN_ON(1);
			}
			break;
		case XenbusStateClosing:
			switch (state) {
			case XenbusStateInitWait:
			case XenbusStateConnected:
			case XenbusStateClosed:
				xenbus_switch_state(dev, XenbusStateClosed);
				break;
			default:
				WARN_ON(1);
			}
			break;
		default:
			WARN_ON(1);
		}
	}
}

static int xen_control_back_probe(struct xenbus_device *dev,
				  const struct xenbus_device_id *id)
{
	xenbus_switch_state(dev, XenbusStateInitWait);
	return 0;
}

static void xen_control_back_remove(struct xenbus_device *dev)
{
	backend_disconnect(dev);
}

static void xen_control_back_changed(struct xenbus_device *dev,
				     enum xenbus_state frontend_state)
{
	switch (frontend_state) {
	case XenbusStateInitialising:
		set_backend_state(dev, XenbusStateInitWait);
		break;
	case XenbusStateInitialised:
	case XenbusStateConnected:
		set_backend_state(dev, XenbusStateConnected);
		break;
	case XenbusStateClosing:
		set_backend_state(dev, XenbusStateClosing);
		break;
	case XenbusStateClosed:
		set_backend_state(dev, XenbusStateClosed);
		if (xenbus_dev_is_online(dev))
			break;
		device_unregister(&dev->dev);
		break;
	case XenbusStateUnknown:
		set_backend_state(dev, XenbusStateClosed);
		device_unregister(&dev->dev);
		break;
	default:
		xenbus_dev_fatal(dev, -EINVAL, "saw state %d at frontend",
				 frontend_state);
		break;
	}
}

static const struct xenbus_device_id xen_control_back_ids[] = {
	{ "control" },
	{ "" }
};

static struct xenbus_driver xen_control_back_driver = {
	.ids = xen_control_back_ids,
	.probe = xen_control_back_probe,
	.remove = xen_control_back_remove,
	.otherend_changed = xen_control_back_changed,
};

static int __init xen_control_back_init(void)
{
	if (!xen_domain())
		return -ENODEV;

	pr_info("xen-control: backend driver loaded\n");
	return xenbus_register_backend(&xen_control_back_driver);
}
module_init(xen_control_back_init);

static void __exit xen_control_back_exit(void)
{
	xenbus_unregister_driver(&xen_control_back_driver);
}
module_exit(xen_control_back_exit);

MODULE_DESCRIPTION("Xen paravirtualized clk/gpio/regulator/reset control - backend");
MODULE_LICENSE("GPL");
