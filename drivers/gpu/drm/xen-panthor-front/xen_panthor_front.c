// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2026 Venkata Atchuta Bheemeswara Sarma Darbha */
#include <asm/cacheflush.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/mutex.h>
#include <linux/interrupt.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/workqueue.h>
#include <linux/atomic.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/list.h>
#include <linux/scatterlist.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pgtable.h>

#include "xen_panthor_front.h"

#include <xen/xen.h>
#include <xen/xenbus.h>
#include <xen/events.h>
#include <xen/grant_table.h>
#include <xen/page.h>

#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_prime.h>
#include <drm/drm_syncobj.h>
#include <drm/panthor_drm.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-chain.h>
#include <linux/kref.h>

#include "panthorif.h"

#define DRIVER_NAME "panthor"
#define DRIVER_DESC "Xen Panthor ioctl-forwarding frontend"
#define DRIVER_MAJOR 1
#define DRIVER_MINOR 5

struct xen_panthor_carveout_link {
	struct list_head list;
	struct dma_buf *dmabuf;
	struct drm_gem_object *obj;
	u64 offset;
	u32 nr_pages;
};

static LIST_HEAD(xen_panthor_carveout_links);
static DEFINE_MUTEX(xen_panthor_carveout_lock);

static void xen_panthor_carveout_link_add(struct dma_buf *dmabuf, u64 offset,
					  u32 nr_pages, struct drm_gem_object *obj)
{
	struct xen_panthor_carveout_link *l;

	if (!dmabuf || !nr_pages)
		return;
	mutex_lock(&xen_panthor_carveout_lock);
	list_for_each_entry(l, &xen_panthor_carveout_links, list) {
		if (l->dmabuf == dmabuf) {
			l->offset = offset;
			l->nr_pages = nr_pages;
			if (obj)
				l->obj = obj;
			mutex_unlock(&xen_panthor_carveout_lock);
			return;
		}
	}
	l = kzalloc(sizeof(*l), GFP_KERNEL);
	if (!l) {
		mutex_unlock(&xen_panthor_carveout_lock);
		return;
	}
	get_dma_buf(dmabuf);
	l->dmabuf = dmabuf;
	l->obj = obj;
	l->offset = offset;
	l->nr_pages = nr_pages;
	list_add(&l->list, &xen_panthor_carveout_links);
	mutex_unlock(&xen_panthor_carveout_lock);
}

static void xen_panthor_carveout_link_clear_obj(struct drm_gem_object *obj)
{
	struct xen_panthor_carveout_link *l;

	if (!obj)
		return;
	mutex_lock(&xen_panthor_carveout_lock);
	list_for_each_entry(l, &xen_panthor_carveout_links, list) {
		if (l->obj == obj)
			l->obj = NULL;
	}
	mutex_unlock(&xen_panthor_carveout_lock);
}

static void xen_panthor_carveout_link_del(struct dma_buf *dmabuf)
{
	struct xen_panthor_carveout_link *l, *tmp;

	if (!dmabuf)
		return;
	mutex_lock(&xen_panthor_carveout_lock);
	list_for_each_entry_safe(l, tmp, &xen_panthor_carveout_links, list) {
		if (l->dmabuf != dmabuf)
			continue;
		list_del(&l->list);
		dma_buf_put(l->dmabuf);
		kfree(l);
		break;
	}
	mutex_unlock(&xen_panthor_carveout_lock);
}

struct xen_panthor_bo {
	struct drm_gem_shmem_object shmem;
	u32 avm_handle;
	u32 client_id;
	bool exported;
	bool use_carveout;
	u64 carveout_offset;
	u64 carveout_ipa;
};

struct xen_panthor_signal {
	u32 handle;
	u64 point;
	u32 flags;
};

struct xen_panthor_job {
	struct list_head list;
	struct work_struct work;
	struct drm_file *file;
	u32 job_id;
	u32 n_signal;
	struct xen_panthor_signal signals[32];
	struct dma_fence *done_fence;
};

struct xen_panthor_file {
	struct drm_file *file;
	u32 client_id;
	spinlock_t job_lock;
	struct list_head pending_jobs;
};

struct xen_panthor_oob {
	struct page **pages;
	grant_ref_t *refs;
	u32 n_pages;
};

struct xen_panthor_device {
	struct drm_device drm;
	struct xenbus_device *xbdev;
	struct platform_device *pdev;
	struct panthorif_sring *ring;
	grant_ref_t gref;
	int evtchn;
	int irq;
	struct mutex req_lock;
	wait_queue_head_t wq;
	u32 next_id;
	atomic_t next_job_id;
	struct page *flush_page;
	atomic_t flush_id;
	u64 user_mmio_offset;
	struct xen_panthor_file *clients[PANTHORIF_MAX_CLIENTS + 1];
	spinlock_t client_lock;
	struct workqueue_struct *job_wq;
	bool drm_registered;
	u32 vm_bind_logs;
	u64 fence_ctx;
	atomic64_t fence_seq;
	void *vram_kva;
	u64 vram_ipa;
	u64 vram_size;
};

static struct xen_panthor_bo *to_xpbo(struct drm_gem_object *obj);
static int xen_panthor_gem_mmap(struct drm_gem_object *obj,
				struct vm_area_struct *vma);

static int xen_panthor_flush_one(int id, void *ptr, void *data)
{
	struct drm_gem_object *obj = ptr;
	struct xen_panthor_bo *bo;
	struct drm_gem_shmem_object *shmem;
	unsigned int i, n;

	(void)id;
	(void)data;
	if (!obj || !obj->funcs)
		return 0;
	if (obj->funcs->mmap == xen_panthor_gem_mmap) {
		bo = to_xpbo(obj);
		if (bo->use_carveout)
			return 0;
	}
	shmem = to_drm_gem_shmem_obj(obj);
	if (!shmem->pages)
		return 0;
	n = obj->size >> PAGE_SHIFT;
	for (i = 0; i < n; i++)
		if (shmem->pages[i])
			flush_dcache_page(shmem->pages[i]);
	return 0;
}

static void xen_panthor_flush_client_bos(struct drm_file *file)
{
	if (!file)
		return;
	spin_lock(&file->table_lock);
	idr_for_each(&file->object_idr, xen_panthor_flush_one, NULL);
	spin_unlock(&file->table_lock);
	wmb();
}

static void xen_panthor_bump_flush_id(struct xen_panthor_device *xpdev)
{
	u32 *p;

	if (!xpdev->flush_page)
		return;
	p = page_address(xpdev->flush_page);
	if (p)
		*p = (u32)atomic_inc_return(&xpdev->flush_id);
}

static struct xen_panthor_bo *to_xpbo(struct drm_gem_object *obj)
{
	return container_of(to_drm_gem_shmem_obj(obj), struct xen_panthor_bo, shmem);
}

static int xen_panthor_export_bo(struct xen_panthor_device *xpdev,
				 struct xen_panthor_file *xpf,
				 struct xen_panthor_bo *bo, u32 avm_handle,
				 u32 flags, u32 exclusive_vm_id);

static bool xen_panthor_rsp_ready(struct panthorif_sring *ring, u32 id,
				  struct panthorif_rsp *out)
{
	while (ring->rsp_cons != ring->rsp_prod) {
		struct panthorif_rsp *rsp =
			&ring->rsps[ring->rsp_cons % PANTHORIF_RING_DEPTH];

		if (rsp->id == id) {
			*out = *rsp;
			ring->rsp_cons++;
			return true;
		}
		/* Drop a stale reply (timed-out caller already moved on). */
		ring->rsp_cons++;
	}
	return false;
}

static void xen_panthor_oob_free(struct xen_panthor_oob *oob)
{
	u32 i;

	if (!oob)
		return;
	for (i = 0; i < oob->n_pages; i++) {
		if (oob->refs[i] != INVALID_GRANT_REF)
			gnttab_end_foreign_access(oob->refs[i], NULL);
		if (oob->pages[i])
			__free_page(oob->pages[i]);
	}
	kvfree(oob->pages);
	kvfree(oob->refs);
	kfree(oob);
}

static struct xen_panthor_oob *xen_panthor_grant_buf(domid_t domid, const void *buf,
						     u32 len, grant_ref_t *grefs,
						     u32 *nr_grefs, u32 *flags)
{
	u32 nbytes = ALIGN(len, PAGE_SIZE);
	u32 npages = nbytes >> PAGE_SHIFT;
	u32 i, nr_indirect, idx;
	struct xen_panthor_oob *oob;

	if (!len)
		return NULL;
	if (npages > PANTHORIF_MAX_OOB_PAGES)
		return ERR_PTR(-E2BIG);

	oob = kzalloc(sizeof(*oob), GFP_KERNEL);
	if (!oob)
		return ERR_PTR(-ENOMEM);
	oob->n_pages = npages + PANTHORIF_OOB_DIRECT;
	oob->pages = kvcalloc(oob->n_pages, sizeof(*oob->pages), GFP_KERNEL);
	oob->refs = kvcalloc(oob->n_pages, sizeof(*oob->refs), GFP_KERNEL);
	if (!oob->pages || !oob->refs) {
		xen_panthor_oob_free(oob);
		return ERR_PTR(-ENOMEM);
	}
	for (i = 0; i < oob->n_pages; i++)
		oob->refs[i] = INVALID_GRANT_REF;

	for (i = 0; i < npages; i++) {
		oob->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!oob->pages[i]) {
			xen_panthor_oob_free(oob);
			return ERR_PTR(-ENOMEM);
		}
		if (i * PAGE_SIZE < len)
			memcpy(page_address(oob->pages[i]), buf + i * PAGE_SIZE,
			       min_t(u32, PAGE_SIZE, len - i * PAGE_SIZE));
		oob->refs[i] = gnttab_grant_foreign_access(domid,
							   xen_page_to_gfn(oob->pages[i]), 0);
		if ((int)oob->refs[i] < 0) {
			xen_panthor_oob_free(oob);
			return ERR_PTR(-ENOMEM);
		}
	}

	if (npages <= PANTHORIF_OOB_DIRECT) {
		memcpy(grefs, oob->refs, npages * sizeof(*grefs));
		*nr_grefs = npages;
		oob->n_pages = npages;
		return oob;
	}

	*flags |= PANTHORIF_REQ_OOB_INDIRECT;
	nr_indirect = DIV_ROUND_UP(npages, PAGE_SIZE / sizeof(u32));
	if (nr_indirect > PANTHORIF_OOB_DIRECT) {
		xen_panthor_oob_free(oob);
		return ERR_PTR(-E2BIG);
	}

	idx = 0;
	for (i = 0; i < nr_indirect; i++) {
		u32 chunk = min_t(u32, PAGE_SIZE / sizeof(u32), npages - idx);

		oob->pages[npages + i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!oob->pages[npages + i]) {
			xen_panthor_oob_free(oob);
			return ERR_PTR(-ENOMEM);
		}
		memcpy(page_address(oob->pages[npages + i]), &oob->refs[idx],
		       chunk * sizeof(u32));
		oob->refs[npages + i] = gnttab_grant_foreign_access(domid,
				xen_page_to_gfn(oob->pages[npages + i]), 0);
		if ((int)oob->refs[npages + i] < 0) {
			xen_panthor_oob_free(oob);
			return ERR_PTR(-ENOMEM);
		}
		grefs[i] = oob->refs[npages + i];
		idx += chunk;
	}
	*nr_grefs = npages;
	oob->n_pages = npages + nr_indirect;
	return oob;
}

static int xen_panthor_call(struct xen_panthor_device *xpdev, u32 op, u32 client_id,
			    const void *in, u32 in_len, const void *oob, u32 oob_len,
			    void *out, u32 *out_len)
{
	struct panthorif_req *req;
	struct panthorif_rsp rsp;
	grant_ref_t dummy[PANTHORIF_OOB_DIRECT] = {};
	struct xen_panthor_oob *oob_grant = NULL;
	u32 id, flags = 0, nr_grefs = 0;
	int ret;

	if (in_len > PANTHORIF_INLINE)
		return -E2BIG;

	mutex_lock(&xpdev->req_lock);

	if (xpdev->ring->req_prod - xpdev->ring->req_cons >= PANTHORIF_RING_DEPTH) {
		mutex_unlock(&xpdev->req_lock);
		return -EBUSY;
	}

	if (oob_len) {
		oob_grant = xen_panthor_grant_buf(xpdev->xbdev->otherend_id, oob, oob_len,
						  dummy, &nr_grefs, &flags);
		if (IS_ERR(oob_grant)) {
			mutex_unlock(&xpdev->req_lock);
			return PTR_ERR(oob_grant);
		}
	}

	id = xpdev->next_id++;
	req = &xpdev->ring->reqs[xpdev->ring->req_prod % PANTHORIF_RING_DEPTH];
	memset(req, 0, sizeof(*req));
	req->id = id;
	req->op = op;
	req->client_id = client_id;
	req->flags = flags;
	req->data_len = in_len;
	req->oob_nr_pages = nr_grefs;
	if (nr_grefs && !(flags & PANTHORIF_REQ_OOB_INDIRECT))
		memcpy(req->oob_grefs, dummy, nr_grefs * sizeof(u32));
	else if (flags & PANTHORIF_REQ_OOB_INDIRECT)
		memcpy(req->oob_grefs, dummy, sizeof(dummy));
	if (in_len)
		memcpy(req->data, in, in_len);
	wmb();
	xpdev->ring->req_prod++;
	notify_remote_via_irq(xpdev->irq);

	/* Keep the lock so OOB grants stay valid until the reply, and a
	 * timed-out BO_CREATE cannot free grants the backend still maps.
	 * 8MB imported FBs need longer than 5s (export logged -ETIMEDOUT).
	 */
	ret = wait_event_interruptible_timeout(xpdev->wq,
					       xen_panthor_rsp_ready(xpdev->ring, id, &rsp),
					       msecs_to_jiffies(oob_len > 4096 ? 30000 : 8000));
	mutex_unlock(&xpdev->req_lock);

	xen_panthor_oob_free(oob_grant);

	if (ret == 0)
		return -ETIMEDOUT;
	if (ret < 0)
		return ret;
	if (out && out_len) {
		u32 n = min(*out_len, rsp.data_len);

		if (n)
			memcpy(out, rsp.data, n);
		*out_len = rsp.data_len;
	}
	return rsp.ret < 0 ? rsp.ret : 0;
}

#define XEN_PANTHOR_MAX_SYNCS 128

static const char *xen_panthor_fence_driver(struct dma_fence *f)
{
	return "xen-panthor";
}

static const char *xen_panthor_fence_timeline(struct dma_fence *f)
{
	return "job";
}

static const struct dma_fence_ops xen_panthor_fence_ops = {
	.get_driver_name = xen_panthor_fence_driver,
	.get_timeline_name = xen_panthor_fence_timeline,
};

struct xen_panthor_fence {
	struct dma_fence base;
	spinlock_t lock;
};

static struct dma_fence *xen_panthor_fence_alloc(struct xen_panthor_device *xpdev)
{
	struct xen_panthor_fence *f;

	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return NULL;
	spin_lock_init(&f->lock);
	dma_fence_init(&f->base, &xen_panthor_fence_ops, &f->lock,
		       xpdev->fence_ctx, atomic64_inc_return(&xpdev->fence_seq));
	return &f->base;
}

static bool xen_panthor_signal_matches(const struct xen_panthor_signal *sigs,
				       u32 n, u32 handle, u64 point)
{
	u32 i;

	for (i = 0; i < n; i++) {
		if (sigs[i].handle == handle && sigs[i].point == point)
			return true;
	}
	return false;
}

static int xen_panthor_wait_syncs(struct drm_file *file,
				  struct drm_panthor_obj_array *arr,
				  const struct xen_panthor_signal *local,
				  u32 n_local)
{
	struct drm_panthor_sync_op *ops;
	u32 i, nbytes;
	int ret = 0;

	if (!arr->count)
		return 0;
	if (arr->count > XEN_PANTHOR_MAX_SYNCS || arr->stride < sizeof(*ops) ||
	    arr->stride > 256)
		return -EINVAL;

	nbytes = arr->count * arr->stride;
	ops = kvzalloc(nbytes, GFP_KERNEL);
	if (!ops)
		return -ENOMEM;
	if (copy_from_user(ops, u64_to_user_ptr(arr->array), nbytes)) {
		kvfree(ops);
		return -EFAULT;
	}

	for (i = 0; i < arr->count; i++) {
		struct drm_panthor_sync_op *op =
			(void *)ops + i * arr->stride;
		struct dma_fence *fence;

		if (op->flags & DRM_PANTHOR_SYNC_OP_SIGNAL)
			continue;
		if (xen_panthor_signal_matches(local, n_local, op->handle,
					       op->timeline_value))
			continue;
		ret = drm_syncobj_find_fence(file, op->handle, op->timeline_value,
					     0, &fence);
		/*
		 * Empty syncobj (imported BO after EXPORT_SYNC_FILE failed,
		 * or a timeline point not submitted yet). Native panthor
		 * attaches the job fence at submit; if nothing is there,
		 * there is no GPU writer — treat as idle.
		 */
		if (ret == -EINVAL || ret == -ENOENT) {
			pr_info_ratelimited("xen-panthor: wait_syncs skip empty handle=%u pt=%llu flags=0x%x ret=%d\n",
					    op->handle, op->timeline_value,
					    op->flags, ret);
			ret = 0;
			continue;
		}
		if (ret)
			break;
		ret = dma_fence_wait(fence, true);
		dma_fence_put(fence);
		if (ret)
			break;
	}
	kvfree(ops);
	return ret;
}

static int xen_panthor_collect_signals(struct drm_file *file,
				       struct drm_panthor_obj_array *arr,
				       struct xen_panthor_signal *out, u32 *n_out,
				       u32 max)
{
	struct drm_panthor_sync_op *ops;
	u32 i, nbytes, n = *n_out;

	if (!arr->count)
		return 0;
	if (arr->count > XEN_PANTHOR_MAX_SYNCS || arr->stride < sizeof(*ops) ||
	    arr->stride > 256)
		return -EINVAL;

	nbytes = arr->count * arr->stride;
	ops = kvzalloc(nbytes, GFP_KERNEL);
	if (!ops)
		return -ENOMEM;
	if (copy_from_user(ops, u64_to_user_ptr(arr->array), nbytes)) {
		kvfree(ops);
		return -EFAULT;
	}
	for (i = 0; i < arr->count; i++) {
		struct drm_panthor_sync_op *op = (void *)ops + i * arr->stride;

		if (!(op->flags & DRM_PANTHOR_SYNC_OP_SIGNAL))
			continue;
		if (n >= max) {
			kvfree(ops);
			return -E2BIG;
		}
		out[n].handle = op->handle;
		out[n].point = op->timeline_value;
		out[n].flags = op->flags;
		n++;
	}
	*n_out = n;
	kvfree(ops);
	return 0;
}

static void xen_panthor_signal_local(struct drm_file *file,
				     struct xen_panthor_signal *sigs, u32 n,
				     struct dma_fence *supplied)
{
	u32 i;

	for (i = 0; i < n; i++) {
		struct drm_syncobj *obj = drm_syncobj_find(file, sigs[i].handle);
		struct dma_fence *fence;

		if (!obj)
			continue;
		fence = supplied ? dma_fence_get(supplied) : dma_fence_get_stub();
		if (sigs[i].flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ) {
			struct dma_fence_chain *chain = dma_fence_chain_alloc();

			if (chain)
				drm_syncobj_add_point(obj, chain, fence, sigs[i].point);
			else
				drm_syncobj_replace_fence(obj, fence);
		} else {
			drm_syncobj_replace_fence(obj, fence);
		}
		dma_fence_put(fence);
		drm_syncobj_put(obj);
	}
}

static void xen_panthor_job_work(struct work_struct *work)
{
	struct xen_panthor_job *job = container_of(work, struct xen_panthor_job, work);

	if (job->done_fence) {
		dma_fence_signal(job->done_fence);
		dma_fence_put(job->done_fence);
	} else if (job->file) {
		xen_panthor_signal_local(job->file, job->signals, job->n_signal, NULL);
	}
	kfree(job);
}

static irqreturn_t xen_panthor_interrupt(int irq, void *dev_id)
{
	struct xen_panthor_device *xpdev = dev_id;
	struct panthorif_sring *ring = xpdev->ring;

	while (ring->evt_cons != ring->evt_prod) {
		struct panthorif_evt evt = ring->evts[ring->evt_cons % PANTHORIF_EVT_DEPTH];
		struct xen_panthor_file *xpf;
		struct xen_panthor_job *job, *tmp;
		unsigned long flags;

		ring->evt_cons++;
		if (evt.type != PANTHORIF_EVT_JOB_DONE)
			continue;
		xen_panthor_bump_flush_id(xpdev);

		spin_lock(&xpdev->client_lock);
		xpf = (evt.client_id <= PANTHORIF_MAX_CLIENTS) ?
			xpdev->clients[evt.client_id] : NULL;
		spin_unlock(&xpdev->client_lock);
		if (!xpf)
			continue;

		spin_lock_irqsave(&xpf->job_lock, flags);
		list_for_each_entry_safe(job, tmp, &xpf->pending_jobs, list) {
			if (job->job_id != evt.job_id)
				continue;
			list_del(&job->list);
			queue_work(xpdev->job_wq, &job->work);
			break;
		}
		spin_unlock_irqrestore(&xpf->job_lock, flags);
	}

	wake_up_interruptible(&xpdev->wq);
	return IRQ_HANDLED;
}

static int xen_panthor_ioctl_dev_query(struct drm_device *dev, void *data,
				       struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;
	struct drm_panthor_dev_query *uq = data;
	struct panthorif_dev_query_req req = { .type = uq->type, .out_size = uq->size };
	struct panthorif_dev_query_rsp rsp;
	u32 out_len = sizeof(rsp);
	int ret;

	if (uq->size > PANTHORIF_INLINE)
		return -E2BIG;
	ret = xen_panthor_call(xpdev, PANTHORIF_OP_DEV_QUERY, xpf->client_id,
			       &req, sizeof(req), NULL, 0, &rsp, &out_len);
	if (ret)
		return ret;
	uq->size = rsp.size;
	if (uq->pointer && rsp.size &&
	    copy_to_user(u64_to_user_ptr(uq->pointer), rsp.data,
			 min_t(u32, rsp.size, PANTHORIF_INLINE)))
		return -EFAULT;
	return 0;
}

static int xen_panthor_ioctl_vm_create(struct drm_device *dev, void *data,
				       struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;
	u32 out_len = sizeof(struct drm_panthor_vm_create);

	return xen_panthor_call(xpdev, PANTHORIF_OP_VM_CREATE, xpf->client_id,
				data, sizeof(struct drm_panthor_vm_create),
				NULL, 0, data, &out_len);
}

static int xen_panthor_ioctl_vm_destroy(struct drm_device *dev, void *data,
					struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;

	return xen_panthor_call(xpdev, PANTHORIF_OP_VM_DESTROY, xpf->client_id,
				data, sizeof(struct drm_panthor_vm_destroy),
				NULL, 0, NULL, NULL);
}

static int xen_panthor_ioctl_vm_get_state(struct drm_device *dev, void *data,
					  struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;
	u32 out_len = sizeof(struct drm_panthor_vm_get_state);

	return xen_panthor_call(xpdev, PANTHORIF_OP_VM_GET_STATE, xpf->client_id,
				data, sizeof(struct drm_panthor_vm_get_state),
				NULL, 0, data, &out_len);
}

static int xen_panthor_ioctl_vm_bind(struct drm_device *dev, void *data,
				     struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;
	struct drm_panthor_vm_bind *bind = data;
	struct panthorif_vm_bind req;
	struct drm_panthor_vm_bind_op *ops;
	struct xen_panthor_signal sigs[32];
	u32 i, nbytes, nsig = 0;
	int ret;

	if (!bind->ops.count)
		return 0;
	if (bind->ops.count > PANTHORIF_MAX_BIND_OPS ||
	    bind->ops.stride < sizeof(*ops) || bind->ops.stride > 256) {
		dev_err_ratelimited(&xpdev->xbdev->dev,
				    "VM_BIND bad array count=%u stride=%u\n",
				    bind->ops.count, bind->ops.stride);
		return -EINVAL;
	}

	nbytes = bind->ops.count * bind->ops.stride;
	ops = kvzalloc(nbytes, GFP_KERNEL);
	if (!ops)
		return -ENOMEM;
	if (copy_from_user(ops, u64_to_user_ptr(bind->ops.array), nbytes)) {
		kvfree(ops);
		return -EFAULT;
	}

	if (xpdev->vm_bind_logs < 8) {
		struct drm_panthor_vm_bind_op *op0 = (void *)ops;
		u32 t0 = op0->flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;

		dev_info(&xpdev->xbdev->dev,
			 "VM_BIND enter vm=%u count=%u stride=%u op0_type=%u bo=%u\n",
			 bind->vm_id, bind->ops.count, bind->ops.stride, t0,
			 op0->bo_handle);
		xpdev->vm_bind_logs++;
	}

	/* Collect SIGNALs first so same-ioctl WAITs can see them. */
	for (i = 0; i < bind->ops.count; i++) {
		struct drm_panthor_vm_bind_op *op = (void *)ops + i * bind->ops.stride;

		ret = xen_panthor_collect_signals(file, &op->syncs, sigs, &nsig, 32);
		if (ret) {
			dev_err_ratelimited(&xpdev->xbdev->dev,
					    "VM_BIND collect_signals ret=%d i=%u\n",
					    ret, i);
			kvfree(ops);
			return ret;
		}
	}
	for (i = 0; i < bind->ops.count; i++) {
		struct drm_panthor_vm_bind_op *op = (void *)ops + i * bind->ops.stride;

		ret = xen_panthor_wait_syncs(file, &op->syncs, sigs, nsig);
		if (ret) {
			dev_err_ratelimited(&xpdev->xbdev->dev,
					    "VM_BIND wait_syncs ret=%d i=%u count=%u stride=%u\n",
					    ret, i, op->syncs.count, op->syncs.stride);
			kvfree(ops);
			return ret;
		}
		memset(&op->syncs, 0, sizeof(op->syncs));
	}

	for (i = 0; i < bind->ops.count; i++) {
		struct drm_panthor_vm_bind_op *op =
			(void *)ops + i * bind->ops.stride;
		struct drm_gem_object *obj;
		struct xen_panthor_bo *bo;

		if ((op->flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK) !=
		    DRM_PANTHOR_VM_BIND_OP_TYPE_MAP || !op->bo_handle)
			continue;
		obj = drm_gem_object_lookup(file, op->bo_handle);
		if (!obj) {
			dev_err_ratelimited(&xpdev->xbdev->dev,
					    "VM_BIND no gem handle=%u\n",
					    op->bo_handle);
			kvfree(ops);
			return -ENOENT;
		}
		bo = to_xpbo(obj);
		{
			bool imported = drm_gem_is_imported(&bo->shmem.base);
			size_t bosz = bo->shmem.base.size;

			ret = xen_panthor_export_bo(xpdev, xpf, bo, op->bo_handle, 0, 0);
			if (!ret && bo->exported)
				op->bo_handle = bo->avm_handle;
			drm_gem_object_put(obj);
			if (ret) {
				dev_err_ratelimited(&xpdev->xbdev->dev,
						    "VM_BIND export bo=%u ret=%d imported=%d size=%zu\n",
						    op->bo_handle, ret, imported, bosz);
				kvfree(ops);
				return ret;
			}
		}
	}

	/*
	 * Syncs are waited/signaled locally. Native panthor rejects
	 * SYNC_ONLY with syncs.count==0 (-EINVAL). Drop those ops so a
	 * mixed MAP+SYNC_ONLY (or sync-only) bind does not fail the ioctl.
	 */
	{
		u32 n = 0, stride = bind->ops.stride;

		for (i = 0; i < bind->ops.count; i++) {
			struct drm_panthor_vm_bind_op *op =
				(void *)ops + i * stride;
			u32 type = op->flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;

			if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY)
				continue;
			if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP &&
			    (op->va == ~(u64)0 ||
			     !IS_ALIGNED(op->va | op->size, PAGE_SIZE)))
				continue;
			if (n != i)
				memcpy((void *)ops + n * stride, op, stride);
			n++;
		}
		if (!n) {
			kvfree(ops);
			xen_panthor_signal_local(file, sigs, nsig, NULL);
			return 0;
		}
		req.op_count = n;
		nbytes = n * stride;
	}

	req.vm_id = bind->vm_id;
	req.flags = 0;
	req.op_stride = bind->ops.stride;
	{
		struct drm_panthor_vm_bind_op *op0 = (void *)ops;
		u32 sent_type = op0->flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
		u64 sent_va = op0->va, sent_sz = op0->size;

		ret = xen_panthor_call(xpdev, PANTHORIF_OP_VM_BIND,
				       xpf->client_id, &req, sizeof(req),
				       ops, nbytes, NULL, NULL);
		kvfree(ops);
		if (ret) {
			dev_err_ratelimited(&xpdev->xbdev->dev,
					    "VM_BIND backend ret=%d ops=%u sent=%u vm=%u type=%u va=0x%llx size=%llu\n",
					    ret, bind->ops.count, req.op_count,
					    bind->vm_id, sent_type, sent_va,
					    sent_sz);
		}
	}
	if (!ret)
		xen_panthor_signal_local(file, sigs, nsig, NULL);
	return ret;
}

static void xen_panthor_gem_free(struct drm_gem_object *obj)
{
	struct xen_panthor_bo *bo = to_xpbo(obj);
	struct xen_panthor_device *xpdev =
		container_of(obj->dev, struct xen_panthor_device, drm);

	/*
	 * Imported GEMs are transient wrappers around a long-lived
	 * gralloc/heap dma_buf. Dropping the registry here made the
	 * next VM_BIND allocate a fresh empty carveout that HWC then
	 * posted before Mali finished the frame.
	 */
	xen_panthor_carveout_link_clear_obj(obj);
	if (!drm_gem_is_imported(obj) && obj->dma_buf)
		xen_panthor_carveout_link_del(obj->dma_buf);
	if (bo->exported && !drm_dev_is_unplugged(&xpdev->drm)) {
		struct panthorif_bo_destroy d = { .avm_handle = bo->avm_handle };

		xen_panthor_call(xpdev, PANTHORIF_OP_BO_DESTROY, bo->client_id,
				 &d, sizeof(d), NULL, 0, NULL, NULL);
	}
	/* export_bo / PRIME may leave a pin; shmem_free WARNs if it is still set. */
	if (!drm_gem_is_imported(obj)) {
		while (refcount_read(&bo->shmem.pages_pin_count))
			drm_gem_shmem_unpin(&bo->shmem);
	}
	drm_gem_shmem_free(&bo->shmem);
}

static int xen_panthor_sgt_to_gfns(struct sg_table *sgt, xen_pfn_t **gfns_out,
				   size_t *nr_out)
{
	struct sg_page_iter piter;
	xen_pfn_t *gfns;
	size_t nr = 0, i = 0;

	for_each_sgtable_page(sgt, &piter, 0)
		nr++;
	if (!nr || nr > (size_t)PANTHORIF_MAX_BO_PAGES)
		return -EINVAL;
	gfns = kvmalloc_array(nr, sizeof(*gfns), GFP_KERNEL);
	if (!gfns)
		return -ENOMEM;
	for_each_sgtable_page(sgt, &piter, 0)
		gfns[i++] = xen_page_to_gfn(sg_page_iter_page(&piter));
	*gfns_out = gfns;
	*nr_out = nr;
	return 0;
}

/*
 * Native BOs: pin shmem and grant those GFNs.
 * minigbm dma_heap PRIME imports have no shmem pages (import_no_map);
 * map the dma-buf and grant the heap pages instead. Never drm_gem_shmem_pin
 * an imported object — that WARNs and then drm_gem_get_pages() has no filp.
 */
static int xen_panthor_export_bo(struct xen_panthor_device *xpdev,
				 struct xen_panthor_file *xpf,
				 struct xen_panthor_bo *bo, u32 avm_handle,
				 u32 flags, u32 exclusive_vm_id)
{
	struct drm_gem_shmem_object *shmem = &bo->shmem;
	struct panthorif_bo_create req;
	xen_pfn_t *gfns;
	size_t nr_pages, i;
	bool pinned = false;
	int ret;

	if (bo->exported)
		return 0;
	if (!shmem->base.size ||
	    shmem->base.size > (size_t)PANTHORIF_MAX_BO_PAGES << PAGE_SHIFT)
		return -EINVAL;

	if (drm_gem_is_imported(&shmem->base)) {
		struct dma_buf_attachment *attach = shmem->base.import_attach;
		struct sg_table *sgt = shmem->sgt;

		if (!attach || !attach->dmabuf)
			return -EINVAL;
		if (!sgt) {
			sgt = dma_buf_map_attachment_unlocked(attach,
							      DMA_BIDIRECTIONAL);
			if (IS_ERR(sgt))
				return PTR_ERR(sgt);
			shmem->sgt = sgt;
		}
		ret = xen_panthor_sgt_to_gfns(sgt, &gfns, &nr_pages);
		if (ret)
			return ret;
	} else if (xpdev->vram_size) {
		/*
		 * Carveout path: backend ignores guest GFNs. Do not pin
		 * balloon pages — mmap is remap_pfn_range of the IPA, and
		 * shmem vm_ops.close would put_pages a zero use_count.
		 */
		nr_pages = shmem->base.size >> PAGE_SHIFT;
		gfns = NULL;
	} else {
		ret = drm_gem_shmem_pin(shmem);
		if (ret)
			return ret;
		pinned = true;
		nr_pages = shmem->base.size >> PAGE_SHIFT;
		gfns = kvmalloc_array(nr_pages, sizeof(*gfns), GFP_KERNEL);
		if (!gfns) {
			drm_gem_shmem_unpin(shmem);
			return -ENOMEM;
		}
		for (i = 0; i < nr_pages; i++)
			gfns[i] = xen_page_to_gfn(shmem->pages[i]);
	}

	/* Backend requires size == nr_pages * PAGE_SIZE. Prefer the sgt span. */
	req.size = (u64)nr_pages << PAGE_SHIFT;
	if (req.size < shmem->base.size)
		req.size = ALIGN(shmem->base.size, PAGE_SIZE);
	req.flags = flags;
	req.exclusive_vm_id = exclusive_vm_id;
	req.avm_handle = avm_handle;
	req.nr_pages = nr_pages;
	req.carveout_offset = 0;
	if (drm_gem_is_imported(&shmem->base) &&
	    shmem->base.import_attach && shmem->base.import_attach->dmabuf) {
		u64 exist = 0;
		u32 exist_pages = 0;

		req.flags |= PANTHORIF_BO_F_KEEP_CARVEOUT;
		if (xen_panthor_dmabuf_carveout(shmem->base.import_attach->dmabuf,
						&exist, &exist_pages) &&
		    exist && exist_pages == (u32)nr_pages) {
			req.flags |= PANTHORIF_BO_F_REUSE_CARVEOUT;
			req.carveout_offset = exist;
		}
	}
	{
		struct panthorif_bo_create_rsp crsp = { 0 };
		u32 out_len = sizeof(crsp);

		ret = xen_panthor_call(xpdev, PANTHORIF_OP_BO_CREATE, xpf->client_id,
				       &req, sizeof(req), gfns,
				       gfns ? nr_pages * sizeof(*gfns) : 0,
				       &crsp, &out_len);
		kvfree(gfns);
		if (ret) {
			if (pinned)
				drm_gem_shmem_unpin(shmem);
			dev_err_ratelimited(&xpdev->xbdev->dev,
					    "BO_CREATE export handle=%u pages=%zu ret=%d imported=%d\n",
					    avm_handle, nr_pages, ret,
					    drm_gem_is_imported(&shmem->base));
			return ret;
		}
		if (out_len >= sizeof(crsp) &&
		    (crsp.flags & PANTHORIF_BO_F_CARVEOUT)) {
			u32 cpages = shmem->base.size >> PAGE_SHIFT;

			bo->use_carveout = true;
			bo->carveout_offset = crsp.carveout_offset;
			bo->carveout_ipa = crsp.carveout_ipa;
			if (drm_gem_is_imported(&shmem->base) &&
			    shmem->base.import_attach)
				xen_panthor_carveout_link_add(
					shmem->base.import_attach->dmabuf,
					bo->carveout_offset, cpages,
					&shmem->base);
			if (shmem->base.dma_buf)
				xen_panthor_carveout_link_add(shmem->base.dma_buf,
							      bo->carveout_offset,
							      cpages, &shmem->base);
			if (pinned) {
				drm_gem_shmem_unpin(shmem);
				pinned = false;
			}
		}
	}
	if (nr_pages >= 256 || nr_pages <= 16)
		dev_info(&xpdev->xbdev->dev,
			 "BO_CREATE export handle=%u pages=%zu imported=%d carveout=%d reuse=%d off=0x%llx\n",
			 avm_handle, nr_pages,
			 drm_gem_is_imported(&shmem->base),
			 bo->use_carveout,
			 !!(req.flags & PANTHORIF_BO_F_REUSE_CARVEOUT),
			 (unsigned long long)bo->carveout_offset);
	bo->avm_handle = avm_handle;
	bo->client_id = xpf->client_id;
	bo->exported = true;
	return 0;
}

static const struct vm_operations_struct xen_panthor_carveout_vm_ops = {
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};

static int xen_panthor_gem_mmap(struct drm_gem_object *obj,
				struct vm_area_struct *vma)
{
	struct xen_panthor_bo *bo = to_xpbo(obj);
	unsigned long size = vma_pages(vma) << PAGE_SHIFT;

	if (bo->use_carveout && bo->carveout_ipa) {
		if (size > obj->size)
			return -EINVAL;
		/*
		 * Must not keep drm_gem_shmem_vm_ops: those get/put
		 * pages_use_count. This VMA is a PFNMAP of guest IPA,
		 * not shmem pages.
		 */
		vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
		vma->vm_ops = &xen_panthor_carveout_vm_ops;
		vma->vm_private_data = obj;
		return remap_pfn_range(vma, vma->vm_start,
				       bo->carveout_ipa >> PAGE_SHIFT,
				       size, vma->vm_page_prot);
	}
	return drm_gem_shmem_object_mmap(obj, vma);
}

bool xen_panthor_obj_carveout(struct drm_gem_object *obj, u64 *offset_out,
			      u32 *nr_pages_out)
{
	struct xen_panthor_bo *bo;

	if (!obj || !obj->dev || !obj->dev->driver ||
	    strcmp(obj->dev->driver->name, DRIVER_NAME))
		return false;
	bo = to_xpbo(obj);
	if (!bo->use_carveout)
		return false;
	if (offset_out)
		*offset_out = bo->carveout_offset;
	if (nr_pages_out)
		*nr_pages_out = obj->size >> PAGE_SHIFT;
	return true;
}
EXPORT_SYMBOL_GPL(xen_panthor_obj_carveout);

static struct dma_buf *xen_panthor_gem_prime_export(struct drm_gem_object *obj,
						    int flags)
{
	struct dma_buf *dma_buf = drm_gem_prime_export(obj, flags);
	struct xen_panthor_bo *bo = to_xpbo(obj);

	if (!IS_ERR_OR_NULL(dma_buf) && bo->use_carveout)
		xen_panthor_carveout_link_add(dma_buf, bo->carveout_offset,
					      obj->size >> PAGE_SHIFT, obj);
	return dma_buf;
}

static struct drm_gem_object *
xen_panthor_gem_prime_import(struct drm_device *dev, struct dma_buf *dma_buf)
{
	struct xen_panthor_carveout_link *l;
	struct drm_gem_object *obj = NULL;

	mutex_lock(&xen_panthor_carveout_lock);
	list_for_each_entry(l, &xen_panthor_carveout_links, list) {
		if (l->dmabuf != dma_buf || !l->obj)
			continue;
		if (kref_get_unless_zero(&l->obj->refcount))
			obj = l->obj;
		break;
	}
	mutex_unlock(&xen_panthor_carveout_lock);
	if (obj)
		return obj;
	return drm_gem_prime_import(dev, dma_buf);
}

bool xen_panthor_dmabuf_carveout(struct dma_buf *dmabuf, u64 *offset_out,
				 u32 *nr_pages_out)
{
	struct xen_panthor_carveout_link *l;
	bool hit = false;

	if (!dmabuf)
		return false;
	mutex_lock(&xen_panthor_carveout_lock);
	list_for_each_entry(l, &xen_panthor_carveout_links, list) {
		if (l->dmabuf != dmabuf)
			continue;
		if (offset_out)
			*offset_out = l->offset;
		if (nr_pages_out)
			*nr_pages_out = l->nr_pages;
		hit = true;
		break;
	}
	mutex_unlock(&xen_panthor_carveout_lock);
	return hit;
}
EXPORT_SYMBOL_GPL(xen_panthor_dmabuf_carveout);

static const struct drm_gem_object_funcs xen_panthor_gem_funcs = {
	.free = xen_panthor_gem_free,
	.print_info = drm_gem_shmem_object_print_info,
	.pin = drm_gem_shmem_object_pin,
	.unpin = drm_gem_shmem_object_unpin,
	.get_sg_table = drm_gem_shmem_object_get_sg_table,
	.vmap = drm_gem_shmem_object_vmap,
	.vunmap = drm_gem_shmem_object_vunmap,
	.mmap = xen_panthor_gem_mmap,
	.export = xen_panthor_gem_prime_export,
	.vm_ops = &drm_gem_shmem_vm_ops,
};

static struct drm_gem_object *xen_panthor_gem_create_object(struct drm_device *dev,
							    size_t size)
{
	struct xen_panthor_bo *bo;

	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (!bo)
		return ERR_PTR(-ENOMEM);
	bo->shmem.base.funcs = &xen_panthor_gem_funcs;
	bo->shmem.map_wc = true;
	return &bo->shmem.base;
}

static int xen_panthor_ioctl_bo_create(struct drm_device *dev, void *data,
				       struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;
	struct drm_panthor_bo_create *args = data;
	struct drm_gem_shmem_object *shmem;
	struct xen_panthor_bo *bo;
	int ret;

	if (!args->size || args->size > (size_t)PANTHORIF_MAX_BO_PAGES << PAGE_SHIFT)
		return -EINVAL;

	shmem = drm_gem_shmem_create(dev, args->size);
	if (IS_ERR(shmem))
		return PTR_ERR(shmem);

	ret = drm_gem_handle_create(file, &shmem->base, &args->handle);
	if (ret)
		goto out_put;

	args->size = shmem->base.size;
	bo = to_xpbo(&shmem->base);
	ret = xen_panthor_export_bo(xpdev, xpf, bo, args->handle, args->flags,
				    args->exclusive_vm_id);
	if (ret)
		goto out_handle;

	drm_gem_object_put(&shmem->base);
	return 0;

out_handle:
	drm_gem_handle_delete(file, args->handle);
	args->handle = 0;
out_put:
	drm_gem_object_put(&shmem->base);
	return ret;
}

static int xen_panthor_ioctl_bo_mmap_offset(struct drm_device *dev, void *data,
					    struct drm_file *file)
{
	struct xen_panthor_device *xpdev =
		container_of(dev, struct xen_panthor_device, drm);
	struct drm_panthor_bo_mmap_offset *args = data;
	struct drm_gem_object *obj;
	int ret;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;
	ret = drm_gem_create_mmap_offset(obj);
	if (!ret)
		args->offset = drm_vma_node_offset_addr(&obj->vma_node);
	if (ret || obj->size <= (16 << PAGE_SHIFT))
		dev_info_ratelimited(&xpdev->xbdev->dev,
				     "BO_MMAP_OFFSET handle=%u size=%zu ret=%d\n",
				     args->handle, obj->size, ret);
	drm_gem_object_put(obj);
	return ret;
}

static int xen_panthor_ioctl_group_create(struct drm_device *dev, void *data,
					  struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;
	struct drm_panthor_group_create *gc = data;
	struct panthorif_group_create req;
	struct panthorif_group_create_rsp rsp;
	void *queues;
	u32 qbytes, out_len = sizeof(rsp);
	int ret;

	if (!gc->queues.count || gc->queues.count > PANTHORIF_MAX_QUEUES ||
	    gc->queues.stride < sizeof(struct drm_panthor_queue_create) ||
	    gc->queues.stride > 256)
		return -EINVAL;

	qbytes = gc->queues.count * gc->queues.stride;
	queues = kvzalloc(qbytes, GFP_KERNEL);
	if (!queues)
		return -ENOMEM;
	if (copy_from_user(queues, u64_to_user_ptr(gc->queues.array), qbytes)) {
		kvfree(queues);
		return -EFAULT;
	}

	req.max_compute_cores = gc->max_compute_cores;
	req.max_fragment_cores = gc->max_fragment_cores;
	req.max_tiler_cores = gc->max_tiler_cores;
	req.priority = gc->priority;
	req.vm_id = gc->vm_id;
	req.compute_core_mask = gc->compute_core_mask;
	req.fragment_core_mask = gc->fragment_core_mask;
	req.tiler_core_mask = gc->tiler_core_mask;
	req.queue_count = gc->queues.count;
	req.queue_stride = gc->queues.stride;
	ret = xen_panthor_call(xpdev, PANTHORIF_OP_GROUP_CREATE, xpf->client_id,
			       &req, sizeof(req), queues, qbytes, &rsp, &out_len);
	kvfree(queues);
	if (!ret)
		gc->group_handle = rsp.group_handle;
	return ret;
}

static int xen_panthor_ioctl_group_destroy(struct drm_device *dev, void *data,
					   struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;

	return xen_panthor_call(xpdev, PANTHORIF_OP_GROUP_DESTROY, xpf->client_id,
				data, sizeof(struct drm_panthor_group_destroy),
				NULL, 0, NULL, NULL);
}

static int xen_panthor_ioctl_group_submit(struct drm_device *dev, void *data,
					  struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;
	struct drm_panthor_group_submit *gs = data;
	struct drm_panthor_queue_submit *subs;
	struct panthorif_group_submit req;
	struct xen_panthor_job *job;
	u32 i, nbytes, nsig = 0;
	int ret;

	if (!gs->queue_submits.count ||
	    gs->queue_submits.count > PANTHORIF_MAX_SUBMITS ||
	    gs->queue_submits.stride < sizeof(*subs) ||
	    gs->queue_submits.stride > 256)
		return -EINVAL;

	nbytes = gs->queue_submits.count * gs->queue_submits.stride;
	subs = kvzalloc(nbytes, GFP_KERNEL);
	if (!subs)
		return -ENOMEM;
	if (copy_from_user(subs, u64_to_user_ptr(gs->queue_submits.array), nbytes)) {
		kvfree(subs);
		return -EFAULT;
	}

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job) {
		kvfree(subs);
		return -ENOMEM;
	}
	INIT_WORK(&job->work, xen_panthor_job_work);
	job->file = file;

	for (i = 0; i < gs->queue_submits.count; i++) {
		struct drm_panthor_queue_submit *s = (void *)subs + i * gs->queue_submits.stride;

		ret = xen_panthor_collect_signals(file, &s->syncs, job->signals, &nsig, 32);
		if (ret)
			goto err;
	}
	for (i = 0; i < gs->queue_submits.count; i++) {
		struct drm_panthor_queue_submit *s = (void *)subs + i * gs->queue_submits.stride;

		ret = xen_panthor_wait_syncs(file, &s->syncs, job->signals, nsig);
		if (ret)
			goto err;
		memset(&s->syncs, 0, sizeof(s->syncs));
	}

	job->n_signal = nsig;
	job->job_id = atomic_inc_return(&xpdev->next_job_id);
	if (nsig) {
		job->done_fence = xen_panthor_fence_alloc(xpdev);
		if (!job->done_fence) {
			ret = -ENOMEM;
			goto err;
		}
		/* Attach now so a following VM_BIND wait finds a fence. */
		xen_panthor_signal_local(file, job->signals, nsig, job->done_fence);
	}
	req.group_handle = gs->group_handle;
	req.job_id = job->job_id;
	req.submit_count = gs->queue_submits.count;
	req.submit_stride = gs->queue_submits.stride;

	spin_lock(&xpf->job_lock);
	list_add_tail(&job->list, &xpf->pending_jobs);
	spin_unlock(&xpf->job_lock);

	/* TEMP DEBUG: what AVM asked the GPU. Remove after SCANOUT pixels work. */
	{
		static unsigned sub_logs;
		struct drm_panthor_queue_submit *s0 = subs;

		if (sub_logs < 16) {
			dev_info(&xpdev->xbdev->dev,
				 "SUBMIT job=%u n=%u cs_va=0x%llx cs_sz=%u flush=0x%x\n",
				 job->job_id, gs->queue_submits.count,
				 (unsigned long long)s0->stream_addr,
				 s0->stream_size, s0->latest_flush);
			sub_logs++;
		}
	}

	xen_panthor_flush_client_bos(file);
	ret = xen_panthor_call(xpdev, PANTHORIF_OP_GROUP_SUBMIT, xpf->client_id,
			       &req, sizeof(req), subs, nbytes, NULL, NULL);
	kvfree(subs);
	if (ret) {
		spin_lock(&xpf->job_lock);
		list_del(&job->list);
		spin_unlock(&xpf->job_lock);
		if (job->done_fence) {
			dma_fence_signal(job->done_fence);
			dma_fence_put(job->done_fence);
		}
		kfree(job);
	}
	return ret;
err:
	kvfree(subs);
	if (job->done_fence)
		dma_fence_put(job->done_fence);
	kfree(job);
	return ret;
}

static int xen_panthor_ioctl_group_get_state(struct drm_device *dev, void *data,
					     struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;
	u32 out_len = sizeof(struct drm_panthor_group_get_state);

	return xen_panthor_call(xpdev, PANTHORIF_OP_GROUP_GET_STATE, xpf->client_id,
				data, sizeof(struct drm_panthor_group_get_state),
				NULL, 0, data, &out_len);
}

static int xen_panthor_ioctl_tiler_heap_create(struct drm_device *dev, void *data,
					       struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;
	struct drm_panthor_tiler_heap_create *args = data;
	struct panthorif_tiler_heap_create_rsp rsp;
	u32 out_len = sizeof(rsp);
	int ret;

	ret = xen_panthor_call(xpdev, PANTHORIF_OP_TILER_HEAP_CREATE, xpf->client_id,
			       args, sizeof(*args), NULL, 0, &rsp, &out_len);
	if (ret)
		return ret;
	args->handle = rsp.handle;
	args->tiler_heap_ctx_gpu_va = rsp.tiler_heap_ctx_gpu_va;
	args->first_heap_chunk_gpu_va = rsp.first_heap_chunk_gpu_va;
	return 0;
}

static int xen_panthor_ioctl_tiler_heap_destroy(struct drm_device *dev, void *data,
						struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;

	return xen_panthor_call(xpdev, PANTHORIF_OP_TILER_HEAP_DESTROY, xpf->client_id,
				data, sizeof(struct drm_panthor_tiler_heap_destroy),
				NULL, 0, NULL, NULL);
}

static int xen_panthor_ioctl_bo_set_label(struct drm_device *dev, void *data,
					  struct drm_file *file)
{
	return 0;
}

static int xen_panthor_ioctl_set_user_mmio_offset(struct drm_device *dev, void *data,
						  struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct drm_panthor_set_user_mmio_offset *args = data;

	xpdev->user_mmio_offset = args->offset;
	return 0;
}

static const struct drm_ioctl_desc xen_panthor_ioctls[] = {
	DRM_IOCTL_DEF_DRV(PANTHOR_DEV_QUERY, xen_panthor_ioctl_dev_query, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_VM_CREATE, xen_panthor_ioctl_vm_create, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_VM_DESTROY, xen_panthor_ioctl_vm_destroy, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_VM_BIND, xen_panthor_ioctl_vm_bind, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_VM_GET_STATE, xen_panthor_ioctl_vm_get_state, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_BO_CREATE, xen_panthor_ioctl_bo_create, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_BO_MMAP_OFFSET, xen_panthor_ioctl_bo_mmap_offset, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_GROUP_CREATE, xen_panthor_ioctl_group_create, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_GROUP_DESTROY, xen_panthor_ioctl_group_destroy, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_GROUP_SUBMIT, xen_panthor_ioctl_group_submit, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_GROUP_GET_STATE, xen_panthor_ioctl_group_get_state, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_TILER_HEAP_CREATE, xen_panthor_ioctl_tiler_heap_create, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_TILER_HEAP_DESTROY, xen_panthor_ioctl_tiler_heap_destroy, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_BO_SET_LABEL, xen_panthor_ioctl_bo_set_label, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(PANTHOR_SET_USER_MMIO_OFFSET, xen_panthor_ioctl_set_user_mmio_offset, DRM_RENDER_ALLOW),
};

static int xen_panthor_open(struct drm_device *dev, struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf;
	struct panthorif_open_rsp rsp;
	u32 out_len = sizeof(rsp);
	unsigned long flags;
	int ret;

	xpf = kzalloc(sizeof(*xpf), GFP_KERNEL);
	if (!xpf)
		return -ENOMEM;
	xpf->file = file;
	spin_lock_init(&xpf->job_lock);
	INIT_LIST_HEAD(&xpf->pending_jobs);

	ret = xen_panthor_call(xpdev, PANTHORIF_OP_OPEN, 0, NULL, 0, NULL, 0,
			       &rsp, &out_len);
	if (ret || !rsp.client_id || rsp.client_id > PANTHORIF_MAX_CLIENTS) {
		kfree(xpf);
		return ret ? ret : -EINVAL;
	}
	xpf->client_id = rsp.client_id;
	file->driver_priv = xpf;

	spin_lock_irqsave(&xpdev->client_lock, flags);
	xpdev->clients[xpf->client_id] = xpf;
	spin_unlock_irqrestore(&xpdev->client_lock, flags);
	return 0;
}

static void xen_panthor_postclose(struct drm_device *dev, struct drm_file *file)
{
	struct xen_panthor_device *xpdev = container_of(dev, struct xen_panthor_device, drm);
	struct xen_panthor_file *xpf = file->driver_priv;
	struct xen_panthor_job *job, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&xpdev->client_lock, flags);
	if (xpf->client_id <= PANTHORIF_MAX_CLIENTS)
		xpdev->clients[xpf->client_id] = NULL;
	spin_unlock_irqrestore(&xpdev->client_lock, flags);

	flush_workqueue(xpdev->job_wq);

	xen_panthor_call(xpdev, PANTHORIF_OP_CLOSE, xpf->client_id,
			 NULL, 0, NULL, 0, NULL, NULL);

	spin_lock(&xpf->job_lock);
	list_for_each_entry_safe(job, tmp, &xpf->pending_jobs, list) {
		list_del(&job->list);
		kfree(job);
	}
	spin_unlock(&xpf->job_lock);
	kfree(xpf);
}

static int xen_panthor_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct drm_file *priv = filp->private_data;
	struct xen_panthor_device *xpdev =
		container_of(priv->minor->dev, struct xen_panthor_device, drm);
	unsigned long flush_pgoff = DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET >> PAGE_SHIFT;
	int ret;

	if (xpdev->user_mmio_offset)
		flush_pgoff = (xpdev->user_mmio_offset | 0) >> PAGE_SHIFT;

	if (vma->vm_pgoff == flush_pgoff ||
	    vma->vm_pgoff == (DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET >> PAGE_SHIFT)) {
		if (vma_pages(vma) != 1)
			return -EINVAL;
		return remap_pfn_range(vma, vma->vm_start,
				       page_to_pfn(xpdev->flush_page),
				       PAGE_SIZE, vma->vm_page_prot);
	}
	ret = drm_gem_mmap(filp, vma);
	if (ret)
		dev_err_ratelimited(&xpdev->xbdev->dev,
				    "gem mmap pgoff=0x%lx pages=%lu ret=%d\n",
				    vma->vm_pgoff, vma_pages(vma), ret);
	return ret;
}

static const struct file_operations xen_panthor_fops = {
	.owner = THIS_MODULE,
	.open = drm_open,
	.release = drm_release,
	.unlocked_ioctl = drm_ioctl,
	.compat_ioctl = drm_compat_ioctl,
	.poll = drm_poll,
	.read = drm_read,
	.llseek = noop_llseek,
	.mmap = xen_panthor_mmap,
	.fop_flags = FOP_UNSIGNED_OFFSET,
};

static const struct drm_driver xen_panthor_driver = {
	.driver_features = DRIVER_GEM | DRIVER_RENDER |
			   DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
	.open = xen_panthor_open,
	.postclose = xen_panthor_postclose,
	.ioctls = xen_panthor_ioctls,
	.num_ioctls = ARRAY_SIZE(xen_panthor_ioctls),
	.fops = &xen_panthor_fops,
	DRM_GEM_SHMEM_DRIVER_OPS,
	//.gem_prime_import = xen_panthor_gem_prime_import,
	.gem_create_object = xen_panthor_gem_create_object,
	.name = DRIVER_NAME,
	.desc = DRIVER_DESC,
	.major = DRIVER_MAJOR,
	.minor = DRIVER_MINOR,
};

static int xen_panthor_connect(struct xenbus_device *dev,
			       struct xen_panthor_device *xpdev)
{
	int ret, evtchn;
	struct xenbus_transaction xbt;

	ret = gnttab_grant_foreign_access(dev->otherend_id,
					  virt_to_gfn(xpdev->ring), 0);
	if (ret < 0)
		return ret;
	xpdev->gref = ret;

	ret = xenbus_alloc_evtchn(dev, &evtchn);
	if (ret)
		goto err_grant;

	ret = bind_evtchn_to_irqhandler(evtchn, xen_panthor_interrupt, 0,
					"vgpu", xpdev);
	if (ret < 0)
		goto err_evtchn;
	xpdev->irq = ret;
	xpdev->evtchn = evtchn;

again:
	ret = xenbus_transaction_start(&xbt);
	if (ret)
		goto err_irq;
	ret = xenbus_printf(xbt, dev->nodename, "page-gref", "%u", xpdev->gref);
	if (ret)
		goto err_xbt;
	ret = xenbus_printf(xbt, dev->nodename, "event-channel", "%u", evtchn);
	if (ret)
		goto err_xbt;
	ret = xenbus_transaction_end(xbt, 0);
	if (ret) {
		if (ret == -EAGAIN)
			goto again;
		goto err_irq;
	}
	xenbus_switch_state(dev, XenbusStateInitialised);
	return 0;

err_xbt:
	xenbus_transaction_end(xbt, 1);
err_irq:
	unbind_from_irqhandler(xpdev->irq, xpdev);
	xpdev->irq = -1;
err_evtchn:
	xenbus_free_evtchn(dev, evtchn);
err_grant:
	gnttab_end_foreign_access(xpdev->gref, NULL);
	xpdev->gref = -1;
	return ret;
}

static void xen_panthor_selftest(struct xen_panthor_device *xpdev)
{
	struct panthorif_dev_query_req req = {
		.type = DRM_PANTHOR_DEV_QUERY_GPU_INFO,
		.out_size = sizeof(struct drm_panthor_gpu_info),
	};
	struct panthorif_dev_query_rsp rsp;
	struct drm_panthor_gpu_info *gpu;
	u32 out_len = sizeof(rsp);
	int ret;

	ret = xen_panthor_call(xpdev, PANTHORIF_OP_DEV_QUERY, 0,
			       &req, sizeof(req), NULL, 0, &rsp, &out_len);
	if (ret) {
		dev_warn(&xpdev->xbdev->dev, "self-test DEV_QUERY failed (%d)\n", ret);
		return;
	}
	gpu = (struct drm_panthor_gpu_info *)rsp.data;
	dev_info(&xpdev->xbdev->dev,
		 "self-test OK: render node up, gpu_id=0x%08x\n", gpu->gpu_id);
}

static void xen_panthor_vram_init(struct xen_panthor_device *xpdev)
{
	struct device_node *np;
	struct resource res;
	int ret = -ENOENT;

	np = of_find_node_by_path("/reserved-memory/avm-vram@380000000");
	if (!np)
		np = of_find_node_by_path("/passthrough/reserved-memory/avm-vram@380000000");
	if (np) {
		ret = of_address_to_resource(np, 0, &res);
		of_node_put(np);
	}
	if (ret) {
		res.start = 0x380000000ULL;
		res.end = res.start + 0x40000000ULL - 1;
	}
	xpdev->vram_ipa = res.start;
	xpdev->vram_size = resource_size(&res);
	xpdev->vram_kva = memremap(xpdev->vram_ipa, xpdev->vram_size, MEMREMAP_WT);
	dev_info(&xpdev->xbdev->dev,
		 "avm-vram ipa=0x%llx size=0x%llx kva=%s\n",
		 (unsigned long long)xpdev->vram_ipa,
		 (unsigned long long)xpdev->vram_size,
		 xpdev->vram_kva ? "ok" : "none");
}

static int xen_panthor_probe(struct xenbus_device *dev,
			     const struct xenbus_device_id *id)
{
	struct platform_device *pdev;
	struct xen_panthor_device *xpdev;
	int ret;

	/* Mesa/libdrm drmGetDevices2 skips xenbus; platform is a known bus. */
	pdev = platform_device_register_data(&dev->dev, "panthor",
					     PLATFORM_DEVID_AUTO, NULL, 0);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	/* dma_heap map_attachment needs a DMA-capable attach device. */
	ret = dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret) {
		platform_device_unregister(pdev);
		return ret;
	}

	xpdev = devm_drm_dev_alloc(&pdev->dev, &xen_panthor_driver,
				   struct xen_panthor_device, drm);
	if (IS_ERR(xpdev)) {
		platform_device_unregister(pdev);
		return PTR_ERR(xpdev);
	}

	BUILD_BUG_ON(sizeof(struct panthorif_sring) > PAGE_SIZE);

	xpdev->xbdev = dev;
	xpdev->pdev = pdev;
	xpdev->irq = -1;
	xpdev->gref = -1;
	xpdev->evtchn = 0;
	xpdev->user_mmio_offset = DRM_PANTHOR_USER_MMIO_OFFSET;
	mutex_init(&xpdev->req_lock);
	spin_lock_init(&xpdev->client_lock);
	init_waitqueue_head(&xpdev->wq);
	atomic_set(&xpdev->next_job_id, 0);
	xpdev->fence_ctx = dma_fence_context_alloc(1);
	atomic64_set(&xpdev->fence_seq, 0);

	xpdev->job_wq = alloc_workqueue("xen-panthor", WQ_UNBOUND, 0);
	if (!xpdev->job_wq) {
		platform_device_unregister(pdev);
		return -ENOMEM;
	}

	xpdev->flush_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!xpdev->flush_page) {
		ret = -ENOMEM;
		goto err_wq;
	}

	xpdev->ring = (void *)__get_free_page(GFP_KERNEL | __GFP_ZERO);
	if (!xpdev->ring) {
		__free_page(xpdev->flush_page);
		ret = -ENOMEM;
		goto err_wq;
	}

	dev_set_drvdata(&dev->dev, xpdev);

	ret = xen_panthor_connect(dev, xpdev);
	if (ret)
		goto err_ring;

	xen_panthor_vram_init(xpdev);

	ret = drm_dev_register(&xpdev->drm, 0);
	if (ret)
		goto err_connect;
	xpdev->drm_registered = true;

	xen_panthor_selftest(xpdev);
	return 0;

err_connect:
	if (xpdev->irq >= 0)
		unbind_from_irqhandler(xpdev->irq, xpdev);
	if (xpdev->evtchn)
		xenbus_free_evtchn(dev, xpdev->evtchn);
	if (xpdev->gref >= 0)
		gnttab_end_foreign_access(xpdev->gref, NULL);
	xpdev->irq = -1;
	xpdev->gref = -1;
err_ring:
	free_page((unsigned long)xpdev->ring);
	__free_page(xpdev->flush_page);
err_wq:
	destroy_workqueue(xpdev->job_wq);
	platform_device_unregister(pdev);
	return ret;
}

static void xen_panthor_remove(struct xenbus_device *dev)
{
	struct xen_panthor_device *xpdev = dev_get_drvdata(&dev->dev);
	struct platform_device *pdev = xpdev->pdev;

	if (xpdev->drm_registered)
		drm_dev_unplug(&xpdev->drm);
	if (xpdev->job_wq) {
		flush_workqueue(xpdev->job_wq);
		destroy_workqueue(xpdev->job_wq);
	}
	if (xpdev->irq >= 0)
		unbind_from_irqhandler(xpdev->irq, xpdev);
	if (xpdev->gref >= 0)
		gnttab_end_foreign_access(xpdev->gref, NULL);
	if (xpdev->ring)
		free_page((unsigned long)xpdev->ring);
	if (xpdev->flush_page)
		__free_page(xpdev->flush_page);
	if (xpdev->vram_kva)
		memunmap(xpdev->vram_kva);
	if (pdev)
		platform_device_unregister(pdev);
}

static void xen_panthor_backend_changed(struct xenbus_device *dev,
					enum xenbus_state backend_state)
{
	switch (backend_state) {
	case XenbusStateInitWait:
		xenbus_switch_state(dev, XenbusStateConnected);
		break;
	case XenbusStateConnected:
		if (dev->state != XenbusStateConnected)
			xenbus_switch_state(dev, XenbusStateConnected);
		break;
	case XenbusStateClosing:
		xenbus_frontend_closed(dev);
		break;
	default:
		break;
	}
}

static const struct xenbus_device_id xen_panthor_ids[] = {
	{ "vgpu" },
	{ "" }
};

static struct xenbus_driver xen_panthor_xenbus = {
	.ids = xen_panthor_ids,
	.probe = xen_panthor_probe,
	.remove = xen_panthor_remove,
	.otherend_changed = xen_panthor_backend_changed,
};

static int __init xen_panthor_init(void)
{
	if (!xen_domain())
		return -ENODEV;
	return xenbus_register_frontend(&xen_panthor_xenbus);
}

static void __exit xen_panthor_cleanup(void)
{
	xenbus_unregister_driver(&xen_panthor_xenbus);
}

module_init(xen_panthor_init);
module_exit(xen_panthor_cleanup);

MODULE_DESCRIPTION("Xen Panthor DRM frontend");
MODULE_AUTHOR("Venkata Atchuta Bheemeswara Sarma Darbha");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
