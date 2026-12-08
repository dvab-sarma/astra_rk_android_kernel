// SPDX-License-Identifier: GPL-2.0-only
/*
 * xen-control frontend core: xenbus registration, ring/event-channel
 * setup, and a single blocking send-request/wait-for-response call that
 * every resource-class frontend (clk, gpio, regulator, reset) shares.
 * One request in flight at a time - these are low-frequency control-plane
 * calls, not a data path, so there is no need for the multi-slot
 * concurrency a real data protocol like blkif needs.
 */

#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <xen/events.h>
#include <xen/grant_table.h>
#include <xen/xenbus.h>
#include "core.h"

struct xen_control_front {
	struct xenbus_device *dev;
	struct xen_control_front_ring ring;
	int irq;
	grant_ref_t ref;

	struct mutex req_lock;		/* serializes one request at a time */
	wait_queue_head_t wq;
	bool rsp_ready;
	struct xen_control_response rsp;
	bool connected;
};

static struct xen_control_front *xc_fe;
static DEFINE_MUTEX(xc_fe_conn_lock);
static void (*xc_event_handlers[4])(const struct xen_control_response *ev);

/*
 * A request that never gets a response (backend bug, ring desync, backend
 * crash mid-request, ...) must not be able to hang its caller forever - that
 * caller is very often a synchronous, single-threaded do_initcalls() probe,
 * and an unbounded wait_event() here has been observed to freeze the entire
 * guest boot with no further output at all, rather than failing just the
 * one resource. Bound it.
 */
#define XEN_CONTROL_REQUEST_TIMEOUT_MS 5000

bool xen_control_front_connected(void)
{
	return xc_fe && xc_fe->connected;
}
EXPORT_SYMBOL_GPL(xen_control_front_connected);

void xen_control_front_register_event_handler(u8 class,
					      void (*handler)(const struct xen_control_response *ev))
{
	if (class < ARRAY_SIZE(xc_event_handlers))
		xc_event_handlers[class] = handler;
}
EXPORT_SYMBOL_GPL(xen_control_front_register_event_handler);

/*
 * Callers reach this from ordinary platform-device probe paths (clk/gpio/
 * regulator/reset consumers) that have no idea a Xen PV backend sits behind
 * their resource. The frontend/backend xenbus handshake is asynchronous and
 * takes real wall-clock time after this driver's own module_init, so a
 * consumer probing this early can easily run before "connected" flips.
 *
 * Blocking here to wait it out was tried and reverted: platform-device
 * probing during do_initcalls() is single-threaded and synchronous, so a
 * sleeping consumer stalls the *entire* rest of boot behind it, not just
 * itself. -EPROBE_DEFER is the right tool instead - both real consumers
 * here (dw8250, pwrseq_simple) already recognise it via dev_err_probe() and
 * requeue themselves, and the kernel's own deferred_probe_initcall() does a
 * guaranteed, flushed retry pass at late_initcall time, well after our
 * xenwatch-thread-driven connection has had time to complete - all without
 * blocking anything.
 */
int xen_control_front_request(const struct xen_control_request *req_in,
			      struct xen_control_response *rsp_out)
{
	struct xen_control_front *fe = xc_fe;
	struct xen_control_request *req;
	int notify;

	if (!fe || !fe->connected)
		return -EPROBE_DEFER;

	mutex_lock(&fe->req_lock);

	fe->rsp_ready = false;

	req = RING_GET_REQUEST(&fe->ring, fe->ring.req_prod_pvt);
	*req = *req_in;
	req->req_id = 0; /* only one request in flight, id is not load-bearing here */
	fe->ring.req_prod_pvt++;

	RING_PUSH_REQUESTS_AND_CHECK_NOTIFY(&fe->ring, notify);
	if (notify)
		notify_remote_via_irq(fe->irq);

	if (!wait_event_timeout(fe->wq, fe->rsp_ready,
				msecs_to_jiffies(XEN_CONTROL_REQUEST_TIMEOUT_MS))) {
		mutex_unlock(&fe->req_lock);
		pr_err("xen-control: timed out waiting for backend response (class %u op %u id %u)\n",
		       req_in->class, req_in->op, req_in->id);
		return -ETIMEDOUT;
	}
	*rsp_out = fe->rsp;

	mutex_unlock(&fe->req_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(xen_control_front_request);

static irqreturn_t xen_control_front_irq(int irq, void *data)
{
	struct xen_control_front *fe = data;
	struct xen_control_response rsp;
	int more;

	do {
		while (RING_HAS_UNCONSUMED_RESPONSES(&fe->ring)) {
			rsp = *RING_GET_RESPONSE(&fe->ring, fe->ring.rsp_cons);
			fe->ring.rsp_cons++;

			if (rsp.req_id == XEN_CONTROL_EVENT_REQ_ID) {
				if (rsp.class < ARRAY_SIZE(xc_event_handlers) &&
				    xc_event_handlers[rsp.class])
					xc_event_handlers[rsp.class](&rsp);
				continue;
			}

			fe->rsp = rsp;
			fe->rsp_ready = true;
			wake_up(&fe->wq);
		}
		RING_FINAL_CHECK_FOR_RESPONSES(&fe->ring, more);
	} while (more);

	return IRQ_HANDLED;
}

static int xen_control_front_probe(struct xenbus_device *dev,
				   const struct xenbus_device_id *id)
{
	struct xen_control_front *fe;
	struct xen_control_sring *sring;
	struct xenbus_transaction xbt;
	evtchn_port_t evtchn;
	grant_ref_t gref_head;
	int ret;

	fe = devm_kzalloc(&dev->dev, sizeof(*fe), GFP_KERNEL);
	if (!fe)
		return -ENOMEM;
	fe->dev = dev;
	fe->irq = -1;
	fe->ref = -1;
	mutex_init(&fe->req_lock);
	init_waitqueue_head(&fe->wq);
	dev_set_drvdata(&dev->dev, fe);

	sring = (struct xen_control_sring *)__get_free_page(GFP_KERNEL | __GFP_ZERO);
	if (!sring)
		return -ENOMEM;
	SHARED_RING_INIT(sring);
	FRONT_RING_INIT(&fe->ring, sring, XEN_PAGE_SIZE);

	ret = xenbus_alloc_evtchn(dev, &evtchn);
	if (ret)
		goto error;

	fe->irq = bind_evtchn_to_irqhandler(evtchn, xen_control_front_irq,
					    0, "xen-control-front", fe);
	if (fe->irq < 0) {
		ret = fe->irq;
		goto error;
	}

	ret = gnttab_alloc_grant_references(1, &gref_head);
	if (ret < 0)
		goto error;
	ret = gnttab_claim_grant_reference(&gref_head);
	if (ret < 0)
		goto error;
	fe->ref = ret;
	gnttab_grant_foreign_access_ref(fe->ref, dev->otherend_id,
					virt_to_gfn((void *)sring), 0);

again:
	ret = xenbus_transaction_start(&xbt);
	if (ret) {
		xenbus_dev_fatal(dev, ret, "starting transaction");
		goto error;
	}
	ret = xenbus_printf(xbt, dev->nodename, "ring-ref", "%u", fe->ref);
	if (ret)
		goto error_xenbus;
	ret = xenbus_printf(xbt, dev->nodename, "port", "%u", evtchn);
	if (ret)
		goto error_xenbus;
	ret = xenbus_transaction_end(xbt, 0);
	if (ret) {
		if (ret == -EAGAIN)
			goto again;
		xenbus_dev_fatal(dev, ret, "completing transaction");
		goto error;
	}

	xenbus_switch_state(dev, XenbusStateInitialised);
	xc_fe = fe;
	return 0;

error_xenbus:
	xenbus_transaction_end(xbt, 1);
	xenbus_dev_fatal(dev, ret, "writing xenstore");
error:
	if (fe->irq >= 0)
		unbind_from_irqhandler(fe->irq, fe);
	free_page((unsigned long)sring);
	return ret;
}

static void xen_control_front_remove(struct xenbus_device *dev)
{
	struct xen_control_front *fe = dev_get_drvdata(&dev->dev);

	if (!fe)
		return;

	mutex_lock(&xc_fe_conn_lock);
	if (xc_fe == fe)
		xc_fe = NULL;
	mutex_unlock(&xc_fe_conn_lock);

	if (fe->irq >= 0)
		unbind_from_irqhandler(fe->irq, fe);
	if (fe->ref != -1)
		gnttab_end_foreign_access(fe->ref, virt_to_page(fe->ring.sring));
	else if (fe->ring.sring)
		free_page((unsigned long)fe->ring.sring);
}

static void xen_control_front_changed(struct xenbus_device *dev,
				      enum xenbus_state backend_state)
{
	struct xen_control_front *fe = dev_get_drvdata(&dev->dev);

	switch (backend_state) {
	case XenbusStateInitialising:
	case XenbusStateInitialised:
	case XenbusStateReconfiguring:
	case XenbusStateReconfigured:
	case XenbusStateUnknown:
		break;
	case XenbusStateInitWait:
		break;
	case XenbusStateConnected:
		mutex_lock(&xc_fe_conn_lock);
		fe->connected = true;
		mutex_unlock(&xc_fe_conn_lock);
		xenbus_switch_state(dev, XenbusStateConnected);
		break;
	case XenbusStateClosed:
		if (dev->state == XenbusStateClosed)
			break;
		fallthrough;
	case XenbusStateClosing:
		mutex_lock(&xc_fe_conn_lock);
		fe->connected = false;
		mutex_unlock(&xc_fe_conn_lock);
		xenbus_frontend_closed(dev);
		break;
	}
}

static const struct xenbus_device_id xen_control_front_ids[] = {
	{ "control" },
	{ "" }
};

static struct xenbus_driver xen_control_front_driver = {
	.ids = xen_control_front_ids,
	.probe = xen_control_front_probe,
	.remove = xen_control_front_remove,
	.otherend_changed = xen_control_front_changed,
};

static int __init xen_control_front_init(void)
{
	if (!xen_domain())
		return -ENODEV;

	pr_info("xen-control: frontend driver loaded\n");
	return xenbus_register_frontend(&xen_control_front_driver);
}
module_init(xen_control_front_init);

static void __exit xen_control_front_exit(void)
{
	xenbus_unregister_driver(&xen_control_front_driver);
}
module_exit(xen_control_front_exit);

MODULE_DESCRIPTION("Xen paravirtualized clk/gpio/regulator/reset control - frontend");
MODULE_LICENSE("GPL");
