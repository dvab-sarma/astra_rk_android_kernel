// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2026 Venkata Atchuta Bheemeswara Sarma Darbha */
/*
 * Xen para-virtual block device frontend for our own custom "vblk"
 * protocol (vblkif.h) - NOT real Xen blkif, paired with the userspace
 * backend_vblk.c class in xen-pvbackend on PVM. Presents /dev/xvdb..e
 * with the exact same naming xen-blkfront.c would, so nothing in
 * AVM's fstab/initramfs needs to change.
 *
 * Bounce-buffers every request, packing bytes contiguously across
 * page boundaries to match the backend's single pread()/pwrite() of
 * the whole granted-page span - NOT one page per bio segment (that
 * was a real, found-and-fixed data-corruption bug: see
 * vblk_fill_bounce()/vblk_drain_bounce_to_bio() below). Not zero-copy
 * on the frontend side - a deliberate simplicity tradeoff; the backend
 * side (map once, pread/pwrite straight into/out of the granted
 * pages) is zero-copy as usual.
 */
#define pr_fmt(fmt) "xen-vblk-front: " fmt

#include <linux/module.h>
#include <linux/blk-mq.h>
#include <linux/blkdev.h>
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <linux/highmem.h>

#include <xen/xen.h>
#include <xen/events.h>
#include <xen/grant_table.h>
#include <xen/interface/grant_table.h>
#include <xen/xenbus.h>
#include <xen/page.h>

#include "vblkif.h"

#define DEV_NAME "xvd"

static int vblk_major;

static const struct block_device_operations vblk_fops = {
	.owner = THIS_MODULE,
};

struct vblk_info {
	struct xenbus_device *xbdev;
	spinlock_t lock;

	struct page *ring_pg;
	struct vblk_sring_hdr *sring;
	union vblk_ring_entry *ents;
	grant_ref_t ring_gref;
	int evtchn;
	int irq;

	uint32_t req_prod_pvt;
	uint32_t rsp_cons;

	struct request *shadow[VBLK_RING_NR_ENTS];
	struct page *bounce[VBLK_RING_NR_ENTS][VBLK_MAX_PAGES_PER_REQ];
	grant_ref_t bounce_gref[VBLK_RING_NR_ENTS][VBLK_MAX_PAGES_PER_REQ];
	unsigned int bounce_nr[VBLK_RING_NR_ENTS];

	struct gendisk *gd;
	struct blk_mq_tag_set tag_set;
	uint64_t capacity_bytes;
	int readonly;
};

static void vblk_free_bounce(struct vblk_info *vi, unsigned int slot);

/* Copy a request's real bio pages into freshly allocated bounce pages,
 * packing bytes contiguously across page boundaries (for WRITE), or
 * just allocate them (for READ - filled in on completion). The backend
 * does one pread()/pwrite() of exactly blk_rq_bytes(rq) bytes against
 * the packed, contiguous mapping of all granted pages - it has no idea
 * where bio-segment boundaries fall, so this side must pack the same
 * way (no per-segment padding) or the two sides disagree on layout for
 * any request whose segments aren't all exactly PAGE_SIZE.
 * Returns nr pages used, or 0 on allocation failure. */
static unsigned int vblk_fill_bounce(struct vblk_info *vi, unsigned int slot,
				      struct request *rq, bool is_write)
{
	struct req_iterator iter;
	struct bio_vec bv;
	unsigned int n = 0;
	unsigned int page_off = 0;
	void *cur_map = NULL;

	rq_for_each_segment(bv, rq, iter) {
		size_t seg_off = 0;
		size_t seg_len = bv.bv_len;
		void *src = is_write ? kmap_local_page(bv.bv_page) : NULL;

		while (seg_len > 0) {
			size_t chunk;

			if (!cur_map) {
				struct page *pg;

				if (n >= VBLK_MAX_PAGES_PER_REQ) {
					if (src)
						kunmap_local(src);
					goto fail;
				}
				pg = alloc_page(GFP_ATOMIC);
				if (!pg) {
					if (src)
						kunmap_local(src);
					goto fail;
				}
				vi->bounce[slot][n] = pg;
				cur_map = kmap_local_page(pg);
				page_off = 0;
			}

			chunk = min(seg_len, (size_t)PAGE_SIZE - page_off);
			if (is_write)
				memcpy((char *)cur_map + page_off,
				       (char *)src + bv.bv_offset + seg_off,
				       chunk);

			page_off += chunk;
			seg_off += chunk;
			seg_len -= chunk;

			if (page_off == PAGE_SIZE) {
				kunmap_local(cur_map);
				cur_map = NULL;
				n++;
			}
		}
		if (src)
			kunmap_local(src);
	}

	if (cur_map) {
		if (is_write && page_off < PAGE_SIZE)
			memset((char *)cur_map + page_off, 0,
			       PAGE_SIZE - page_off);
		kunmap_local(cur_map);
		n++;
	}

	vi->bounce_nr[slot] = n;
	return n;

fail:
	vi->bounce_nr[slot] = n;
	vblk_free_bounce(vi, slot);
	return 0;
}

static void vblk_drain_bounce_to_bio(struct vblk_info *vi, unsigned int slot,
				      struct request *rq)
{
	struct req_iterator iter;
	struct bio_vec bv;
	unsigned int n = 0;
	unsigned int page_off = 0;
	void *cur_map = NULL;

	rq_for_each_segment(bv, rq, iter) {
		size_t seg_off = 0;
		size_t seg_len = bv.bv_len;
		void *dst = kmap_local_page(bv.bv_page);

		while (seg_len > 0) {
			size_t chunk;

			if (!cur_map) {
				if (n >= vi->bounce_nr[slot]) {
					kunmap_local(dst);
					return;
				}
				cur_map = kmap_local_page(vi->bounce[slot][n]);
				page_off = 0;
			}

			chunk = min(seg_len, (size_t)PAGE_SIZE - page_off);
			memcpy((char *)dst + bv.bv_offset + seg_off,
			       (char *)cur_map + page_off, chunk);

			page_off += chunk;
			seg_off += chunk;
			seg_len -= chunk;

			if (page_off == PAGE_SIZE) {
				kunmap_local(cur_map);
				cur_map = NULL;
				n++;
			}
		}
		kunmap_local(dst);
	}

	if (cur_map)
		kunmap_local(cur_map);
}

static void vblk_free_bounce(struct vblk_info *vi, unsigned int slot)
{
	unsigned int i;

	for (i = 0; i < vi->bounce_nr[slot]; i++) {
		if (vi->bounce_gref[slot][i]) {
			gnttab_end_foreign_access(vi->bounce_gref[slot][i], NULL);
			vi->bounce_gref[slot][i] = 0;
		}
		if (vi->bounce[slot][i]) {
			__free_page(vi->bounce[slot][i]);
			vi->bounce[slot][i] = NULL;
		}
	}
	vi->bounce_nr[slot] = 0;
}

static blk_status_t vblk_queue_rq(struct blk_mq_hw_ctx *hctx,
				   const struct blk_mq_queue_data *qd)
{
	struct vblk_info *vi = hctx->queue->queuedata;
	struct request *rq = qd->rq;
	unsigned long flags;
	unsigned int slot, n, i;
	struct vblk_request *req;
	uint8_t op;
	bool is_write;

	switch (req_op(rq)) {
	case REQ_OP_READ:
		op = VBLK_OP_READ;
		is_write = false;
		break;
	case REQ_OP_WRITE:
		op = VBLK_OP_WRITE;
		is_write = true;
		break;
	case REQ_OP_FLUSH:
		op = VBLK_OP_FLUSH;
		is_write = false;
		break;
	default:
		blk_mq_start_request(rq);
		blk_mq_end_request(rq, BLK_STS_NOTSUPP);
		return BLK_STS_OK;
	}

	blk_mq_start_request(rq);

	spin_lock_irqsave(&vi->lock, flags);

	if (vi->req_prod_pvt - vi->rsp_cons >= VBLK_RING_NR_ENTS) {
		spin_unlock_irqrestore(&vi->lock, flags);
		blk_mq_stop_hw_queue(hctx);
		return BLK_STS_DEV_RESOURCE;
	}

	slot = vi->req_prod_pvt % VBLK_RING_NR_ENTS;

	n = 0;
	if (op != VBLK_OP_FLUSH) {
		n = vblk_fill_bounce(vi, slot, rq, is_write);
		if (n == 0 && blk_rq_bytes(rq) != 0) {
			spin_unlock_irqrestore(&vi->lock, flags);
			blk_mq_end_request(rq, BLK_STS_RESOURCE);
			return BLK_STS_OK;
		}
		for (i = 0; i < n; i++) {
			int gref = gnttab_grant_foreign_access(
				vi->xbdev->otherend_id,
				xen_page_to_gfn(vi->bounce[slot][i]), 0);
			if (gref < 0) {
				vblk_free_bounce(vi, slot);
				spin_unlock_irqrestore(&vi->lock, flags);
				blk_mq_end_request(rq, BLK_STS_RESOURCE);
				return BLK_STS_OK;
			}
			vi->bounce_gref[slot][i] = gref;
		}
	}

	req = &vi->ents[slot].req;
	req->id = vi->req_prod_pvt;
	req->op = op;
	req->nr_pages = n;
	req->pad0 = 0;
	req->offset = (uint64_t)blk_rq_pos(rq) << SECTOR_SHIFT;
	req->length = blk_rq_bytes(rq);
	for (i = 0; i < n; i++)
		req->gref[i] = vi->bounce_gref[slot][i];

	vi->shadow[slot] = rq;
	vi->req_prod_pvt++;

	wmb();
	vi->sring->req_prod = vi->req_prod_pvt;
	mb();

	spin_unlock_irqrestore(&vi->lock, flags);

	/* REVERTED (not confirmed as the cause, but the newest and most
	 * timing-sensitive change when a real hang showed up): notify on
	 * every request again, instead of only on an empty->non-empty
	 * ring transition. See git history for the attempted optimization
	 * if revisiting this. */
	notify_remote_via_evtchn(vi->evtchn);
	return BLK_STS_OK;
}

static irqreturn_t vblk_interrupt(int irq, void *dev_id)
{
	struct vblk_info *vi = dev_id;
	unsigned long flags;
	uint32_t rp, cons;
	bool was_full;

	spin_lock_irqsave(&vi->lock, flags);

	was_full = (vi->req_prod_pvt - vi->rsp_cons >= VBLK_RING_NR_ENTS);

	rmb();
	rp = vi->sring->rsp_prod;
	rmb();

	for (cons = vi->rsp_cons; cons != rp; cons++) {
		unsigned int slot = cons % VBLK_RING_NR_ENTS;
		struct vblk_response rsp = vi->ents[slot].rsp;
		struct request *rq = vi->shadow[slot];

		vi->shadow[slot] = NULL;
		if (!rq)
			continue;

		if (rsp.status == VBLK_STATUS_OK && req_op(rq) == REQ_OP_READ)
			vblk_drain_bounce_to_bio(vi, slot, rq);
		vblk_free_bounce(vi, slot);

		blk_mq_end_request(rq, rsp.status == VBLK_STATUS_OK ?
				    BLK_STS_OK : BLK_STS_IOERR);
	}
	vi->rsp_cons = cons;

	if (was_full && vi->req_prod_pvt - vi->rsp_cons < VBLK_RING_NR_ENTS)
		blk_mq_start_stopped_hw_queues(vi->gd->queue, true);

	spin_unlock_irqrestore(&vi->lock, flags);
	return IRQ_HANDLED;
}

static const struct blk_mq_ops vblk_mq_ops = {
	.queue_rq = vblk_queue_rq,
};

static int vblk_connect_backend(struct xenbus_device *dev, struct vblk_info *vi)
{
	struct xenbus_transaction xbt;
	int ret, evtchn;

	vi->ring_pg = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!vi->ring_pg)
		return -ENOMEM;
	vi->sring = page_address(vi->ring_pg);
	vi->ents = (union vblk_ring_entry *)((char *)vi->sring +
					     sizeof(*vi->sring));

	ret = gnttab_grant_foreign_access(dev->otherend_id,
					  xen_page_to_gfn(vi->ring_pg), 0);
	if (ret < 0)
		goto error_page;
	vi->ring_gref = ret;

	ret = xenbus_alloc_evtchn(dev, &evtchn);
	if (ret)
		goto error_grant;
	vi->evtchn = evtchn;

	ret = bind_evtchn_to_irqhandler(evtchn, vblk_interrupt, 0,
					 "xen-vblk-front", vi);
	if (ret < 0)
		goto error_evtchn;
	vi->irq = ret;

again:
	ret = xenbus_transaction_start(&xbt);
	if (ret) {
		xenbus_dev_fatal(dev, ret, "starting transaction");
		goto error_irq;
	}
	ret = xenbus_printf(xbt, dev->nodename, "page-gref", "%u",
			     vi->ring_gref);
	if (ret)
		goto error_xenbus;
	ret = xenbus_printf(xbt, dev->nodename, "event-channel", "%u",
			     evtchn);
	if (ret)
		goto error_xenbus;
	ret = xenbus_transaction_end(xbt, 0);
	if (ret) {
		if (ret == -EAGAIN)
			goto again;
		xenbus_dev_fatal(dev, ret, "completing transaction");
		goto error_irq;
	}

	xenbus_switch_state(dev, XenbusStateInitialised);
	return 0;

error_xenbus:
	xenbus_transaction_end(xbt, 1);
error_irq:
	unbind_from_irqhandler(vi->irq, vi);
	vi->irq = -1;
error_evtchn:
	xenbus_free_evtchn(dev, evtchn);
error_grant:
	gnttab_end_foreign_access(vi->ring_gref, NULL);
error_page:
	__free_page(vi->ring_pg);
	vi->ring_pg = NULL;
	return ret;
}

static int vblk_create_gendisk(struct vblk_info *vi)
{
	struct queue_limits lim = {
		.max_hw_sectors = (VBLK_MAX_PAGES_PER_REQ * VBLK_PAGE_SIZE) >> SECTOR_SHIFT,
		.max_segments = VBLK_MAX_PAGES_PER_REQ,
		.max_segment_size = VBLK_PAGE_SIZE,
		.logical_block_size = 512,
		.physical_block_size = 512,
		.features = BLK_FEAT_WRITE_CACHE,
	};
	struct gendisk *gd;
	unsigned int vdevice, offset;
	int err;

	err = xenbus_scanf(XBT_NIL, vi->xbdev->nodename, "virtual-device",
			    "%u", &vdevice);
	if (err != 1)
		return -ENODEV;
	offset = (vdevice & 0xff) / 16;

	memset(&vi->tag_set, 0, sizeof(vi->tag_set));
	vi->tag_set.ops = &vblk_mq_ops;
	vi->tag_set.nr_hw_queues = 1;
	vi->tag_set.queue_depth = VBLK_RING_NR_ENTS;
	vi->tag_set.numa_node = NUMA_NO_NODE;
	vi->tag_set.driver_data = vi;

	err = blk_mq_alloc_tag_set(&vi->tag_set);
	if (err)
		return err;

	gd = blk_mq_alloc_disk(&vi->tag_set, &lim, vi);
	if (IS_ERR(gd)) {
		err = PTR_ERR(gd);
		goto out_free_tag_set;
	}

	snprintf(gd->disk_name, DISK_NAME_LEN, "%s%c", DEV_NAME, 'a' + offset);
	gd->major = vblk_major;
	gd->first_minor = offset;
	gd->minors = 1;
	gd->fops = &vblk_fops;
	gd->private_data = vi;
	gd->flags |= GENHD_FL_NO_PART;
	set_capacity(gd, vi->capacity_bytes >> SECTOR_SHIFT);
	if (vi->readonly)
		set_disk_ro(gd, 1);

	vi->gd = gd;
	return 0;

out_free_tag_set:
	blk_mq_free_tag_set(&vi->tag_set);
	return err;
}

static void vblk_connect(struct xenbus_device *dev)
{
	struct vblk_info *vi = dev_get_drvdata(&dev->dev);
	uint32_t bytes_lo = 0, bytes_hi = 0;
	int err;

	if (dev->state == XenbusStateConnected)
		return;

	err = xenbus_scanf(XBT_NIL, dev->otherend, "bytes", "%u", &bytes_lo);
	if (err != 1) {
		xenbus_dev_fatal(dev, -ENODEV, "reading backend 'bytes'");
		return;
	}
	xenbus_scanf(XBT_NIL, dev->otherend, "bytes-hi", "%u", &bytes_hi);
	vi->capacity_bytes = ((uint64_t)bytes_hi << 32) | bytes_lo;
	vi->readonly = xenbus_read_unsigned(dev->otherend, "readonly", 0);

	err = vblk_create_gendisk(vi);
	if (err) {
		xenbus_dev_fatal(dev, err, "creating gendisk");
		return;
	}

	xenbus_switch_state(dev, XenbusStateConnected);

	err = device_add_disk(&dev->dev, vi->gd, NULL);
	if (err) {
		pr_err("device_add_disk failed: %d\n", err);
		put_disk(vi->gd);
		blk_mq_free_tag_set(&vi->tag_set);
		vi->gd = NULL;
	}
}

static int vblk_probe(struct xenbus_device *dev,
		       const struct xenbus_device_id *id)
{
	struct vblk_info *vi;

	vi = kzalloc(sizeof(*vi), GFP_KERNEL);
	if (!vi)
		return -ENOMEM;

	vi->xbdev = dev;
	vi->irq = -1;
	spin_lock_init(&vi->lock);
	dev_set_drvdata(&dev->dev, vi);

	return 0;
}

static void vblk_disconnect_backend(struct vblk_info *vi)
{
	unsigned int slot;

	if (vi->irq >= 0)
		unbind_from_irqhandler(vi->irq, vi);
	vi->irq = -1;
	if (vi->evtchn)
		xenbus_free_evtchn(vi->xbdev, vi->evtchn);
	vi->evtchn = 0;
	if (vi->ring_gref) {
		gnttab_end_foreign_access(vi->ring_gref, NULL);
		vi->ring_gref = 0;
	}
	if (vi->ring_pg) {
		__free_page(vi->ring_pg);
		vi->ring_pg = NULL;
	}
	for (slot = 0; slot < VBLK_RING_NR_ENTS; slot++)
		vblk_free_bounce(vi, slot);
}

static void vblk_remove(struct xenbus_device *dev)
{
	struct vblk_info *vi = dev_get_drvdata(&dev->dev);

	if (vi->gd) {
		del_gendisk(vi->gd);
		put_disk(vi->gd);
		blk_mq_free_tag_set(&vi->tag_set);
	}
	vblk_disconnect_backend(vi);
	kfree(vi);
}

static void vblk_backend_changed(struct xenbus_device *dev,
				  enum xenbus_state backend_state)
{
	struct vblk_info *vi = dev_get_drvdata(&dev->dev);

	switch (backend_state) {
	case XenbusStateInitWait:
		if (dev->state != XenbusStateInitialising)
			break;
		vblk_connect_backend(dev, vi);
		break;

	case XenbusStateInitialising:
	case XenbusStateInitialised:
	case XenbusStateReconfiguring:
	case XenbusStateReconfigured:
	case XenbusStateUnknown:
		break;

	case XenbusStateConnected:
		vblk_connect(dev);
		break;

	case XenbusStateClosed:
		if (dev->state == XenbusStateClosed)
			break;
		fallthrough;
	case XenbusStateClosing:
		xenbus_frontend_closed(dev);
		break;
	}
}

static const struct xenbus_device_id vblk_ids[] = {
	{ "vblk" },
	{ "" }
};

static struct xenbus_driver vblk_driver = {
	.ids = vblk_ids,
	.probe = vblk_probe,
	.remove = vblk_remove,
	.otherend_changed = vblk_backend_changed,
	.not_essential = true,
};

static int __init xen_vblk_init(void)
{
	int ret;

	if (!xen_domain())
		return -ENODEV;

	ret = register_blkdev(0, "xenvblk");
	if (ret < 0)
		return ret;
	vblk_major = ret;

	ret = xenbus_register_frontend(&vblk_driver);
	if (ret)
		unregister_blkdev(vblk_major, "xenvblk");
	return ret;
}

static void __exit xen_vblk_exit(void)
{
	xenbus_unregister_driver(&vblk_driver);
	unregister_blkdev(vblk_major, "xenvblk");
}

module_init(xen_vblk_init);
module_exit(xen_vblk_exit);

MODULE_DESCRIPTION("Xen virtual block device frontend (custom vblk protocol)");
MODULE_AUTHOR("Venkata Atchuta Bheemeswara Sarma Darbha");
MODULE_LICENSE("GPL");
MODULE_ALIAS("xen:vblk");
