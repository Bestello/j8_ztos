// SPDX-License-Identifier: BSD-2-Clause
// Minimal native aarch64 identify test for Samsung dualfp (ET516) over /dev/tee0 + /dev/esfp0.
#include <errno.h>
#include <fcntl.h>
#include <linux/tee.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct egis_ioc32 { uint32_t tx, rx, len, speed_hz; uint16_t delay_us; uint8_t bits, cs_change, opcode, pad[3]; };
#define EGIS_IOC _IOW('k', 0, struct egis_ioc32)

enum {
	FP_SENSOR_RESET = 0x04,
	FP_POWER_CONTROL = 0x05,
	FP_SET_SPI_CLOCK = 0x06,
	FP_DISABLE_SPI_CLOCK = 0x10,
	FP_SET_SENSOR_TYPE = 0x14,
	INT_TRIGGER_INIT = 0xa4,
	INT_TRIGGER_CLOSE = 0xa5,
};

static volatile sig_atomic_t stop_req;
static void on_sig(int s) { (void)s; stop_req = 1; }

static int fp_op(int fd, uint8_t op, uint32_t len, uint32_t spd, uint8_t pad0)
{
	struct egis_ioc32 m = { .opcode = op, .len = len, .speed_hz = spd };
	m.pad[0] = pad0;
	return ioctl(fd, EGIS_IOC, &m);
}

static void *shm_alloc(int fd, size_t sz, uint32_t *id)
{
	struct tee_ioctl_shm_alloc_data a = { .size = sz };
	int sfd = ioctl(fd, TEE_IOC_SHM_ALLOC, &a);
	if (sfd < 0)
		return NULL;
	void *p = mmap(NULL, a.size, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
	close(sfd);
	if (p == MAP_FAILED)
		return NULL;
	memset(p, 0, a.size);
	*id = a.id;
	return p;
}

static int ta_invoke(int fd, uint32_t sid, const void *req, size_t rlen, void *rsp, size_t slen)
{
	uint32_t rid = 0, oid = 0;
	void *rm = shm_alloc(fd, rlen, &rid);
	void *om = shm_alloc(fd, slen, &oid);
	if (!rm || !om) {
		if (rm) munmap(rm, rlen);
		if (om) munmap(om, slen);
		return -ENOMEM;
	}
	memcpy(rm, req, rlen);
	uint64_t buf[(sizeof(struct tee_ioctl_invoke_arg) + 2 * sizeof(struct tee_ioctl_param) + 7) / 8] = {};
	struct tee_ioctl_invoke_arg *a = (void *)buf;
	a->session = sid;
	a->num_params = 2;
	a->params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT;
	a->params[0].b = rlen;
	a->params[0].c = rid;
	a->params[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_OUTPUT;
	a->params[1].b = slen;
	a->params[1].c = oid;
	struct tee_ioctl_buf_data bd = { .buf_ptr = (uintptr_t)buf, .buf_len = sizeof(buf) };
	int rc = ioctl(fd, TEE_IOC_INVOKE, &bd) ? -errno : (a->ret ? -EIO : 0);
	if (!rc)
		memcpy(rsp, om, slen);
	munmap(rm, rlen);
	munmap(om, slen);
	return rc;
}

static int ta_type_check(int fd, uint32_t sid, uint32_t in_t, uint32_t *out_t)
{
	uint32_t req[16] = { 0x10, in_t }, rsp[16] = {};
	int rc = ta_invoke(fd, sid, req, 64, rsp, 64);
	*out_t = rsp[1];
	return rc ? rc : (int)rsp[0];
}

static int ta_prepare_loop(int fd, uint32_t sid, int fp)
{
	uint8_t *req = calloc(1, 0xa040), *rsp = calloc(1, 0xa040);
	if (!req || !rsp) { free(req); free(rsp); return -ENOMEM; }
	uint32_t op = 0x24;
	int rc = 0;
	for (int step = 0; step < 12; step++) {
		memset(req, 0, 0xa040);
		memset(rsp, 0, 0xa040);
		((uint32_t *)req)[0] = 0x01;
		((uint32_t *)req)[2] = op;
		rc = ta_invoke(fd, sid, req, 0xa040, rsp, 0xa040);
		uint32_t out_op = ((uint32_t *)rsp)[0], err = ((uint32_t *)rsp)[1];
		uint32_t st = ((uint32_t *)rsp)[2], out_len = *(uint32_t *)(rsp + 0xa00c);
		printf("Prepare step %d: in_op=%#x -> rc=%d out_op=%#x err=%#x status=%#x len=%u\n",
		       step, op, rc, out_op, err, st, out_len);
		if (rc || err || out_op == 0)
			break;
		if (out_op == 0x08) {
			fp_op(fp, FP_SENSOR_RESET, 0, 0, 0);
			usleep(20000);
		} else if (out_op == 0x09 || out_op == 0x3e) {
			/* libbauthtzcommon.so BAuth_Control_OP (0x3bd4..0x3c14) skips 0x53/0x54 ("skip") and returns 0. */
		} else if (out_op == 0x3f) {
			op = 0x44;
			continue;
		}
		op = out_op;
	}
	free(req);
	free(rsp);
	return rc;
}

int main(int argc, char **argv)
{
	const char *tpath = (argc > 1) ? argv[1] : "/tmp/j8-fp-template.bin";
	int tries = (argc > 2) ? atoi(argv[2]) : 5;
	FILE *tf = fopen(tpath, "rb");
	if (!tf) { perror(tpath); return 1; }
	fseek(tf, 0, SEEK_END);
	long tlen = ftell(tf);
	fseek(tf, 0, SEEK_SET);
	if (tlen <= 0 || tlen > 0x3d400) {
		fprintf(stderr, "Bad template size: %ld\n", tlen);
		fclose(tf);
		return 1;
	}
	uint8_t *tmpl = malloc((size_t)tlen);
	if (!tmpl || fread(tmpl, 1, (size_t)tlen, tf) != (size_t)tlen) {
		perror("read template");
		fclose(tf);
		free(tmpl);
		return 1;
	}
	fclose(tf);
	printf("Loaded template %s (%ld bytes)\n", tpath, tlen);

	int fp = open("/dev/esfp0", O_RDWR);
	if (fp < 0) { perror("open /dev/esfp0"); free(tmpl); return 1; }
	fp_op(fp, FP_POWER_CONTROL, 1, 0, 0);
	fp_op(fp, FP_SET_SPI_CLOCK, 0, 12500000, 0);
	fp_op(fp, FP_SENSOR_RESET, 0, 0, 0);
	usleep(30000);

	int fd = open("/dev/tee0", O_RDWR);
	if (fd < 0) { perror("open /dev/tee0"); free(tmpl); close(fp); return 1; }
	uint32_t nid = 0, sid = 0, t_out = 0;
	void *nm = shm_alloc(fd, 64, &nid);
	strcpy(nm, "dualfp");
	uint64_t sb[(sizeof(struct tee_ioctl_open_session_arg) + sizeof(struct tee_ioctl_param) + 7) / 8] = {};
	struct tee_ioctl_open_session_arg *sa = (void *)sb;
	sa->num_params = 1;
	sa->params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT;
	sa->params[0].b = 7;
	sa->params[0].c = nid;
	struct tee_ioctl_buf_data bd = { .buf_ptr = (uintptr_t)sb, .buf_len = sizeof(sb) };
	if (ioctl(fd, TEE_IOC_OPEN_SESSION, &bd) || sa->ret) {
		fprintf(stderr, "open_session(dualfp) failed\n");
		free(tmpl); close(fd); close(fp);
		return 1;
	}
	sid = sa->session;

	int tc = ta_type_check(fd, sid, 4, &t_out);
	printf("Type_Check(4): status=%d type=%#x\n", tc, t_out);
	if (!tc && t_out)
		fp_op(fp, FP_SET_SENSOR_TYPE, t_out, 0, 0);
	ta_prepare_loop(fd, sid, fp);

	const size_t IREQ_SZ = 0x3d9c0, IRSP_SZ = 0x1c0;
	const size_t DREQ_SZ = 0x40, DRSP_SZ = 0x474c0;
	const size_t FREQ_SZ = 0x40, FRSP_SZ = 0xa040;
	uint8_t *ireq = calloc(1, IREQ_SZ), *irsp = calloc(1, IRSP_SZ);
	uint8_t *dreq = calloc(1, DREQ_SZ), *drsp = calloc(1, DRSP_SZ);
	uint8_t *freq = calloc(1, FREQ_SZ), *frsp = calloc(1, FRSP_SZ);
	if (!ireq || !irsp || !dreq || !drsp || !freq || !frsp) {
		fprintf(stderr, "oom\n");
		return 1;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	printf("Ready for %d identify attempts — test ENROLLED finger and OTHER finger!\n", tries);
	fflush(stdout);

	for (int i = 0; i < tries && !stop_req; i++) {
		printf("\n--- Attempt %d/%d: TAP sensor ---\n", i + 1, tries);
		fflush(stdout);
		int init_err = 0;
		for (int t = 0; t < 40 && !stop_req; t++) {
			memset(ireq, 0, IREQ_SZ);
			memset(irsp, 0, IRSP_SZ);
			((uint32_t *)ireq)[0] = 0x05;
			((uint32_t *)ireq)[2] = 1;
			memcpy(ireq + 0x0c, "user1", 5);
			memcpy(ireq + 0x10c, tmpl, (size_t)tlen);
			*(uint32_t *)(ireq + 0x3d50c) = (uint32_t)tlen;
			int rc = ta_invoke(fd, sid, ireq, IREQ_SZ, irsp, IRSP_SZ);
			uint32_t *iw = (uint32_t *)irsp;
			printf("Identify_Init[%d]: rc=%d out_op=%#x err=%#x status=%#x rsp3=%#x\n",
			       t, rc, iw[0], iw[1], iw[2], iw[3]);
			if (rc || iw[1]) {
				init_err = rc ? rc : (int)iw[1];
				break;
			}
			if (iw[0] == 0)
				break;
			usleep(iw[0] == 0x07 ? 100000 : 60000);
		}
		if (init_err)
			break;

		int idle = 0, op6_cnt = 0;
		for (int s = 0; s < 500 && !stop_req; s++) {
			memset(dreq, 0, DREQ_SZ);
			memset(drsp, 0, DRSP_SZ);
			((uint32_t *)dreq)[0] = 0x06;
			((uint32_t *)dreq)[2] = 1;
			int rc = ta_invoke(fd, sid, dreq, DREQ_SZ, drsp, DRSP_SZ);
			uint32_t *dw = (uint32_t *)drsp;
			uint32_t upd_len = *(uint32_t *)(drsp + 0x3d438);
			int is_idle = (!rc && !dw[1] && upd_len == 0 &&
				       ((dw[0] == 0x04 && dw[2] == 0xffffffffu) ||
					(dw[0] == 0x33 && dw[2] == 0)));
			if (is_idle) {
				op6_cnt = 0;
				if (++idle % 5 == 0) { putchar('.'); fflush(stdout); }
			} else if (!rc && !dw[1] && dw[0] == 0x06 && upd_len == 0) {
				if (idle) { putchar('\n'); idle = 0; }
				if (op6_cnt == 0) {
					printf("  [#%3d] waiting for finger removal (out_op=0x6)...\n", s);
					fflush(stdout);
				} else if (op6_cnt % 10 == 0) {
					putchar('6');
					fflush(stdout);
				}
				if (++op6_cnt >= 200) {
					printf("\n  (still out_op=0x6 after 200 polls; aborting attempt)\n");
					break;
				}
			} else {
				if (idle || op6_cnt) { putchar('\n'); idle = 0; op6_cnt = 0; }
				printf("  [#%3d] rc=%d out_op=%#x err=%#x rsp[2..6]=%#x %#x %#x %#x %#x upd_len=%u\n",
				       s, rc, dw[0], dw[1], dw[2], dw[3], dw[4], dw[5], dw[6], upd_len);
				fflush(stdout);
			}
			if (rc || dw[1]) {
				printf(">>> RESULT: NO MATCH / ERR (rc=%d err=%#x rsp[3]=%#x)\n",
				       rc, dw[1], dw[3]);
				break;
			}
			if (dw[0] == 0) {
				uint32_t hat_flag = *(uint32_t *)(drsp + 0x47485);
				printf(">>> RESULT: MATCH! (rsp[2..5]=%#x %#x %#x %#x upd_len=%u hat_flag=%u)\n",
				       dw[2], dw[3], dw[4], dw[5], upd_len, hat_flag);
				break;
			}
			if (dw[0] == 0x04) {
				fp_op(fp, INT_TRIGGER_INIT, 0, 0, 1);
				struct pollfd pfd = { .fd = fp, .events = POLLIN };
				int pr = poll(&pfd, 1, 200);
				fp_op(fp, INT_TRIGGER_CLOSE, 0, 0, 0);
				if (pr > 0) { printf("\n  [#%3d] drdy IRQ fired!\n", s); fflush(stdout); }
			} else {
				usleep(dw[0] == 0x07 ? 100000 : 60000);
			}
		}

		for (int t = 0; t < 40 && !stop_req; t++) {
			memset(freq, 0, FREQ_SZ);
			memset(frsp, 0, FRSP_SZ);
			((uint32_t *)freq)[0] = 0x07;
			((uint32_t *)freq)[2] = 1;
			int frc = ta_invoke(fd, sid, freq, FREQ_SZ, frsp, FRSP_SZ);
			uint32_t *fw = (uint32_t *)frsp;
			if (frc || fw[1] || fw[0] == 0)
				break;
			usleep(fw[0] == 0x07 ? 100000 : 60000);
		}
		usleep(200000);
	}

	free(ireq); free(irsp); free(dreq); free(drsp); free(freq); free(frsp); free(tmpl);
	struct tee_ioctl_close_session_arg cs = { .session = sid };
	ioctl(fd, TEE_IOC_CLOSE_SESSION, &cs);
	close(fd);
	fp_op(fp, FP_DISABLE_SPI_CLOCK, 0, 0, 0);
	fp_op(fp, FP_POWER_CONTROL, 0, 0, 0);
	close(fp);
	return 0;
}
