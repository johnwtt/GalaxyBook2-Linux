// SPDX-License-Identifier: BSD-2-Clause
/*
 * Minimal QSEE listener supplicant for the Galaxy Book2 Egis TA.
 * Relays listener requests from /dev/qsee_listener to the FS and GPFS
 * handlers taken from wrobelda/qsee-supplicant (BSD-2-Clause).
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "qsee_protocol.h"
#include "qsee_supplicant.h"
#include "qsee_listener.h"

int rpmb_router_dispatch(void *buf, size_t len);

#define DEV "/dev/qsee_listener"
#define DEFAULT_STATE "/var/lib/qsee-supplicant/egis"

static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

int main(int argc, char **argv)
{
	const char *state = argc > 1 ? argv[1] : DEFAULT_STATE;
	struct qs_store store;
	uint8_t *buf;
	int fd, ret = 1;

	if (qs_store_open(&store, state, 0600, 0700)) {
		perror("store");
		return 1;
	}

	buf = malloc(QS_GPFS_BUFFER_SIZE);
	if (!buf) {
		perror("malloc");
		qs_store_close(&store);
		return 1;
	}

	fd = open(DEV, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(DEV);
		free(buf);
		qs_store_close(&store);
		return 1;
	}

	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);

	while (!stop) {
		struct ql_recv recv = {
			.len = QS_GPFS_BUFFER_SIZE,
			.buf = (uintptr_t)buf,
		};
		struct ql_send send = { 0 };

		if (ioctl(fd, QL_IOC_RECV, &recv)) {
			if (errno == EINTR)
				continue;
			perror("recv");
			break;
		}
		if (recv.len > QS_GPFS_BUFFER_SIZE) {
			fprintf(stderr, "oversized request %u\n", recv.len);
			break;
		}

		switch (recv.func) {
		case QS_GPFS_SERVICE_ID: {
			uint32_t op = *(uint32_t *)buf;
			fprintf(stderr, "GPFS op=%u name=%s off=%d len=%u backup=%u\n",
				op, (char *)buf + 4, *(int32_t *)(buf + 260),
				*(uint32_t *)(buf + 264), *(uint32_t *)(buf + 268));
			qs_gpfs_dispatch(&store, buf, recv.len);
			fprintf(stderr, "GPFS op=%u -> err=%d count=%u [%02x %02x %02x %02x %02x %02x %02x %02x]\n", op,
				*(int32_t *)(buf + 4), *(uint32_t *)(buf + 8),
				buf[0],buf[1],buf[2],buf[3],buf[4],buf[5],buf[6],buf[7]);
			break;
		}
		case QS_FS_SERVICE_ID: {
			uint32_t op = *(uint32_t *)buf;
			fprintf(stderr, "FS op=0x%x path=%s\n", op, (char *)buf + 4);
			qs_fs_dispatch(&store, buf, recv.len);
			fprintf(stderr, "FS op=0x%x -> result=%d\n", op,
				*(int32_t *)(buf + 4));
			break;
		}
		case 8192:
			if (rpmb_router_dispatch(buf, recv.len))
				send.status = -EIO;
			break;
		default:
			fprintf(stderr, "unhandled listener %u\n", recv.func);
			send.status = -ENOSYS;
			break;
		}

		send.id = recv.id;
		send.len = recv.len;
		send.buf = (uintptr_t)buf;
		if (ioctl(fd, QL_IOC_SEND, &send)) {
			if (errno == ESTALE)
				continue;
			perror("send");
			break;
		}
	}
	ret = 0;
	close(fd);
	free(buf);
	qs_store_close(&store);
	return ret;
}
