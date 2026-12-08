// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2026 Venkata Atchuta Bheemeswara Sarma Darbha */
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/errno.h>
#include <linux/highmem.h>
#include <linux/interrupt.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/platform_device.h>
#include <asm/cacheflush.h>

#include <xen/xen.h>
#include <xen/xenbus.h>
#include <xen/events.h>
#include <xen/grant_table.h>
#include <xen/page.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_print.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_modes.h>
#include <drm/drm_prime.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>
#include <linux/dma-buf.h>
#include "../xen-panthor-front/xen_panthor_front.h"
#include <linux/scatterlist.h>

#include "vdrmif.h"

#define DRIVER_NAME "xen-vdrm"
#define DRIVER_DESC "Xen virtual DRM/KMS frontend"
#define DRIVER_MAJOR 1
#define DRIVER_MINOR 0

struct xen_vdrm_device {
	struct drm_device drm;
	struct xenbus_device *xbdev;
	struct platform_device *dma_pdev;
	struct vdrmif_sring *ring;
	grant_ref_t gref;
	int evtchn;
	int irq;
	struct mutex req_lock;
	wait_queue_head_t wq;
	u32 next_id;
	struct drm_gem_object *pinned;
	bool drm_registered;
	unsigned int conn_type;
	unsigned int width;
	unsigned int height;
	unsigned int refresh;
	bool connected;
	struct drm_connector connector;
	struct drm_simple_display_pipe pipe;
	struct delayed_work selftest_work;
	struct delayed_work vblank_work;
	unsigned long last_vblank_jiffies;
	unsigned long vblank_period;
	bool vblank_on;
	u32 vblank_logs;
	u32 scanout_logs;
	u32 scanout_fail_logs;
	bool userspace_scanout;
};

static struct xen_vdrm_device *to_vdrm(struct drm_device *dev)
{
	return container_of(dev, struct xen_vdrm_device, drm);
}

static const uint32_t xen_vdrm_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_ABGR8888,
};

struct xen_vdrm_oob {
	struct page **pages;
	grant_ref_t *refs;
	u32 n_pages;
};

static bool xen_vdrm_rsp_ready(struct vdrmif_sring *ring, u32 id,
			       struct vdrmif_rsp *out)
{
	u32 cons;

	for (cons = ring->rsp_cons; cons != ring->rsp_prod; cons++) {
		struct vdrmif_rsp *rsp = &ring->rsps[cons % VDRMIF_RING_DEPTH];

		if (rsp->id == id) {
			*out = *rsp;
			ring->rsp_cons = cons + 1;
			return true;
		}
	}
	return false;
}

static void xen_vdrm_oob_free(struct xen_vdrm_oob *oob)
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

static struct xen_vdrm_oob *xen_vdrm_grant_buf(domid_t domid, const void *buf,
					       u32 len, grant_ref_t *grefs,
					       u32 *nr_grefs, u32 *flags)
{
	u32 nbytes = ALIGN(len, PAGE_SIZE);
	u32 npages = nbytes >> PAGE_SHIFT;
	u32 i, nr_indirect, idx;
	struct xen_vdrm_oob *oob;

	if (!len)
		return NULL;
	if (npages > VDRMIF_MAX_OOB_PAGES)
		return ERR_PTR(-E2BIG);

	oob = kzalloc(sizeof(*oob), GFP_KERNEL);
	if (!oob)
		return ERR_PTR(-ENOMEM);
	oob->n_pages = npages + VDRMIF_OOB_DIRECT;
	oob->pages = kvcalloc(oob->n_pages, sizeof(*oob->pages), GFP_KERNEL);
	oob->refs = kvcalloc(oob->n_pages, sizeof(*oob->refs), GFP_KERNEL);
	if (!oob->pages || !oob->refs) {
		xen_vdrm_oob_free(oob);
		return ERR_PTR(-ENOMEM);
	}
	for (i = 0; i < oob->n_pages; i++)
		oob->refs[i] = INVALID_GRANT_REF;

	for (i = 0; i < npages; i++) {
		oob->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!oob->pages[i]) {
			xen_vdrm_oob_free(oob);
			return ERR_PTR(-ENOMEM);
		}
		if (i * PAGE_SIZE < len)
			memcpy(page_address(oob->pages[i]), buf + i * PAGE_SIZE,
			       min_t(u32, PAGE_SIZE, len - i * PAGE_SIZE));
		oob->refs[i] = gnttab_grant_foreign_access(domid,
							   xen_page_to_gfn(oob->pages[i]), 0);
		if ((int)oob->refs[i] < 0) {
			xen_vdrm_oob_free(oob);
			return ERR_PTR(-ENOMEM);
		}
	}

	if (npages <= VDRMIF_OOB_DIRECT) {
		memcpy(grefs, oob->refs, npages * sizeof(*grefs));
		*nr_grefs = npages;
		oob->n_pages = npages;
		return oob;
	}

	*flags |= VDRMIF_REQ_OOB_INDIRECT;
	nr_indirect = DIV_ROUND_UP(npages, PAGE_SIZE / sizeof(u32));
	if (nr_indirect > VDRMIF_OOB_DIRECT) {
		xen_vdrm_oob_free(oob);
		return ERR_PTR(-E2BIG);
	}

	idx = 0;
	for (i = 0; i < nr_indirect; i++) {
		u32 chunk = min_t(u32, PAGE_SIZE / sizeof(u32), npages - idx);

		oob->pages[npages + i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!oob->pages[npages + i]) {
			xen_vdrm_oob_free(oob);
			return ERR_PTR(-ENOMEM);
		}
		memcpy(page_address(oob->pages[npages + i]), &oob->refs[idx],
		       chunk * sizeof(u32));
		oob->refs[npages + i] = gnttab_grant_foreign_access(domid,
				xen_page_to_gfn(oob->pages[npages + i]), 0);
		if ((int)oob->refs[npages + i] < 0) {
			xen_vdrm_oob_free(oob);
			return ERR_PTR(-ENOMEM);
		}
		grefs[i] = oob->refs[npages + i];
		idx += chunk;
	}
	*nr_grefs = npages;
	oob->n_pages = npages + nr_indirect;
	return oob;
}

static int xen_vdrm_call(struct xen_vdrm_device *vdrm, u32 op,
			 const void *in, u32 in_len, const void *oob, u32 oob_len)
{
	struct vdrmif_req *req;
	struct vdrmif_rsp rsp;
	grant_ref_t dummy[VDRMIF_OOB_DIRECT] = {};
	struct xen_vdrm_oob *oob_grant = NULL;
	u32 id, flags = 0, nr_grefs = 0;
	int ret;

	if (in_len > VDRMIF_INLINE)
		return -E2BIG;

	mutex_lock(&vdrm->req_lock);

	if (vdrm->ring->req_prod - vdrm->ring->req_cons >= VDRMIF_RING_DEPTH) {
		mutex_unlock(&vdrm->req_lock);
		return -EBUSY;
	}

	if (oob_len) {
		oob_grant = xen_vdrm_grant_buf(vdrm->xbdev->otherend_id, oob,
					       oob_len, dummy, &nr_grefs, &flags);
		if (IS_ERR(oob_grant)) {
			mutex_unlock(&vdrm->req_lock);
			return PTR_ERR(oob_grant);
		}
	}

	id = vdrm->next_id++;
	req = &vdrm->ring->reqs[vdrm->ring->req_prod % VDRMIF_RING_DEPTH];
	memset(req, 0, sizeof(*req));
	req->id = id;
	req->op = op;
	req->flags = flags;
	req->data_len = in_len;
	req->oob_nr_pages = nr_grefs;
	if (nr_grefs && !(flags & VDRMIF_REQ_OOB_INDIRECT))
		memcpy(req->oob_grefs, dummy, nr_grefs * sizeof(u32));
	else if (flags & VDRMIF_REQ_OOB_INDIRECT)
		memcpy(req->oob_grefs, dummy, sizeof(dummy));
	if (in_len)
		memcpy(req->data, in, in_len);
	wmb();
	vdrm->ring->req_prod++;
	notify_remote_via_irq(vdrm->irq);
	mutex_unlock(&vdrm->req_lock);

	ret = wait_event_interruptible_timeout(vdrm->wq,
					       xen_vdrm_rsp_ready(vdrm->ring, id, &rsp),
					       msecs_to_jiffies(5000));
	xen_vdrm_oob_free(oob_grant);
	if (ret == 0)
		return -ETIMEDOUT;
	if (ret < 0)
		return ret;
	return rsp.ret < 0 ? rsp.ret : 0;
}

static void xen_vdrm_hold_fb(struct xen_vdrm_device *vdrm,
			     struct drm_gem_object *obj, bool imported)
{
	if (vdrm->pinned && vdrm->pinned != obj) {
		if (!drm_gem_is_imported(vdrm->pinned))
			drm_gem_shmem_unpin(to_drm_gem_shmem_obj(vdrm->pinned));
		drm_gem_object_put(vdrm->pinned);
	}
	if (vdrm->pinned != obj)
		drm_gem_object_get(obj);
	vdrm->pinned = obj;
	(void)imported;
}

static int xen_vdrm_scanout_shmem(struct xen_vdrm_device *vdrm,
				  struct drm_gem_shmem_object *shmem,
				  u32 width, u32 height, u32 stride,
				  u32 fourcc, u64 modifier)
{
	struct vdrmif_scanout sc = { 0 };
	xen_pfn_t *gfns;
	u32 i, nr_pages;
	bool already_held;
	int ret;

	if (vdrm->conn_type == DRM_MODE_CONNECTOR_DSI ||
	    vdrm->conn_type == DRM_MODE_CONNECTOR_LVDS)
		return -EOPNOTSUPP;

	/* hold_fb already pinned this FB; pinning again leaks pages_pin_count. */
	already_held = vdrm->pinned == &shmem->base;
	if (!already_held) {
		ret = drm_gem_shmem_pin(shmem);
		if (ret)
			return ret;
	}

	nr_pages = shmem->base.size >> PAGE_SHIFT;
	if (!nr_pages || nr_pages > VDRMIF_MAX_FB_PAGES || !shmem->pages) {
		if (!already_held)
			drm_gem_shmem_unpin(shmem);
		return -EINVAL;
	}

	gfns = kvmalloc_array(nr_pages, sizeof(*gfns), GFP_KERNEL);
	if (!gfns) {
		if (!already_held)
			drm_gem_shmem_unpin(shmem);
		return -ENOMEM;
	}
	for (i = 0; i < nr_pages; i++) {
		gfns[i] = xen_page_to_gfn(shmem->pages[i]);
		/* PVM/GPU DMA sees RAM, not this CPU's dirty D-cache. */
		flush_dcache_page(shmem->pages[i]);
	}

	sc.connector_id = 0;
	sc.width = width;
	sc.height = height;
	sc.stride = stride;
	sc.fourcc = fourcc;
	sc.y0_top = 1;
	sc.nr_pages = nr_pages;
	sc.modifier = modifier;

	ret = xen_vdrm_call(vdrm, VDRMIF_OP_SCANOUT, &sc, sizeof(sc),
			    gfns, nr_pages * sizeof(*gfns));
	kvfree(gfns);
	if (ret) {
		if (!already_held)
			drm_gem_shmem_unpin(shmem);
		return ret;
	}
	xen_vdrm_hold_fb(vdrm, &shmem->base, false);
	return 0;
}

/*
 * drm_gem_prime_export sets obj->dma_buf to this dma_buf. dma_heap
 * priv is a system_heap_buffer — never a GEM. Do not cast it.
 */
static bool xen_vdrm_is_heap_dmabuf(struct dma_buf *dma_buf)
{
	const char *n = dma_buf ? dma_buf->exp_name : NULL;

	if (!n)
		return false;
	return !strcmp(n, "system") || !strcmp(n, "system-uncached") ||
	       !strncmp(n, "cma", 3);
}

static struct drm_gem_object *xen_vdrm_dmabuf_gem(struct dma_buf *dma_buf)
{
	struct drm_gem_object *src;

	if (!dma_buf || !dma_buf->priv || !dma_buf->size)
		return NULL;
	if (xen_vdrm_is_heap_dmabuf(dma_buf))
		return NULL;
	src = dma_buf->priv;
	if (xen_panthor_obj_carveout(src, NULL, NULL))
		return src;
	if (src->dma_buf != dma_buf || !src->dev || !src->funcs ||
	    src->size != dma_buf->size)
		return NULL;
	return src;
}

static bool xen_vdrm_pages_ok(struct page **pages)
{
	return pages && (virt_addr_valid(pages) || is_vmalloc_addr(pages));
}

static struct drm_gem_shmem_object *
xen_vdrm_exporter_shmem(struct drm_gem_object *obj)
{
	struct drm_gem_object *src;

	if (!obj->import_attach || !obj->import_attach->dmabuf)
		return NULL;
	src = xen_vdrm_dmabuf_gem(obj->import_attach->dmabuf);
	if (!src)
		return NULL;
	return to_drm_gem_shmem_obj(src);
}

static void xen_vdrm_paint_page(struct page *page, u32 color)
{
	u32 *p = kmap_local_page(page);
	u32 j;

	for (j = 0; j < PAGE_SIZE / 4; j++)
		p[j] = color;
	/* PVM foreign-map reads RAM; clean the kmap alias, not just the page. */
	dcache_clean_poc((unsigned long)p, (unsigned long)p + PAGE_SIZE);
	kunmap_local(p);
	flush_dcache_page(page);
}

static void xen_vdrm_inval_page(struct page *page)
{
	void *p = kmap_local_page(page);

	/* Drop stale CPU lines. Do not clean — that writebacks zeros over GPU. */
	dcache_inval_poc((unsigned long)p, (unsigned long)p + PAGE_SIZE);
	kunmap_local(p);
}

static u32 xen_vdrm_peek_page(struct page *page)
{
	u32 *p = kmap_local_page(page);
	u32 v;

	dcache_inval_poc((unsigned long)p, (unsigned long)p + 64);
	v = p[0];
	kunmap_local(p);
	return v;
}

static struct page *xen_vdrm_nth_page(struct drm_gem_shmem_object *exp,
				      struct sg_table *sgt, unsigned int idx)
{
	struct sg_page_iter piter;
	unsigned int i = 0;

	if (exp && xen_vdrm_pages_ok(exp->pages) &&
	    idx < (exp->base.size >> PAGE_SHIFT))
		return exp->pages[idx];
	if (!sgt)
		return NULL;
	for_each_sgtable_page(sgt, &piter, 0) {
		if (i++ == idx)
			return sg_page_iter_page(&piter);
	}
	return NULL;
}

static u32 xen_vdrm_peek_xy(struct drm_gem_shmem_object *exp, struct sg_table *sgt,
			    u32 stride, u32 x, u32 y)
{
	u64 off = (u64)y * stride + (u64)x * 4;
	struct page *page = xen_vdrm_nth_page(exp, sgt, off >> PAGE_SHIFT);
	u32 *p;
	u32 v;

	if (!page)
		return 0;
	p = kmap_local_page(page);
	dcache_inval_poc((unsigned long)p + (off & ~PAGE_MASK),
			 (unsigned long)p + (off & ~PAGE_MASK) + 4);
	v = p[(off & (PAGE_SIZE - 1)) / 4];
	kunmap_local(p);
	return v;
}

/* Imported xen-panthor PRIME: prefer exporter pages (same RAM as fill). */
static int xen_vdrm_scanout_imported(struct xen_vdrm_device *vdrm,
				     struct drm_gem_shmem_object *shmem,
				     u32 width, u32 height, u32 stride,
				     u32 fourcc, u64 modifier, u32 plane_off)
{
	struct drm_gem_shmem_object *exp = xen_vdrm_exporter_shmem(&shmem->base);
	struct vdrmif_scanout sc = { 0 };
	struct sg_page_iter piter;
	xen_pfn_t *gfns;
	u32 i = 0, nr_pages;
	int ret;

	if (vdrm->conn_type == DRM_MODE_CONNECTOR_DSI ||
	    vdrm->conn_type == DRM_MODE_CONNECTOR_LVDS)
		return -EOPNOTSUPP;

	{
		struct drm_gem_object *src_obj = exp ? &exp->base : NULL;
		u64 coff = 0;
		u32 cpages = 0;

		if (!src_obj && shmem->base.import_attach &&
		    shmem->base.import_attach->dmabuf)
			src_obj = xen_vdrm_dmabuf_gem(shmem->base.import_attach->dmabuf);
		if (src_obj && xen_panthor_obj_carveout(src_obj, &coff, &cpages)) {
			sc.connector_id = 0;
			sc.width = width;
			sc.height = height;
			sc.stride = stride;
			sc.fourcc = fourcc;
			sc.y0_top = 0;
			sc.nr_pages = cpages ? cpages : (src_obj->size >> PAGE_SHIFT);
			sc.flags = VDRMIF_SCANOUT_F_CARVEOUT;
			sc.modifier = modifier;
			sc.carveout_offset = coff + plane_off;
			vdrm->scanout_logs++;
			if (vdrm->scanout_logs <= 8 ||
			    (vdrm->scanout_logs & 31) == 0)
				dev_info(&vdrm->xbdev->dev,
					 "SCANOUT carveout %ux%u stride=%u off=0x%llx plane=0x%x pages=%u mod=0x%llx n=%u\n",
					 width, height, stride,
					 (unsigned long long)sc.carveout_offset,
					 plane_off, sc.nr_pages,
					 (unsigned long long)modifier,
					 vdrm->scanout_logs);
			ret = xen_vdrm_call(vdrm, VDRMIF_OP_SCANOUT, &sc, sizeof(sc),
					    NULL, 0);
			if (ret)
				return ret;
			xen_vdrm_hold_fb(vdrm, &shmem->base, true);
			return 0;
		}
	}

	if (exp && exp->pages) {
		nr_pages = exp->base.size >> PAGE_SHIFT;
		if (!nr_pages || nr_pages > VDRMIF_MAX_FB_PAGES)
			return -EINVAL;
		gfns = kvmalloc_array(nr_pages, sizeof(*gfns), GFP_KERNEL);
		if (!gfns)
			return -ENOMEM;
		for (i = 0; i < nr_pages; i++) {
			gfns[i] = xen_page_to_gfn(exp->pages[i]);
			xen_vdrm_inval_page(exp->pages[i]);
		}
	} else {
		if (!shmem->sgt)
			return -EINVAL;
		nr_pages = 0;
		for_each_sgtable_page(shmem->sgt, &piter, 0)
			nr_pages++;
		if (!nr_pages || nr_pages > VDRMIF_MAX_FB_PAGES)
			return -EINVAL;
		gfns = kvmalloc_array(nr_pages, sizeof(*gfns), GFP_KERNEL);
		if (!gfns)
			return -ENOMEM;
		i = 0;
		for_each_sgtable_page(shmem->sgt, &piter, 0) {
			struct page *page = sg_page_iter_page(&piter);

			gfns[i++] = xen_page_to_gfn(page);
			xen_vdrm_inval_page(page);
		}
	}

	sc.connector_id = 0;
	sc.width = width;
	sc.height = height;
	sc.stride = stride;
	sc.fourcc = fourcc;
	sc.y0_top = 1;
	sc.nr_pages = nr_pages;
	sc.modifier = modifier;
	{
		u32 first = xen_vdrm_peek_xy(exp, shmem->sgt, stride, 0, 0);
		u32 mid = xen_vdrm_peek_xy(exp, shmem->sgt, stride,
					   width / 2, height / 2);

		vdrm->scanout_logs++;
		if (vdrm->scanout_logs <= 8 || first ||
		    (vdrm->scanout_logs & 31) == 0)
			dev_info(&vdrm->xbdev->dev,
				 "SCANOUT imported %ux%u pages=%u fourcc=0x%08x first=0x%08x mid=0x%08x exp=%d n=%u\n",
				 width, height, nr_pages, fourcc, first, mid,
				 exp && xen_vdrm_pages_ok(exp->pages) ? 1 : 0,
				 vdrm->scanout_logs);
	}
	ret = xen_vdrm_call(vdrm, VDRMIF_OP_SCANOUT, &sc, sizeof(sc),
			    gfns, nr_pages * sizeof(*gfns));
	kvfree(gfns);
	if (ret)
		return ret;
	xen_vdrm_hold_fb(vdrm, &shmem->base, true);
	return 0;
}

static int xen_vdrm_scanout_carveout(struct xen_vdrm_device *vdrm,
				     struct drm_gem_object *hold,
				     u32 width, u32 height, u32 stride,
				     u32 fourcc, u64 modifier, u64 coff,
				     u32 cpages, u32 plane_off, bool imported)
{
	struct vdrmif_scanout sc = { 0 };
	int ret;

	if (vdrm->conn_type == DRM_MODE_CONNECTOR_DSI ||
	    vdrm->conn_type == DRM_MODE_CONNECTOR_LVDS)
		return -EOPNOTSUPP;
	sc.connector_id = 0;
	sc.width = width;
	sc.height = height;
	sc.stride = stride;
	sc.fourcc = fourcc;
	sc.y0_top = 0;
	sc.nr_pages = cpages;
	sc.flags = VDRMIF_SCANOUT_F_CARVEOUT;
	sc.modifier = modifier;
	sc.carveout_offset = coff + plane_off;
	vdrm->scanout_logs++;
	if (vdrm->scanout_logs <= 8 || (vdrm->scanout_logs & 31) == 0)
		dev_info(&vdrm->xbdev->dev,
			 "SCANOUT carveout %ux%u stride=%u off=0x%llx plane=0x%x pages=%u mod=0x%llx n=%u\n",
			 width, height, stride,
			 (unsigned long long)sc.carveout_offset, plane_off,
			 sc.nr_pages, (unsigned long long)modifier,
			 vdrm->scanout_logs);
	ret = xen_vdrm_call(vdrm, VDRMIF_OP_SCANOUT, &sc, sizeof(sc), NULL, 0);
	if (ret)
		return ret;
	xen_vdrm_hold_fb(vdrm, hold, imported);
	return 0;
}

static bool xen_vdrm_fb_carveout(struct drm_gem_object *obj, u64 *coff,
				 u32 *cpages)
{
	struct drm_gem_object *src;

	if (xen_panthor_obj_carveout(obj, coff, cpages))
		return true;
	if (obj->dma_buf && xen_panthor_dmabuf_carveout(obj->dma_buf, coff, cpages))
		return true;
	if (obj->import_attach && obj->import_attach->dmabuf) {
		if (xen_panthor_dmabuf_carveout(obj->import_attach->dmabuf,
						coff, cpages))
			return true;
		src = xen_vdrm_dmabuf_gem(obj->import_attach->dmabuf);
		if (src && xen_panthor_obj_carveout(src, coff, cpages))
			return true;
	}
	return false;
}

static void xen_vdrm_wait_ready(struct drm_gem_object *obj)
{
	struct dma_buf *db;
	struct drm_gem_object *src;
	long t = HZ / 4;

	if (!obj)
		return;
	/* KMS GEM, heap dma_buf, and the panthor exporter — HWC's FB
	 * resv is often empty; Mali's WRITE fence lives on the import.
	 */
	if (obj->resv)
		dma_resv_wait_timeout(obj->resv, DMA_RESV_USAGE_WRITE, false, t);
	db = obj->dma_buf;
	if (db && db->resv && db->resv != obj->resv)
		dma_resv_wait_timeout(db->resv, DMA_RESV_USAGE_WRITE, false, t);
	if (!obj->import_attach || !obj->import_attach->dmabuf)
		return;
	db = obj->import_attach->dmabuf;
	if (db->resv)
		dma_resv_wait_timeout(db->resv, DMA_RESV_USAGE_WRITE, false, t);
	src = xen_vdrm_dmabuf_gem(db);
	if (src && src->resv && src->resv != db->resv)
		dma_resv_wait_timeout(src->resv, DMA_RESV_USAGE_WRITE, false, t);
}

static int xen_vdrm_scanout(struct xen_vdrm_device *vdrm,
			    struct drm_framebuffer *fb)
{
	struct drm_gem_object *obj = drm_gem_fb_get_obj(fb, 0);
	u64 coff = 0;
	u32 cpages = 0;

	if (!obj)
		return -EINVAL;
	xen_vdrm_wait_ready(obj);
	if (xen_vdrm_fb_carveout(obj, &coff, &cpages))
		return xen_vdrm_scanout_carveout(vdrm, obj, fb->width, fb->height,
						 fb->pitches[0], fb->format->format,
						 fb->modifier, coff, cpages,
						 fb->offsets[0],
						 drm_gem_is_imported(obj));
	if (drm_gem_is_imported(obj))
		return xen_vdrm_scanout_imported(vdrm, to_drm_gem_shmem_obj(obj),
						 fb->width, fb->height, fb->pitches[0],
						 fb->format->format, fb->modifier,
						 fb->offsets[0]);
	return xen_vdrm_scanout_shmem(vdrm, to_drm_gem_shmem_obj(obj),
				      fb->width, fb->height, fb->pitches[0],
				      fb->format->format, fb->modifier);
}

#define DRM_VDRM_SCANOUT_GEM		0x00
struct drm_vdrm_scanout_gem {
	__u32 handle;
	__u32 width;
	__u32 height;
	__u32 stride;
	__u32 fourcc;
	__u32 fill;
	__u32 color;
};
#define DRM_IOCTL_VDRM_SCANOUT_GEM \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_VDRM_SCANOUT_GEM, struct drm_vdrm_scanout_gem)

static int xen_vdrm_fill_obj(struct drm_gem_object *obj, u32 color)
{
	struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(obj);
	struct drm_gem_shmem_object *exp = xen_vdrm_exporter_shmem(obj);
	struct sg_page_iter piter;
	u32 i, first;
	int ret;

	if (exp && exp->pages) {
		for (i = 0; i < exp->base.size >> PAGE_SHIFT; i++)
			xen_vdrm_paint_page(exp->pages[i], color);
		first = xen_vdrm_peek_page(exp->pages[0]);
		pr_info("xen-vdrm: fill exporter first=0x%08x color=0x%08x pages=%lu\n",
			first, color, exp->base.size >> PAGE_SHIFT);
		return first == color ? 0 : -EIO;
	}
	if (drm_gem_is_imported(obj)) {
		if (!shmem->sgt)
			return -EINVAL;
		for_each_sgtable_page(shmem->sgt, &piter, 0)
			xen_vdrm_paint_page(sg_page_iter_page(&piter), color);
		return 0;
	}
	ret = drm_gem_shmem_pin(shmem);
	if (ret)
		return ret;
	for (i = 0; i < obj->size >> PAGE_SHIFT; i++)
		xen_vdrm_paint_page(shmem->pages[i], color);
	first = xen_vdrm_peek_page(shmem->pages[0]);
	drm_gem_shmem_unpin(shmem);
	pr_info("xen-vdrm: fill local first=0x%08x color=0x%08x\n", first, color);
	return first == color ? 0 : -EIO;
}

/* Sideload test: optional CPU fill, then SCANOUT without DRM master. */
static int xen_vdrm_ioctl_scanout_gem(struct drm_device *dev, void *data,
				      struct drm_file *file)
{
	struct drm_vdrm_scanout_gem *a = data;
	struct drm_gem_object *obj;
	int ret;

	obj = drm_gem_object_lookup(file, a->handle);
	if (!obj)
		return -ENOENT;
	if (a->fill) {
		ret = xen_vdrm_fill_obj(obj, a->color);
		if (ret) {
			drm_gem_object_put(obj);
			return ret;
		}
	}
	if (drm_gem_is_imported(obj))
		ret = xen_vdrm_scanout_imported(to_vdrm(dev),
						to_drm_gem_shmem_obj(obj),
						a->width, a->height, a->stride,
						a->fourcc, 0, 0);
	else
		ret = xen_vdrm_scanout_shmem(to_vdrm(dev),
					     to_drm_gem_shmem_obj(obj),
					     a->width, a->height, a->stride,
					     a->fourcc, 0);
	drm_gem_object_put(obj);
	return ret;
}

static const struct drm_ioctl_desc xen_vdrm_ioctls[] = {
	DRM_IOCTL_DEF_DRV(VDRM_SCANOUT_GEM, xen_vdrm_ioctl_scanout_gem,
			  DRM_RENDER_ALLOW),
};

static void xen_vdrm_selftest(struct xen_vdrm_device *vdrm)
{
	struct drm_gem_shmem_object *shmem;
	size_t size = PAGE_ALIGN((size_t)vdrm->width * vdrm->height * 4);
	u32 i, j;
	int ret, st;

	for (i = 0; i < 50; i++) {
		st = xenbus_read_unsigned(vdrm->xbdev->otherend, "state", 0);
		if (st >= XenbusStateConnected)
			break;
		msleep(100);
	}

	shmem = drm_gem_shmem_create(&vdrm->drm, size);
	if (IS_ERR(shmem)) {
		dev_warn(&vdrm->xbdev->dev, "self-test BO failed (%ld)\n",
			 PTR_ERR(shmem));
		return;
	}
	ret = drm_gem_shmem_pin(shmem);
	if (ret) {
		drm_gem_object_put(&shmem->base);
		dev_warn(&vdrm->xbdev->dev, "self-test pin failed (%d)\n", ret);
		return;
	}
	for (i = 0; i < shmem->base.size >> PAGE_SHIFT; i++) {
		u32 *p = kmap_local_page(shmem->pages[i]);

		for (j = 0; j < PAGE_SIZE / 4; j++)
			p[j] = 0x00ff0000;
		kunmap_local(p);
		flush_dcache_page(shmem->pages[i]);
	}
	drm_gem_shmem_unpin(shmem);

	ret = xen_vdrm_scanout_shmem(vdrm, shmem, vdrm->width, vdrm->height,
				     vdrm->width * 4, DRM_FORMAT_XRGB8888, 0);
	/* hold_fb owns the object on success; always drop the create ref. */
	drm_gem_object_put(&shmem->base);
	if (ret) {
		dev_warn(&vdrm->xbdev->dev, "self-test SCANOUT failed (%d)\n", ret);
		return;
	}
	dev_info(&vdrm->xbdev->dev,
		 "self-test OK: red %ux%u SCANOUT sent\n",
		 vdrm->width, vdrm->height);
}

static void xen_vdrm_selftest_work(struct work_struct *work)
{
	struct xen_vdrm_device *vdrm =
		container_of(work, struct xen_vdrm_device, selftest_work.work);

	/* Weston/DBS are often still coming up at the first probe SCANOUT. */
	if (vdrm->userspace_scanout)
		return;
	xen_vdrm_selftest(vdrm);
}

static void xen_vdrm_handle_vblank(struct xen_vdrm_device *vdrm)
{
	if (!vdrm->drm_registered)
		return;
	vdrm->last_vblank_jiffies = jiffies;
	drm_crtc_handle_vblank(&vdrm->pipe.crtc);
	if (vdrm->vblank_logs < 3) {
		dev_info(&vdrm->xbdev->dev, "VBLANK from Weston\n");
		vdrm->vblank_logs++;
	}
}

static void xen_vdrm_vblank_fallback(struct work_struct *work)
{
	struct xen_vdrm_device *vdrm =
		container_of(work, struct xen_vdrm_device, vblank_work.work);

	if (!vdrm->vblank_on)
		return;
	/* Virtual monitor clock at mode refresh. DBS/Weston may also
	 * tick; skip if a real present landed in this period.
	 */
	if (time_after(jiffies, vdrm->last_vblank_jiffies +
		       vdrm->vblank_period / 2))
		xen_vdrm_handle_vblank(vdrm);
	schedule_delayed_work(&vdrm->vblank_work, vdrm->vblank_period);
}

static int xen_vdrm_enable_vblank(struct drm_simple_display_pipe *pipe)
{
	struct xen_vdrm_device *vdrm = to_vdrm(pipe->crtc.dev);

	vdrm->vblank_on = true;
	vdrm->last_vblank_jiffies = jiffies;
	schedule_delayed_work(&vdrm->vblank_work, vdrm->vblank_period);
	return 0;
}

static void xen_vdrm_disable_vblank(struct drm_simple_display_pipe *pipe)
{
	struct xen_vdrm_device *vdrm = to_vdrm(pipe->crtc.dev);

	vdrm->vblank_on = false;
	cancel_delayed_work_sync(&vdrm->vblank_work);
}

static int xen_vdrm_pipe_check(struct drm_simple_display_pipe *pipe,
			       struct drm_plane_state *plane_state,
			       struct drm_crtc_state *crtc_state)
{
	(void)pipe;
	(void)plane_state;
	/* Real VBLANK comes from Weston; do not let DRM fake it. */
	crtc_state->no_vblank = false;
	return 0;
}

static void xen_vdrm_pipe_enable(struct drm_simple_display_pipe *pipe,
				 struct drm_crtc_state *crtc_state,
				 struct drm_plane_state *plane_state)
{
	struct xen_vdrm_device *vdrm = to_vdrm(pipe->crtc.dev);

	(void)crtc_state;
	vdrm->userspace_scanout = true;
	cancel_delayed_work(&vdrm->selftest_work);
	drm_crtc_vblank_on(&pipe->crtc);
	if (plane_state && plane_state->fb)
		xen_vdrm_scanout(vdrm, plane_state->fb);
}

static void xen_vdrm_pipe_update(struct drm_simple_display_pipe *pipe,
				 struct drm_plane_state *old_state)
{
	struct xen_vdrm_device *vdrm = to_vdrm(pipe->crtc.dev);
	struct drm_plane_state *s = pipe->plane.state;
	struct drm_crtc *crtc = &pipe->crtc;
	struct drm_pending_vblank_event *event = crtc->state->event;

	(void)old_state;
	vdrm->userspace_scanout = true;
	cancel_delayed_work(&vdrm->selftest_work);
	if (s && s->fb) {
		int ret = xen_vdrm_scanout(vdrm, s->fb);

		if (ret && vdrm->scanout_fail_logs < 3) {
			drm_warn(pipe->crtc.dev, "SCANOUT failed (%d)\n", ret);
			vdrm->scanout_fail_logs++;
		}
	}
	if (event) {
		unsigned long flags;

		spin_lock_irqsave(&crtc->dev->event_lock, flags);
		crtc->state->event = NULL;
		if (drm_crtc_vblank_get(crtc) == 0)
			drm_crtc_arm_vblank_event(crtc, event);
		else
			drm_crtc_send_vblank_event(crtc, event);
		spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
	}
}

static void xen_vdrm_pipe_disable(struct drm_simple_display_pipe *pipe)
{
	struct xen_vdrm_device *vdrm = to_vdrm(pipe->crtc.dev);
	struct vdrmif_disable d = { .connector_id = 0 };

	drm_crtc_vblank_off(&pipe->crtc);
	xen_vdrm_call(vdrm, VDRMIF_OP_DISABLE, &d, sizeof(d), NULL, 0);
	if (vdrm->pinned) {
		if (!drm_gem_is_imported(vdrm->pinned))
			drm_gem_shmem_unpin(to_drm_gem_shmem_obj(vdrm->pinned));
		drm_gem_object_put(vdrm->pinned);
		vdrm->pinned = NULL;
	}
}

static const struct drm_simple_display_pipe_funcs xen_vdrm_pipe_funcs = {
	.enable = xen_vdrm_pipe_enable,
	.update = xen_vdrm_pipe_update,
	.disable = xen_vdrm_pipe_disable,
	.check = xen_vdrm_pipe_check,
	.enable_vblank = xen_vdrm_enable_vblank,
	.disable_vblank = xen_vdrm_disable_vblank,
};

static int xen_vdrm_get_modes(struct drm_connector *connector)
{
	struct xen_vdrm_device *vdrm = to_vdrm(connector->dev);
	struct drm_display_mode *mode;

	mode = drm_cvt_mode(connector->dev, vdrm->width, vdrm->height,
			    vdrm->refresh, false, false, false);
	if (!mode)
		return 0;
	mode->type |= DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_probed_add(connector, mode);
	return 1;
}

static int xen_vdrm_detect(struct drm_connector *connector,
			   struct drm_modeset_acquire_ctx *ctx, bool force)
{
	struct xen_vdrm_device *vdrm = to_vdrm(connector->dev);

	return vdrm->connected ? connector_status_connected :
		connector_status_disconnected;
}

static const struct drm_connector_helper_funcs xen_vdrm_conn_helper = {
	.get_modes = xen_vdrm_get_modes,
	.detect_ctx = xen_vdrm_detect,
};

static const struct drm_connector_funcs xen_vdrm_conn_funcs = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_mode_config_funcs xen_vdrm_mode_config_funcs = {
	.fb_create = drm_gem_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static const struct file_operations xen_vdrm_fops = {
	.owner = THIS_MODULE,
	.open = drm_open,
	.release = drm_release,
	.unlocked_ioctl = drm_ioctl,
	.compat_ioctl = drm_compat_ioctl,
	.poll = drm_poll,
	.read = drm_read,
	.llseek = noop_llseek,
	.mmap = drm_gem_mmap,
	.fop_flags = FOP_UNSIGNED_OFFSET,
};

static struct device *xen_vdrm_attach_dev(struct drm_device *dev)
{
	struct xen_vdrm_device *vdrm = to_vdrm(dev);

	if (vdrm->dma_pdev)
		return &vdrm->dma_pdev->dev;
	return drm_dev_dma_dev(dev);
}

/* Same-VM xen-panthor native BOs: sgt from exporter pages, no DMA map. */
static struct drm_gem_object *xen_vdrm_prime_import(struct drm_device *dev,
						    struct dma_buf *dma_buf)
{
	struct dma_buf_attachment *attach;
	struct drm_gem_object *src, *obj;
	struct drm_gem_shmem_object *src_shmem;
	struct sg_table *sgt;
	struct device *attach_dev = xen_vdrm_attach_dev(dev);

	src = xen_vdrm_dmabuf_gem(dma_buf);
	if (!src)
		return drm_gem_prime_import_dev(dev, dma_buf, attach_dev);
	src_shmem = to_drm_gem_shmem_obj(src);
	if (!xen_vdrm_pages_ok(src_shmem->pages))
		return drm_gem_prime_import_dev(dev, dma_buf, attach_dev);

	get_dma_buf(dma_buf);
	attach = dma_buf_attach(dma_buf, attach_dev);
	if (IS_ERR(attach)) {
		dma_buf_put(dma_buf);
		return ERR_CAST(attach);
	}
	sgt = drm_prime_pages_to_sg(dev, src_shmem->pages,
				    src->size >> PAGE_SHIFT);
	if (IS_ERR(sgt)) {
		dma_buf_detach(dma_buf, attach);
		dma_buf_put(dma_buf);
		return ERR_CAST(sgt);
	}
	obj = drm_gem_shmem_prime_import_sg_table(dev, attach, sgt);
	if (IS_ERR(obj)) {
		sg_free_table(sgt);
		kfree(sgt);
		dma_buf_detach(dma_buf, attach);
		dma_buf_put(dma_buf);
		return obj;
	}
	obj->import_attach = attach;
	obj->resv = dma_buf->resv;
	return obj;
}

static const struct drm_driver xen_vdrm_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.fops = &xen_vdrm_fops,
	.ioctls = xen_vdrm_ioctls,
	.num_ioctls = ARRAY_SIZE(xen_vdrm_ioctls),
	.dumb_create = drm_gem_shmem_dumb_create,
	.gem_prime_import = xen_vdrm_prime_import,
	.gem_prime_import_sg_table = drm_gem_shmem_prime_import_sg_table,
	.name = DRIVER_NAME,
	.desc = DRIVER_DESC,
	.major = DRIVER_MAJOR,
	.minor = DRIVER_MINOR,
};

static int xen_vdrm_parse_type(const char *s, unsigned int *out)
{
	if (!strcasecmp(s, "HDMI-A") || !strcasecmp(s, "HDMI")) {
		*out = DRM_MODE_CONNECTOR_HDMIA;
		return 0;
	}
	if (!strcasecmp(s, "DP") || !strcasecmp(s, "DisplayPort")) {
		*out = DRM_MODE_CONNECTOR_DisplayPort;
		return 0;
	}
	if (!strcasecmp(s, "DSI")) {
		*out = DRM_MODE_CONNECTOR_DSI;
		return 0;
	}
	if (!strcasecmp(s, "LVDS")) {
		*out = DRM_MODE_CONNECTOR_LVDS;
		return 0;
	}
	return -EINVAL;
}

static int xen_vdrm_read_policy(struct xenbus_device *dev,
				struct xen_vdrm_device *vdrm)
{
	char *type;
	int i, ret;
	unsigned int w, h, r, connected;

	for (i = 0; i < 50; i++) {
		type = xenbus_read(XBT_NIL, dev->otherend, "connector/0/type",
				   NULL);
		if (!IS_ERR(type))
			break;
		msleep(100);
	}
	if (IS_ERR(type))
		return PTR_ERR(type);

	ret = xen_vdrm_parse_type(type, &vdrm->conn_type);
	kfree(type);
	if (ret)
		return ret;

	ret = xenbus_scanf(XBT_NIL, dev->otherend, "connector/0/width", "%u", &w);
	if (ret != 1)
		return -EINVAL;
	ret = xenbus_scanf(XBT_NIL, dev->otherend, "connector/0/height", "%u", &h);
	if (ret != 1)
		return -EINVAL;
	ret = xenbus_scanf(XBT_NIL, dev->otherend, "connector/0/refresh", "%u", &r);
	if (ret != 1)
		return -EINVAL;
	ret = xenbus_scanf(XBT_NIL, dev->otherend, "connector/0/connected",
			   "%u", &connected);
	if (ret != 1)
		connected = 1;

	if (!w || !h || !r || w > 7680 || h > 4320 || r > 240)
		return -EINVAL;

	vdrm->width = w;
	vdrm->height = h;
	vdrm->refresh = r;
	vdrm->connected = !!connected;
	return 0;
}

static irqreturn_t xen_vdrm_interrupt(int irq, void *dev_id)
{
	struct xen_vdrm_device *vdrm = dev_id;
	struct vdrmif_sring *ring = vdrm->ring;

	(void)irq;
	while (ring->evt_cons != ring->evt_prod) {
		struct vdrmif_evt evt = ring->evts[ring->evt_cons % VDRMIF_EVT_DEPTH];

		ring->evt_cons++;
		if (evt.type == VDRMIF_EVT_VBLANK)
			xen_vdrm_handle_vblank(vdrm);
	}
	wake_up(&vdrm->wq);
	return IRQ_HANDLED;
}

static int xen_vdrm_connect(struct xenbus_device *dev,
			    struct xen_vdrm_device *vdrm)
{
	int ret, evtchn;
	struct xenbus_transaction xbt;

	ret = gnttab_grant_foreign_access(dev->otherend_id,
					  virt_to_gfn(vdrm->ring), 0);
	if (ret < 0)
		return ret;
	vdrm->gref = ret;

	ret = xenbus_alloc_evtchn(dev, &evtchn);
	if (ret)
		goto err_grant;

	ret = bind_evtchn_to_irqhandler(evtchn, xen_vdrm_interrupt, 0,
					"vdrm", vdrm);
	if (ret < 0)
		goto err_evtchn;
	vdrm->irq = ret;
	vdrm->evtchn = evtchn;

again:
	ret = xenbus_transaction_start(&xbt);
	if (ret)
		goto err_irq;
	ret = xenbus_printf(xbt, dev->nodename, "page-gref", "%u", vdrm->gref);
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
	unbind_from_irqhandler(vdrm->irq, vdrm);
	vdrm->irq = -1;
err_evtchn:
	xenbus_free_evtchn(dev, evtchn);
err_grant:
	gnttab_end_foreign_access(vdrm->gref, NULL);
	vdrm->gref = -1;
	return ret;
}

static int xen_vdrm_kms_init(struct xen_vdrm_device *vdrm)
{
	struct drm_device *drm = &vdrm->drm;
	int ret;

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;

	drm->mode_config.min_width = 0;
	drm->mode_config.min_height = 0;
	drm->mode_config.max_width = 7680;
	drm->mode_config.max_height = 4320;
	drm->mode_config.funcs = &xen_vdrm_mode_config_funcs;

	ret = drm_connector_init(drm, &vdrm->connector, &xen_vdrm_conn_funcs,
				 vdrm->conn_type);
	if (ret)
		return ret;
	drm_connector_helper_add(&vdrm->connector, &xen_vdrm_conn_helper);

	ret = drm_simple_display_pipe_init(drm, &vdrm->pipe, &xen_vdrm_pipe_funcs,
					   xen_vdrm_formats,
					   ARRAY_SIZE(xen_vdrm_formats),
					   NULL, &vdrm->connector);
	if (ret)
		return ret;
	ret = drm_vblank_init(drm, 1);
	if (ret)
		return ret;

	drm_mode_config_reset(drm);
	return 0;
}

static int xen_vdrm_probe(struct xenbus_device *dev,
			  const struct xenbus_device_id *id)
{
	struct platform_device *pdev;
	struct xen_vdrm_device *vdrm;
	int ret;

	pdev = platform_device_register_data(&dev->dev, "xen-vdrm-dma",
					     PLATFORM_DEVID_AUTO, NULL, 0);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	ret = dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret) {
		platform_device_unregister(pdev);
		return ret;
	}

	vdrm = devm_drm_dev_alloc(&dev->dev, &xen_vdrm_driver,
				  struct xen_vdrm_device, drm);
	if (IS_ERR(vdrm)) {
		platform_device_unregister(pdev);
		return PTR_ERR(vdrm);
	}

	BUILD_BUG_ON(sizeof(struct vdrmif_sring) > PAGE_SIZE);

	vdrm->xbdev = dev;
	vdrm->dma_pdev = pdev;
	vdrm->irq = -1;
	vdrm->gref = -1;
	mutex_init(&vdrm->req_lock);
	init_waitqueue_head(&vdrm->wq);
	dev_set_drvdata(&dev->dev, vdrm);

	ret = xen_vdrm_read_policy(dev, vdrm);
	if (ret)
		goto err_pdev;

	vdrm->ring = (void *)__get_free_page(GFP_KERNEL | __GFP_ZERO);
	if (!vdrm->ring) {
		ret = -ENOMEM;
		goto err_pdev;
	}

	ret = xen_vdrm_connect(dev, vdrm);
	if (ret)
		goto err_ring;

	ret = xen_vdrm_kms_init(vdrm);
	if (ret)
		goto err_connect;

	ret = drm_dev_register(&vdrm->drm, 0);
	if (ret)
		goto err_connect;
	vdrm->drm_registered = true;

	dev_info(&dev->dev, "registered %ux%u@%u type=%u\n",
		 vdrm->width, vdrm->height, vdrm->refresh, vdrm->conn_type);
	INIT_DELAYED_WORK(&vdrm->selftest_work, xen_vdrm_selftest_work);
	INIT_DELAYED_WORK(&vdrm->vblank_work, xen_vdrm_vblank_fallback);
	vdrm->vblank_period = msecs_to_jiffies(vdrm->refresh ?
					       (1000 / vdrm->refresh) : 16);
	if (!vdrm->vblank_period)
		vdrm->vblank_period = 1;
	/* Skip CPU red fill so HDMI shows only HWC SCANOUT (or black). */
	/* xen_vdrm_selftest(vdrm); */
	/* schedule_delayed_work(&vdrm->selftest_work, 3 * HZ); */
	return 0;

err_connect:
	if (vdrm->irq >= 0)
		unbind_from_irqhandler(vdrm->irq, vdrm);
	if (vdrm->evtchn)
		xenbus_free_evtchn(dev, vdrm->evtchn);
	if (vdrm->gref >= 0)
		gnttab_end_foreign_access(vdrm->gref, NULL);
	vdrm->irq = -1;
	vdrm->gref = -1;
err_ring:
	free_page((unsigned long)vdrm->ring);
err_pdev:
	platform_device_unregister(pdev);
	vdrm->dma_pdev = NULL;
	return ret;
}

static void xen_vdrm_remove(struct xenbus_device *dev)
{
	struct xen_vdrm_device *vdrm = dev_get_drvdata(&dev->dev);

	cancel_delayed_work_sync(&vdrm->selftest_work);
	cancel_delayed_work_sync(&vdrm->vblank_work);
	if (vdrm->drm_registered)
		drm_dev_unplug(&vdrm->drm);
	if (vdrm->pinned) {
		if (!drm_gem_is_imported(vdrm->pinned))
			drm_gem_shmem_unpin(to_drm_gem_shmem_obj(vdrm->pinned));
		drm_gem_object_put(vdrm->pinned);
		vdrm->pinned = NULL;
	}
	if (vdrm->irq >= 0)
		unbind_from_irqhandler(vdrm->irq, vdrm);
	if (vdrm->gref >= 0)
		gnttab_end_foreign_access(vdrm->gref, NULL);
	if (vdrm->ring)
		free_page((unsigned long)vdrm->ring);
	if (vdrm->dma_pdev) {
		platform_device_unregister(vdrm->dma_pdev);
		vdrm->dma_pdev = NULL;
	}
}

static void xen_vdrm_backend_changed(struct xenbus_device *dev,
				     enum xenbus_state backend_state)
{
	switch (backend_state) {
	case XenbusStateInitWait:
		xenbus_switch_state(dev, XenbusStateConnected);
		break;
	case XenbusStateConnected:
		if (dev->state < XenbusStateConnected)
			xenbus_switch_state(dev, XenbusStateConnected);
		break;
	case XenbusStateClosing:
	case XenbusStateClosed:
		xenbus_frontend_closed(dev);
		break;
	default:
		break;
	}
}

static const struct xenbus_device_id xen_vdrm_ids[] = {
	{ "vdrm" },
	{ "" }
};

static struct xenbus_driver xen_vdrm_xenbus = {
	.ids = xen_vdrm_ids,
	.probe = xen_vdrm_probe,
	.remove = xen_vdrm_remove,
	.otherend_changed = xen_vdrm_backend_changed,
};

static int __init xen_vdrm_init(void)
{
	if (!xen_domain())
		return -ENODEV;
	return xenbus_register_frontend(&xen_vdrm_xenbus);
}

static void __exit xen_vdrm_cleanup(void)
{
	xenbus_unregister_driver(&xen_vdrm_xenbus);
}

module_init(xen_vdrm_init);
module_exit(xen_vdrm_cleanup);

MODULE_DESCRIPTION("Xen virtual DRM/KMS frontend");
MODULE_AUTHOR("Venkata Atchuta Bheemeswara Sarma Darbha");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
