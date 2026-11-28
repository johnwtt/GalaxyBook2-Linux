// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Minimal UFS RPMB router for the QSEE listener supplicant.
 * Protocol and frame handling derived from Qualcomm minkipc librpmbservice
 * (BSD-3-Clause-Clear) and JEDEC UFS/eMMC RPMB.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/bsg.h>
#include <scsi/sg.h>

#define RPMB_SERVICE_ID 0x2000u
#define RPMB_BLK_SIZE 512u
#define RPMB_READ_WRITE_SIZE 64u
#define RPMB_SECTORS 8192u		/* 4 MiB, conservative */
#define RPMB_DEV_TYPE_UFS 9u

#define TZ_CM_CMD_RPMB_INIT 0x101u
#define TZ_CM_CMD_RPMB_READ 0x102u
#define TZ_CM_CMD_RPMB_WRITE 0x103u
#define TZ_CM_CMD_RPMB_PARTITION 0x104u

#define RPMB_LSTNR_VERSION_1 1u
#define RPMB_LSTNR_VERSION_2 2u

struct tz_sd_device_init_req {
	uint32_t cmd_id;
	uint32_t version;
} __attribute__((packed));

struct tz_sd_device_init_res {
	uint32_t cmd_id;
	uint32_t version;
	int32_t status;
	uint32_t num_sectors;
	uint32_t rel_wr_count;
} __attribute__((packed));

struct tz_sd_device_init_res_v02 {
	uint32_t cmd_id;
	uint32_t version;
	int32_t status;
	uint32_t num_sectors;
	uint32_t rel_wr_count;
	uint32_t dev_type;
	uint32_t r1, r2, r3, r4;
} __attribute__((packed));

struct tz_rpmb_rw_req {
	uint32_t cmd_id;
	uint32_t num_sectors;
	uint32_t req_buff_len;
	uint32_t req_buff_offset;
	uint32_t version;
	uint32_t rel_wr_count;
} __attribute__((packed));

struct tz_rpmb_rw_res {
	uint32_t cmd_id;
	int32_t status;
	uint32_t res_buff_len;
	uint32_t res_buff_offset;
	uint32_t version;
} __attribute__((packed));

struct tz_sd_rpmb_partition_req {
	uint32_t cmd_id;
	uint32_t version;
	uint32_t dev_id;
} __attribute__((packed));

struct tz_sd_rpmb_partition_rsp {
	uint32_t cmd_id;
	uint32_t status;
	uint32_t num_partitions;
	uint32_t rsp_buff_offset;
} __attribute__((packed));

struct rpmb_frame {
	uint8_t stuff[196];
	uint8_t key_mac[32];
	uint8_t data[256];
	uint8_t nonce[16];
	uint8_t write_counter[4];
	uint8_t address[2];
	uint8_t block_count[2];
	uint8_t result[2];
	uint8_t req_resp[2];
};

static int rpmb_fd = -1;
static char rpmb_path[128];

static int find_rpmb_bsg(void)
{
	DIR *d = opendir("/dev/bsg");
	struct dirent *e;
	size_t l;

	if (!d)
		return -errno;
	while ((e = readdir(d))) {
		l = strlen(e->d_name);
		if (l > 6 && !strcmp(e->d_name + l - 6, ":49476")) {
			snprintf(rpmb_path, sizeof(rpmb_path), "/dev/bsg/%s", e->d_name);
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -ENODEV;
}

static int bsg_xfer(const uint8_t *cdb, void *buf, uint32_t len, int from_dev)
{
	struct sg_io_v4 io = { 0 };
	uint8_t sense[96] = { 0 };
	int ret;

	if (rpmb_fd < 0) {
		ret = find_rpmb_bsg();
		if (ret)
			return ret;
		rpmb_fd = open(rpmb_path, O_RDWR | O_SYNC);
		if (rpmb_fd < 0)
			return -errno;
	}
	io.guard = 'Q';
	io.protocol = BSG_PROTOCOL_SCSI;
	io.subprotocol = BSG_SUB_PROTOCOL_SCSI_CMD;
	io.request_len = 12;
	io.request = (uintptr_t)cdb;
	io.response = (uintptr_t)sense;
	io.max_response_len = sizeof(sense);
	if (from_dev) {
		io.din_xfer_len = len;
		io.din_xferp = (uintptr_t)buf;
	} else {
		io.dout_xfer_len = len;
		io.dout_xferp = (uintptr_t)buf;
	}
	ret = ioctl(rpmb_fd, SG_IO, &io);
	if (ret || io.info)
		return -EIO;
	return 0;
}

/* SECURITY PROTOCOL OUT/IN, JEDEC UFS RPMB, region 0, protocol id 1. */
static int sec_out(const void *buf, uint32_t len)
{
	uint8_t cdb[12] = { 0xB5, 0xEC, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0 };

	cdb[6] = len >> 24; cdb[7] = len >> 16; cdb[8] = len >> 8; cdb[9] = len;
	return bsg_xfer(cdb, (void *)buf, len, 0);
}

static int sec_in(void *buf, uint32_t len)
{
	uint8_t cdb[12] = { 0xA2, 0xEC, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0 };

	cdb[6] = len >> 24; cdb[7] = len >> 16; cdb[8] = len >> 8; cdb[9] = len;
	return bsg_xfer(cdb, buf, len, 1);
}

static int rpmb_read_frames(const uint8_t *req, uint32_t frames, uint8_t *rsp)
{
	uint32_t off = 0;

	while (frames) {
		uint32_t n = frames > RPMB_READ_WRITE_SIZE ? RPMB_READ_WRITE_SIZE : frames;
		int ret;

		ret = sec_out(req + off, RPMB_BLK_SIZE);
		if (ret)
			return ret;
		ret = sec_in(rsp + off, n * RPMB_BLK_SIZE);
		if (ret)
			return ret;
		off += n * RPMB_BLK_SIZE;
		frames -= n;
	}
	return 0;
}

static int rpmb_write_frames(const uint8_t *req, uint32_t frames, uint8_t *rsp)
{
	static const struct rpmb_frame result_read = {
		.req_resp = { 0x00, 0x05 },
	};
	uint32_t off = 0;

	while (frames) {
		uint32_t n = frames > RPMB_READ_WRITE_SIZE ? RPMB_READ_WRITE_SIZE : frames;
		int ret;

		ret = sec_out(req + off, n * RPMB_BLK_SIZE);
		if (ret)
			return ret;
		ret = sec_out(&result_read, RPMB_BLK_SIZE);
		if (ret)
			return ret;
		ret = sec_in(rsp, RPMB_BLK_SIZE);
		if (ret)
			return ret;
		off += n * RPMB_BLK_SIZE;
		frames -= n;
	}
	return 0;
}

static int handle_init(void *buf, size_t len)
{
	struct tz_sd_device_init_req *req = buf;
	struct tz_sd_device_init_res r1 = { 0 };
	struct tz_sd_device_init_res_v02 r2 = { 0 };

	(void)len;
	memset(buf, 0, 64);
	if (req->version == RPMB_LSTNR_VERSION_1) {
		r1.cmd_id = req->cmd_id;
		r1.version = 1;
		r1.status = 0;
		r1.num_sectors = RPMB_SECTORS;
		r1.rel_wr_count = RPMB_READ_WRITE_SIZE;
		memcpy(buf, &r1, sizeof(r1));
	} else {
		r2.cmd_id = req->cmd_id;
		r2.version = 2;
		r2.status = 0;
		r2.num_sectors = RPMB_SECTORS;
		r2.rel_wr_count = RPMB_READ_WRITE_SIZE;
		r2.dev_type = RPMB_DEV_TYPE_UFS;
		memcpy(buf, &r2, sizeof(r2));
		fprintf(stderr, "RPMB init v2 size=%u rel=%u\n", r2.num_sectors, r2.rel_wr_count);
	}
	return 0;
}

static int handle_rw(void *buf, size_t len, int write)
{
	struct tz_rpmb_rw_req *req = buf;
	struct tz_rpmb_rw_res *rsp = buf;
	uint8_t *frames = (uint8_t *)buf + req->req_buff_offset;
	uint8_t *out = (uint8_t *)buf + sizeof(*rsp);
	uint32_t out_len = req->num_sectors * RPMB_BLK_SIZE;
	int ret;

	if (req->req_buff_offset + req->req_buff_len > len ||
	    sizeof(*rsp) + out_len > len)
		return -EINVAL;

	ret = write ? rpmb_write_frames(frames, req->num_sectors, out)
		    : rpmb_read_frames(frames, req->num_sectors, out);
	if (!ret && out_len >= 512) {
		uint16_t req_resp = (out[510] << 8) | out[511];
		uint16_t result = (out[508] << 8) | out[509];
		fprintf(stderr, "RPMB %s frames=%u req_resp=0x%04x result=0x%04x\n",
			write ? "write" : "read", req->num_sectors, req_resp, result);
	} else if (ret) {
		fprintf(stderr, "RPMB %s failed: %d\n", write ? "write" : "read", ret);
	}
	rsp->cmd_id = req->cmd_id;
	rsp->status = ret;
	rsp->res_buff_len = ret ? 0 : (write ? RPMB_BLK_SIZE : out_len);
	rsp->res_buff_offset = sizeof(*rsp);
	rsp->version = req->version;
	return 0;
}

int rpmb_router_dispatch(void *buf, size_t len)
{
	uint32_t cmd = *(uint32_t *)buf;

	fprintf(stderr, "RPMB cmd=0x%x len=%zu\n", cmd, len);
	if (len < 20040)
		return -EINVAL;
	switch (cmd) {
	case TZ_CM_CMD_RPMB_INIT:
		return handle_init(buf, len);
	case TZ_CM_CMD_RPMB_READ:
		return handle_rw(buf, len, 0);
	case TZ_CM_CMD_RPMB_WRITE:
		return handle_rw(buf, len, 1);
	case TZ_CM_CMD_RPMB_PARTITION: {
		struct tz_sd_rpmb_partition_req *q = buf;
		struct tz_sd_rpmb_partition_rsp *p = buf;
		p->cmd_id = q->cmd_id;
		p->status = -1;
		p->num_partitions = 0;
		p->rsp_buff_offset = sizeof(*p);
		return 0;
	}
	default:
		fprintf(stderr, "RPMB unknown cmd 0x%x\n", cmd);
		return -EINVAL;
	}
}
