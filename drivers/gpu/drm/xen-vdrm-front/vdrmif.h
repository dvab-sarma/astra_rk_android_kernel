/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _VDRMIF_H_
#define _VDRMIF_H_

#if defined(__KERNEL__) || defined(__linux__)
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint8_t  __u8;
typedef uint32_t __u32;
typedef int32_t  __s32;
typedef uint64_t __u64;
#endif

#define VDRMIF_RING_DEPTH		8
#define VDRMIF_EVT_DEPTH		16
#define VDRMIF_INLINE			128
#define VDRMIF_OOB_DIRECT		8
#define VDRMIF_MAX_OOB_PAGES		256
#define VDRMIF_MAX_FB_PAGES		131072

#define VDRMIF_REQ_OOB_INDIRECT		(1u << 0)
#define VDRMIF_SCANOUT_F_CARVEOUT	(1u << 0)

enum vdrmif_op {
	VDRMIF_OP_SCANOUT = 1,
	VDRMIF_OP_DISABLE,
};

enum vdrmif_evt_type {
	VDRMIF_EVT_VBLANK = 1,
	VDRMIF_EVT_HOTPLUG,
};

struct vdrmif_req {
	__u32 id;
	__u32 op;
	__u32 flags;
	__u32 data_len;
	__u32 oob_nr_pages;
	__u32 reserved;
	__u32 oob_grefs[VDRMIF_OOB_DIRECT];
	__u8 data[VDRMIF_INLINE];
};

struct vdrmif_rsp {
	__u32 id;
	__s32 ret;
	__u32 data_len;
	__u32 reserved;
	__u8 data[VDRMIF_INLINE];
};

struct vdrmif_evt {
	__u32 type;
	__u32 connector_id;
	__u32 status;
	__u32 pad;
};

struct vdrmif_sring {
	__u32 req_prod, req_cons;
	__u32 rsp_prod, rsp_cons;
	__u32 evt_prod, evt_cons;
	struct vdrmif_req reqs[VDRMIF_RING_DEPTH];
	struct vdrmif_rsp rsps[VDRMIF_RING_DEPTH];
	struct vdrmif_evt evts[VDRMIF_EVT_DEPTH];
};

struct vdrmif_scanout {
	__u32 connector_id;
	__u32 width;
	__u32 height;
	__u32 stride;
	__u32 fourcc;
	__u32 y0_top;
	__u32 nr_pages;
	__u32 flags;
	__u64 modifier;
	__u64 carveout_offset;
};

struct vdrmif_disable {
	__u32 connector_id;
	__u32 pad;
};

#endif
