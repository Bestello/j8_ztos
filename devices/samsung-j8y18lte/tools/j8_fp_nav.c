// SPDX-License-Identifier: BSD-2-Clause
// ET516 navigation (swipe) + touch-to-wake probe for Samsung dualfp on ztOS.
// Uses Control_OP 0x34 (StartNavigation), 0x35 (DoNavigation), 0x36 (EndNavigation)
// with rlen=0xfa140, slen=0xfa040. Wakes screen via /run/user/1000/ztmetro.ctl and
// optionally injects a synthetic uinput swipe-down to pull the Action Center shade.
#include <errno.h>
#include <fcntl.h>
#include <linux/tee.h>
#include <linux/uinput.h>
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

enum {
	OP_NAV_START = 0x34,
	OP_NAV_DO    = 0x35,
	OP_NAV_END   = 0x36,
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
	void *rm = shm_alloc(fd, rlen, &rid), *om = shm_alloc(fd, slen, &oid);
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

static int ta_control_op(int fd, uint32_t sid, uint32_t opcode, uint32_t in_len,
			 uint8_t *req, uint8_t *rsp,
			 uint32_t *out_op, uint32_t *err, uint32_t *st, uint32_t *out_len)
{
	const size_t RLEN = 0xfa140, SLEN = 0xfa040;
	memset(req, 0, RLEN);
	memset(rsp, 0, SLEN);
	((uint32_t *)req)[0] = 0x0c;
	((uint32_t *)req)[2] = opcode;
	*(uint32_t *)(req + 0xfa10c) = in_len;
	int rc = ta_invoke(fd, sid, req, RLEN, rsp, SLEN);
	uint32_t *rw = (uint32_t *)rsp;
	if (out_op)  *out_op  = rw[0];
	if (err)     *err     = rw[1];
	if (st)      *st      = rw[2];
	if (out_len) *out_len = *(uint32_t *)(rsp + 0xfa00c);
	return rc;
}

static int ta_prepare(int fd, uint32_t sid, int fp)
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
		uint32_t oo = ((uint32_t *)rsp)[0], er = ((uint32_t *)rsp)[1];
		uint32_t st = ((uint32_t *)rsp)[2], ol = *(uint32_t *)(rsp + 0xa00c);
		printf("Prepare step %d: in=%#x -> rc=%d out=%#x err=%#x st=%#x len=%u\n",
		       step, op, rc, oo, er, st, ol);
		if (rc || er || oo == 0)
			break;
		if (oo == 0x08) {
			fp_op(fp, FP_SENSOR_RESET, 0, 0, 0);
			usleep(20000);
		} else if (oo == 0x09 || oo == 0x3e) {
			/* libbauthtzcommon.so BAuth_Control_OP (0x3bd4..0x3c14) skips 0x53/0x54 ("skip") and returns 0. */
		} else if (oo == 0x3f) {
			op = 0x44;
			continue;
		}
		op = oo;
	}
	free(req);
	free(rsp);
	return rc;
}

static void wake_screen(void)
{
	int fd = open("/run/user/1000/ztmetro.ctl", O_WRONLY | O_NONBLOCK);
	if (fd < 0)
		return;
	(void)!write(fd, "screen on\n", 10);
	close(fd);
}

static int uinput_touch_init(void)
{
	int ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
	if (ufd < 0) {
		perror("open /dev/uinput");
		return -1;
	}
	ioctl(ufd, UI_SET_EVBIT, EV_KEY);
	ioctl(ufd, UI_SET_KEYBIT, BTN_TOUCH);
	ioctl(ufd, UI_SET_EVBIT, EV_ABS);
	ioctl(ufd, UI_SET_ABSBIT, ABS_MT_SLOT);
	ioctl(ufd, UI_SET_ABSBIT, ABS_MT_TRACKING_ID);
	ioctl(ufd, UI_SET_ABSBIT, ABS_MT_POSITION_X);
	ioctl(ufd, UI_SET_ABSBIT, ABS_MT_POSITION_Y);
	ioctl(ufd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);

	struct uinput_setup us = { .id = { .bustype = BUS_VIRTUAL, .vendor = 0x1c7a, .product = 0x0516 } };
	strcpy(us.name, "j8-fp-gesture");
	ioctl(ufd, UI_DEV_SETUP, &us);

	struct uinput_abs_setup ax = { .code = ABS_MT_POSITION_X, .absinfo = { .maximum = 719 } };
	struct uinput_abs_setup ay = { .code = ABS_MT_POSITION_Y, .absinfo = { .maximum = 1479 } };
	struct uinput_abs_setup as = { .code = ABS_MT_SLOT, .absinfo = { .maximum = 1 } };
	struct uinput_abs_setup at = { .code = ABS_MT_TRACKING_ID, .absinfo = { .maximum = 65535 } };
	ioctl(ufd, UI_ABS_SETUP, &ax);
	ioctl(ufd, UI_ABS_SETUP, &ay);
	ioctl(ufd, UI_ABS_SETUP, &as);
	ioctl(ufd, UI_ABS_SETUP, &at);
	if (ioctl(ufd, UI_DEV_CREATE) < 0) {
		perror("UI_DEV_CREATE");
		close(ufd);
		return -1;
	}
	usleep(150000);
	return ufd;
}

static void emit(int ufd, uint16_t type, uint16_t code, int32_t val)
{
	struct input_event ev = { .type = type, .code = code, .value = val };
	(void)!write(ufd, &ev, sizeof(ev));
}

static void inject_swipe(int ufd, int y0, int y1)
{
	if (ufd < 0)
		return;
	static int tid = 1;
	const int steps = 8;
	emit(ufd, EV_ABS, ABS_MT_SLOT, 0);
	emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, tid++);
	emit(ufd, EV_ABS, ABS_MT_POSITION_X, 360);
	emit(ufd, EV_ABS, ABS_MT_POSITION_Y, y0);
	emit(ufd, EV_KEY, BTN_TOUCH, 1);
	emit(ufd, EV_SYN, SYN_REPORT, 0);
	for (int i = 1; i <= steps; i++) {
		usleep(16000);
		emit(ufd, EV_ABS, ABS_MT_POSITION_Y, y0 + (y1 - y0) * i / steps);
		emit(ufd, EV_SYN, SYN_REPORT, 0);
	}
	usleep(16000);
	emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, -1);
	emit(ufd, EV_KEY, BTN_TOUCH, 0);
	emit(ufd, EV_SYN, SYN_REPORT, 0);
}

int main(int argc, char **argv)
{
	int probe_only = 0, do_wake = 0, swipe_op = 0x38, close_op = 0x37, nav_mask = 0x3c;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--probe")) probe_only = 1;
		else if (!strcmp(argv[i], "--wake")) do_wake = 1;
		else if (!strcmp(argv[i], "--swipe-op") && i + 1 < argc)
			swipe_op = (int)strtol(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--close-op") && i + 1 < argc)
			close_op = (int)strtol(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--mask") && i + 1 < argc)
			nav_mask = (int)strtol(argv[++i], NULL, 0);
	}

	uint8_t *creq = calloc(1, 0xfa140), *crsp = calloc(1, 0xfa040);
	if (!creq || !crsp) { free(creq); free(crsp); return 1; }

	int fp = open("/dev/esfp0", O_RDWR);
	if (fp < 0) { perror("open /dev/esfp0"); free(creq); free(crsp); return 1; }
	fp_op(fp, FP_POWER_CONTROL, 1, 0, 0);
	fp_op(fp, FP_SET_SPI_CLOCK, 0, 12500000, 0);
	fp_op(fp, FP_SENSOR_RESET, 0, 0, 0);
	usleep(30000);

	int fd = open("/dev/tee0", O_RDWR);
	if (fd < 0) { perror("open /dev/tee0"); close(fp); free(creq); free(crsp); return 1; }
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

	uint32_t treq[16] = { 0x10, 4 }, trsp[16] = {};
	ta_invoke(fd, sid, treq, 64, trsp, 64);
	t_out = trsp[1];
	printf("Type_Check(4): status=%u type=%#x\n", trsp[0], t_out);
	if (!trsp[0] && t_out)
		fp_op(fp, FP_SET_SENSOR_TYPE, t_out, 0, 0);
	ta_prepare(fd, sid, fp);

	int ufd = (swipe_op >= 0 || close_op >= 0) ? uinput_touch_init() : -1;
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	uint32_t oo = 0, er = 0, st = 0, ol = 0;
	int rc = ta_control_op(fd, sid, OP_NAV_START, (uint32_t)nav_mask, creq, crsp, &oo, &er, &st, &ol);
	printf("NavStart(mask=%#x): rc=%d out_op=%#x err=%#x st=%#x out_len=%u\n",
	       nav_mask, rc, oo, er, st, ol);
	fflush(stdout);

	if (rc || er)
		goto out;

	if (probe_only) {
		rc = ta_control_op(fd, sid, OP_NAV_DO, 0, creq, crsp, &oo, &er, &st, &ol);
		printf("NavDo[probe]: rc=%d out_op=%#x err=%#x st=%#x out_len=%u\n", rc, oo, er, st, ol);
		goto nav_end;
	}

	printf("Navigation active — swipe down to open shade, up to close (Ctrl+C to stop)...\n");
	if (do_wake)
		printf("  [wake enabled] drdy/gesture will send 'screen on' to ztmetro.ctl\n");
	if (ufd >= 0)
		printf("  [shade enabled] open=%#x close=%#x\n", swipe_op, close_op);
	fflush(stdout);

	for (int iter = 0; !stop_req; iter++) {
		rc = ta_control_op(fd, sid, OP_NAV_DO, 0, creq, crsp, &oo, &er, &st, &ol);
		if (rc || er) {
			printf("[#%d] NavDo err: rc=%d out_op=%#x err=%#x st=%#x out_len=%u\n",
			       iter, rc, oo, er, st, ol);
			fflush(stdout);
			if (er == 0x26 || er == 0x33)
				break;
			usleep(100000);
			continue;
		}
		if (oo == 0x37 || oo == 0x38 || oo == 0x3b || oo == 0x3c) {
			printf(">>> NAV EVENT [#%d]: out_op=%#x st=%#x out_len=%u\n", iter, oo, st, ol);
			fflush(stdout);
			if (do_wake)
				wake_screen();
			if (swipe_op >= 0 && (int)oo == swipe_op) {
				printf("    -> opening notification shade\n");
				fflush(stdout);
				inject_swipe(ufd, 6, 760);
			} else if (close_op >= 0 && (int)oo == close_op) {
				printf("    -> closing notification shade\n");
				fflush(stdout);
				inject_swipe(ufd, 1384, 1000);
			}
			usleep(100000);
		} else if (oo == 0x04) {
			fp_op(fp, INT_TRIGGER_INIT, 0, 0, 1);
			struct pollfd pfd = { .fd = fp, .events = POLLIN };
			int pr = poll(&pfd, 1, 500);
			fp_op(fp, INT_TRIGGER_CLOSE, 0, 0, 0);
			if (pr > 0) {
				printf("[#%d] drdy IRQ fired!\n", iter);
				fflush(stdout);
				if (do_wake && iter > 0)
					wake_screen();
			}
		} else if (oo == 0x08) {
			fp_op(fp, FP_SENSOR_RESET, 0, 0, 0);
			usleep(20000);
		} else if (oo == 0x09) {
			/* libbauthtzcommon.so skips 0x53/0x54. */
		} else if (oo == 0x07) {
			usleep(100000);
		} else if (oo != 0) {
			printf("[#%d] NavDo: out_op=%#x st=%#x out_len=%u\n", iter, oo, st, ol);
			fflush(stdout);
			usleep(50000);
		} else {
			usleep(50000);
		}
	}

nav_end:
	rc = ta_control_op(fd, sid, OP_NAV_END, 0, creq, crsp, &oo, &er, &st, &ol);
	printf("NavEnd: rc=%d out_op=%#x err=%#x st=%#x out_len=%u\n", rc, oo, er, st, ol);
out:
	if (ufd >= 0) { ioctl(ufd, UI_DEV_DESTROY); close(ufd); }
	struct tee_ioctl_close_session_arg cs = { .session = sid };
	ioctl(fd, TEE_IOC_CLOSE_SESSION, &cs);
	close(fd);
	fp_op(fp, FP_DISABLE_SPI_CLOCK, 0, 0, 0);
	fp_op(fp, FP_POWER_CONTROL, 0, 0, 0);
	close(fp);
	free(creq);
	free(crsp);
	return 0;
}
