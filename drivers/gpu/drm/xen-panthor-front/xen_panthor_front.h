/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _XEN_PANTHOR_FRONT_H_
#define _XEN_PANTHOR_FRONT_H_

struct drm_gem_object;
struct dma_buf;

bool xen_panthor_obj_carveout(struct drm_gem_object *obj, u64 *offset_out,
			      u32 *nr_pages_out);
bool xen_panthor_dmabuf_carveout(struct dma_buf *dmabuf, u64 *offset_out,
				 u32 *nr_pages_out);

#endif
