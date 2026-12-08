/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _PANTHORIF_H_
#define _PANTHORIF_H_

#if defined(__KERNEL__) || defined(__linux__)
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint8_t  __u8;
typedef uint32_t __u32;
typedef int32_t  __s32;
typedef uint64_t __u64;
#endif

#define PANTHORIF_RING_DEPTH		8
#define PANTHORIF_EVT_DEPTH		16
#define PANTHORIF_INLINE		128
#define PANTHORIF_OOB_DIRECT		8
#define PANTHORIF_MAX_OOB_PAGES		8192
#define PANTHORIF_MAX_CLIENTS		32
#define PANTHORIF_MAX_BIND_OPS		256
#define PANTHORIF_MAX_QUEUES		16
#define PANTHORIF_MAX_SUBMITS		64
#define PANTHORIF_MAX_BO_PAGES		131072

#define PANTHORIF_REQ_OOB_INDIRECT	(1u << 0)
#define PANTHORIF_BO_F_CARVEOUT		(1u << 0)
#define PANTHORIF_BO_F_REUSE_CARVEOUT	(1u << 1)
#define PANTHORIF_BO_F_KEEP_CARVEOUT	(1u << 2)

enum panthorif_op {
	PANTHORIF_OP_OPEN = 1,
	PANTHORIF_OP_CLOSE,
	PANTHORIF_OP_DEV_QUERY,
	PANTHORIF_OP_VM_CREATE,
	PANTHORIF_OP_VM_DESTROY,
	PANTHORIF_OP_VM_BIND,
	PANTHORIF_OP_VM_GET_STATE,
	PANTHORIF_OP_BO_CREATE,
	PANTHORIF_OP_BO_DESTROY,
	PANTHORIF_OP_GROUP_CREATE,
	PANTHORIF_OP_GROUP_DESTROY,
	PANTHORIF_OP_GROUP_SUBMIT,
	PANTHORIF_OP_GROUP_GET_STATE,
	PANTHORIF_OP_TILER_HEAP_CREATE,
	PANTHORIF_OP_TILER_HEAP_DESTROY,
};

enum panthorif_evt_type {
	PANTHORIF_EVT_JOB_DONE = 1,
};

struct panthorif_req {
	__u32 id;
	__u32 op;
	__u32 client_id;
	__u32 flags;
	__u32 data_len;
	__u32 oob_nr_pages;
	__u32 oob_grefs[PANTHORIF_OOB_DIRECT];
	__u8 data[PANTHORIF_INLINE];
};

struct panthorif_rsp {
	__u32 id;
	__s32 ret;
	__u32 data_len;
	__u32 reserved;
	__u8 data[PANTHORIF_INLINE];
};

struct panthorif_evt {
	__u32 type;
	__u32 client_id;
	__u32 job_id;
	__u32 status;
	__u32 group_handle;
	__u32 pad;
};

struct panthorif_sring {
	__u32 req_prod, req_cons;
	__u32 rsp_prod, rsp_cons;
	__u32 evt_prod, evt_cons;
	struct panthorif_req reqs[PANTHORIF_RING_DEPTH];
	struct panthorif_rsp rsps[PANTHORIF_RING_DEPTH];
	struct panthorif_evt evts[PANTHORIF_EVT_DEPTH];
};

struct panthorif_open_rsp {
	__u32 client_id;
};

struct panthorif_dev_query_req {
	__u32 type;
	__u32 out_size;
};

struct panthorif_dev_query_rsp {
	__u32 size;
	__u8 data[PANTHORIF_INLINE];
};

/* Wire format differs from UAPI: GFN list is out-of-band, not in the ioctl. */
struct panthorif_bo_create {
	__u64 size;
	__u32 flags;
	__u32 exclusive_vm_id;
	__u32 avm_handle;
	__u32 nr_pages;
	/* Non-zero with PANTHORIF_BO_F_REUSE_CARVEOUT: import this span. */
	__u64 carveout_offset;
};

struct panthorif_bo_create_rsp {
	__u64 carveout_offset;
	__u64 carveout_ipa;
	__u32 flags;
	__u32 pad;
};

struct panthorif_bo_destroy {
	__u32 avm_handle;
	__u32 pad;
};

struct panthorif_vm_bind {
	__u32 vm_id;
	__u32 flags;
	__u32 op_count;
	__u32 op_stride;
};

struct panthorif_group_create {
	__u8 max_compute_cores;
	__u8 max_fragment_cores;
	__u8 max_tiler_cores;
	__u8 priority;
	__u32 vm_id;
	__u64 compute_core_mask;
	__u64 fragment_core_mask;
	__u64 tiler_core_mask;
	__u32 queue_count;
	__u32 queue_stride;
};

struct panthorif_group_create_rsp {
	__u32 group_handle;
};

struct panthorif_group_submit {
	__u32 group_handle;
	__u32 job_id;
	__u32 submit_count;
	__u32 submit_stride;
};

struct panthorif_tiler_heap_create_rsp {
	__u32 handle;
	__u32 pad;
	__u64 tiler_heap_ctx_gpu_va;
	__u64 first_heap_chunk_gpu_va;
};

#endif
