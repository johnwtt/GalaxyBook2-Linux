/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Userspace ABI of /dev/egisfp, the Galaxy Book2 (SM-W737) Egis fingerprint
 * transport. One ioctl sends a request buffer to the Egisfp64 trusted app and
 * returns its response; the protocol itself is up to userspace.
 */
#ifndef _GB2_EGISFP_H
#define _GB2_EGISFP_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define GB2_EGISFP_MAX_LEN	0x2000

struct gb2_egisfp_xfer {
	__u64 req;		/* user pointer to the request */
	__u64 rsp;		/* user pointer to the response buffer */
	__u32 req_len;		/* 1..GB2_EGISFP_MAX_LEN */
	__u32 rsp_len;		/* 1..GB2_EGISFP_MAX_LEN */
};

#define GB2_EGISFP_IOC_XFER	_IOW('E', 0x01, struct gb2_egisfp_xfer)
#define GB2_EGISFP_IOC_RELOAD	_IO('E', 0x02)

#endif
