// SPDX-License-Identifier: BSD-2-Clause
// Minimal native aarch64 prototype client for Samsung dualfp (ET516) over /dev/tee0 + /dev/esfp0.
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
	uint32_t op = 0x24; /* common_prepare start opcode */
	int rc = 0;
	for (int step = 0; step < 12; step++) {
		memset(req, 0, 0xa040);
		memset(rsp, 0, 0xa040);
		((uint32_t *)req)[0] = 0x01;
		((uint32_t *)req)[2] = op;
		rc = ta_invoke(fd, sid, req, 0xa040, rsp, 0xa040);
		uint32_t *rw = (uint32_t *)rsp;
		uint32_t out_op = rw[0], err = rw[1], st = rw[2];
		uint32_t out_len = *(uint32_t *)(rsp + 0xa00c);
		printf("Prepare step %d: in_op=%#x -> rc=%d out_op=%#x err=%#x status=%#x len=%u\n",
		       step, op, rc, out_op, err, st, out_len);
		if (out_len > 0) {
			uint32_t nz = 0;
			for (uint32_t i = 0; i < out_len && (0x0c + i) < 0xa040; i++)
				if (rsp[0x0c + i]) nz++;
			printf("  prep data nonzero=%u/%u head=", nz, out_len);
			for (uint32_t i = 0; i < 24 && i < out_len; i++)
				printf("%02x ", rsp[0x0c + i]);
			printf("\n");
		}
		if (rc || err)
			break;
		if (out_op == 0 || out_op == 0x29 || out_op == 0x2a) {
			/* 0 = done, 0x29/0x2a = sensor ready/orient query */
			if (out_op == 0)
				break;
			op = out_op;
			if (step >= 3)
				break;
			continue;
		}
		if (out_op == 0x08) {
			fp_op(fp, FP_SENSOR_RESET, 0, 0, 0);
			usleep(20000);
		} else if (out_op == 0x09 || out_op == 0x3e) {
			/* libbauthtzcommon.so BAuth_Control_OP (0x3bd4..0x3c14) skips 0x53/0x54 ("skip") and returns 0. */
		} else if (out_op == 0x3f) {
			/* load_cbge: no saved calibration file yet */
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
	int do_wait = (argc > 1 && !strcmp(argv[1], "--wait"));
	int fp = open("/dev/esfp0", O_RDWR);
	if (fp < 0) { perror("open /dev/esfp0"); return 1; }
	fp_op(fp, FP_POWER_CONTROL, 1, 0, 0);
	fp_op(fp, FP_SET_SPI_CLOCK, 0, 12500000, 0);
	fp_op(fp, FP_SENSOR_RESET, 0, 0, 0);
	usleep(30000);

	int fd = open("/dev/tee0", O_RDWR);
	if (fd < 0) { perror("open /dev/tee0"); return 1; }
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
		return 1;
	}
	sid = sa->session;

	int tc = ta_type_check(fd, sid, 4, &t_out);
	printf("Type_Check(4): status=%d type=%#x\n", tc, t_out);
	if (!tc && t_out)
		fp_op(fp, FP_SET_SENSOR_TYPE, t_out, 0, 0);

	ta_prepare_loop(fd, sid, fp);

	/* Match FPBAuthService::enroll() loop: Enroll_Init -> Enroll_Do (until out_op==0) -> Enroll_Final per capture. */
	uint8_t ereq[0x180] = {}, ersp[0x40] = {};
	uint8_t dreq[0x40] = {}, *drsp = calloc(1, 0x47440);
	uint8_t freq[0x40] = {}, *frsp = calloc(1, 0xa040);
	if (!drsp || !frsp) { free(drsp); free(frsp); return 1; }
	int got_data = 0, captures = 0, last_pct = -1, stuck_count = 0, rc = 0;
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	printf("Starting Enroll loop (Init -> Do -> Final per capture). TAP, HOLD, LIFT, REPEAT...\n");
	fflush(stdout);

	for (int cap = 0; cap < 60 && !stop_req; cap++) {
		int init_err = 0;
		for (int t = 0; t < 40 && !stop_req; t++) {
			memset(ereq, 0, sizeof(ereq));
			memset(ersp, 0, sizeof(ersp));
			((uint32_t *)ereq)[0] = 0x02;
			((uint32_t *)ereq)[2] = 1; /* flag */
			memcpy(ereq + 0x0c, "user1", 5);
			*(uint32_t *)(ereq + 0x10c) = 1; /* bio_index (1..4) */
			*(uint32_t *)(ereq + 0x110) = 1;
			rc = ta_invoke(fd, sid, ereq, sizeof(ereq), ersp, sizeof(ersp));
			uint32_t *ew = (uint32_t *)ersp;
			if (rc || ew[1]) {
				printf("[cap %2d] Enroll_Init: rc=%d out_op=%#x err=%#x status=%#x\n",
				       cap + 1, rc, ew[0], ew[1], ew[2]);
				init_err = rc ? rc : (int)ew[1];
				break;
			}
			if (ew[0] == 0) {
				if (cap == 0)
					printf("[cap %2d] Enroll_Init: OK\n", cap + 1);
				break;
			}
			if (ew[0] == 0x07) {
				usleep(100000);
			} else {
				printf("[cap %2d] Enroll_Init retry: out_op=%#x status=%#x\n",
				       cap + 1, ew[0], ew[2]);
				usleep(60000);
			}
		}
		if (init_err)
			break;

		int idle_cycles = 0, done_cap = 0, pct = last_pct < 0 ? 0 : last_pct, r5 = 0, r6 = 0;
		int soft_err = 0;
		for (int s = 0; s < 500 && !stop_req; s++) {
			memset(dreq, 0, sizeof(dreq));
			memset(drsp, 0, 0x47440);
			((uint32_t *)dreq)[0] = 0x03;
			((uint32_t *)dreq)[2] = 0x01; /* FPBAuthService always passes flag=1 */
			rc = ta_invoke(fd, sid, dreq, sizeof(dreq), drsp, 0x47440);
			uint32_t *dw = (uint32_t *)drsp;
			uint32_t out_len = *(uint32_t *)(drsp + 0x3d41c);
			int is_idle = (!rc && !dw[1] && out_len == 0 &&
				       ((dw[0] == 0x04 && dw[2] == 0xffffffffu) ||
					(dw[0] == 0x33 && dw[2] == 0)));
			if (is_idle) {
				idle_cycles++;
				if (idle_cycles % 5 == 0) { putchar('.'); fflush(stdout); }
			} else {
				if (idle_cycles) { putchar('\n'); idle_cycles = 0; }
				printf("  [#%3d] rc=%d out_op=%#x err=%#x rsp[2..6]=%#x %#x %#x %#x %#x out_len=%u\n",
				       s, rc, dw[0], dw[1], dw[2], dw[3], dw[4], dw[5], dw[6], out_len);
				fflush(stdout);
			}
			if (rc)
				break;
			if (dw[1]) {
				/* 0x27 = partial/bad quality tap; retry capture after Enroll_Final */
				if (dw[1] == 0x27) {
					printf("  (bad quality / partial tap — lift & try again)\n");
					soft_err = 1;
				}
				break;
			}
			if (out_len > 0) {
				got_data++;
				printf("  *** TEMPLATE DATA %u bytes! head: ", out_len);
				for (uint32_t j = 0; j < 24 && j < out_len; j++)
					printf("%02x ", drsp[0x1c + j]);
				printf("\n");
				FILE *tf = fopen("/tmp/j8-fp-template.bin", "wb");
				if (tf) {
					fwrite(drsp + 0x1c, 1, out_len, tf);
					fclose(tf);
					printf("  *** Saved to /tmp/j8-fp-template.bin\n");
				}
				fflush(stdout);
			}
			if (dw[0] == 0) {
				pct = (int)dw[4];
				r5 = (int)dw[5];
				r6 = (int)dw[6];
				done_cap = 1;
				break;
			}
			if (dw[0] == 0x04 && do_wait) {
				fp_op(fp, INT_TRIGGER_INIT, 0, 0, 1);
				struct pollfd pfd = { .fd = fp, .events = POLLIN };
				int pr = poll(&pfd, 1, 200);
				fp_op(fp, INT_TRIGGER_CLOSE, 0, 0, 0);
				if (pr > 0) {
					printf("\n  [#%3d] drdy IRQ fired!\n", s);
					fflush(stdout);
				}
			} else if (dw[0] == 0x07) {
				usleep(100000);
			} else {
				usleep(60000);
			}
		}

		if (done_cap) {
			captures++;
			printf(">>> CAPTURE #%d: progress=%d%% (r5=%d r6=%d) — %s\n",
			       captures, pct, r5, r6,
			       pct >= 100 ? "DONE!" : "lift & tap again");
			fflush(stdout);
		}

		/* Loop Enroll_Final until out_op == 0 so next Enroll_Init starts clean. */
		for (int t = 0; t < 40 && !stop_req; t++) {
			memset(freq, 0, sizeof(freq));
			memset(frsp, 0, 0xa040);
			((uint32_t *)freq)[0] = 0x04;
			((uint32_t *)freq)[2] = 1;
			int frc = ta_invoke(fd, sid, freq, sizeof(freq), frsp, 0xa040);
			uint32_t *fw = (uint32_t *)frsp;
			uint32_t flen = *(uint32_t *)(frsp + 0xa00c);
			if (frc || fw[1] || flen || pct >= 100)
				printf("[cap %2d] Enroll_Final: rc=%d out_op=%#x err=%#x status=%#x len=%u\n",
				       cap + 1, frc, fw[0], fw[1], fw[2], flen);
			if (flen > 0) {
				FILE *ff = fopen("/tmp/j8-fp-final.bin", "wb");
				if (ff) {
					fwrite(frsp + 0x0c, 1, flen, ff);
					fclose(ff);
					printf("  *** Saved Enroll_Final data (%u B) to /tmp/j8-fp-final.bin\n", flen);
				}
			}
			if (frc || fw[1] || fw[0] == 0)
				break;
			if (fw[0] == 0x07) {
				usleep(100000);
			} else {
				printf("[cap %2d] Enroll_Final retry: out_op=%#x status=%#x\n",
				       cap + 1, fw[0], fw[2]);
				usleep(60000);
			}
		}
		fflush(stdout);
		if (rc || pct >= 100 || (!done_cap && !soft_err))
			break;
		if (done_cap) {
			if (pct == last_pct) {
				if (++stuck_count >= 10) {
					printf("  Stopping: progress stuck at %d%% for %d consecutive captures.\n",
					       pct, stuck_count);
					break;
				}
			} else {
				stuck_count = 0;
				last_pct = pct;
			}
		}
		usleep(150000);
	}
	printf("\nEnroll finished (captures=%d got_data=%d).\n", captures, got_data);
	free(drsp);
	free(frsp);

	struct tee_ioctl_close_session_arg cs = { .session = sid };
	ioctl(fd, TEE_IOC_CLOSE_SESSION, &cs);
	close(fd);
	fp_op(fp, FP_DISABLE_SPI_CLOCK, 0, 0, 0);
	fp_op(fp, FP_POWER_CONTROL, 0, 0, 0);
	close(fp);
	return 0;
}