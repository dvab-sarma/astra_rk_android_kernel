/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VBLKIF_H
#define VBLKIF_H

#include <linux/types.h>

/*
 * Custom, simple "vblk" wire protocol for our own AVM-side frontend
 * (xen-vblk-front.c), paired with the userspace backend_vblk.c class
 * in xen-pvbackend on PVM - NOT the real Xen blkif protocol. See
 * xen-pvbackend's README_BLK.md "vblk" section for why this exists:
 * real blkif's xen-blkfront.c never got past device_add_disk() against
 * our own userspace "vbd" backend for reasons that couldn't be pinned
 * down further without AVM kernel instrumentation.
 *
 * Deliberately simple, to close off whole bug classes instead of
 * chasing them:
 *   - Ring slot count is hardcoded (never computed from page/entry
 *     size), so there is no real-blkif-style "__RING_SIZE rounds down
 *     to a power of two" trap to get wrong.
 *   - Every request's buffer is a flat list of granted pages carrying
 *     exactly `length` bytes packed contiguously, offset 0, no
 *     per-segment framing - the backend does one pread()/pwrite() of
 *     exactly that many bytes against the whole mapped span in one
 *     call. This frontend's bounce buffer packs bytes the same way
 *     (across page boundaries, not one page per bio segment) - see
 *     vblk_fill_bounce()/vblk_drain_bounce_to_bio() below for the
 *     real, found-and-fixed data-corruption bug this caused when it
 *     didn't.
 *
 * Must stay byte-identical to xen-pvbackend's own copy of this header
 * (files/vblkif.h) - the two are compiled by entirely different
 * toolchains (this one by AVM's kernel build, that one by PVM's
 * userspace build) and never share a common header tree.
 */

#define VBLK_RING_NR_ENTS       16
#define VBLK_MAX_PAGES_PER_REQ  8
#define VBLK_PAGE_SIZE          4096

#define VBLK_OP_READ   0
#define VBLK_OP_WRITE  1
#define VBLK_OP_FLUSH  2

#define VBLK_STATUS_OK     0
#define VBLK_STATUS_ERROR  (-1)

struct vblk_request {
	__u64 id;
	__u8  op;
	__u8  nr_pages;
	__u16 pad0;
	__u64 offset;   /* byte offset into the device */
	__u32 length;   /* byte length actually in use, <= nr_pages*4096 */
	__u32 gref[VBLK_MAX_PAGES_PER_REQ];
};

struct vblk_response {
	__u64 id;
	__s16 status;
	__u8  pad1[6];
};

union vblk_ring_entry {
	struct vblk_request  req;
	struct vblk_response rsp;
};

struct vblk_sring_hdr {
	__u32 req_prod, req_event, rsp_prod, rsp_event;
	__u8  pad[48];
};

#endif /* VBLKIF_H */
