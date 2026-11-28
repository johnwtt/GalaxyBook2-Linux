/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _QSEE_LISTENER_H
#define _QSEE_LISTENER_H

#include <linux/types.h>
#include <linux/ioctl.h>

struct ql_recv {
	__u32 func;	/* listener id: 10 (FS) or 28672 (GPFS) */
	__u32 id;	/* request identifier, echo in ql_send */
	__u32 len;	/* in: buffer size; out: bytes copied */
	__u32 pad;
	__u64 buf;	/* user pointer to request/reply buffer */
};

struct ql_send {
	__u32 id;
	__u32 len;
	__s32 status;	/* 0 = success, nonzero = listener failure */
	__u32 pad;
	__u64 buf;
};

struct ql_reload {
	__u32 app_id;	/* out: id assigned by QSEE */
	__u32 pad;
};

#define QL_IOC_RECV	_IOWR('q', 0x11, struct ql_recv)
#define QL_IOC_SEND	_IOW('q', 0x12, struct ql_send)
#define QL_IOC_RELOAD	_IOWR('q', 0x13, struct ql_reload)

#endif
