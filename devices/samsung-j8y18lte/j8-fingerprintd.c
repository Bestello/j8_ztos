// SPDX-License-Identifier: BSD-2-Clause
// j8-fingerprintd: single daemon for Galaxy J8 (SM-J810G, ET516 + dualfp).
// Supervises qsee-supplicant + qsee-app-loader dualfp, runs Nav (swipe down/up
// shade + touch-to-wake) when screen is On, Identify (with adaptive template
// persistence) when screen is Off or forced via /run/j8-fp/mode, and yields
// cleanly in "pause" mode for enrollment.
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
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SUPP_BIN    "/usr/local/sbin/qsee-supplicant"
#define LOADER_BIN  "/usr/local/sbin/qsee-app-loader"
#define QSEE_STATE  "/run/qsee-state"
#define RUN_DIR     "/run/j8-fp"
#define MODE_PATH   RUN_DIR "/mode"
#define CTL_PATH    RUN_DIR "/ctl"
#define STATUS_PATH RUN_DIR "/status"
#define TMPL_PATH   "/var/lib/j8-fp/template.bin"
#define NAV_PATH    "/var/lib/j8-fp/nav"
#define ZTMETRO_CTL "/run/user/1000/ztmetro.ctl"
#define LOCKED_PATH "/run/user/1000/ztmetro.locked"
#define DPMS_PATH   "/sys/class/drm/card0-DSI-1/dpms"
#define ZTOS_UID    1000
#define ZTOS_GID    1000

#define NAV_OPEN_OP  0x38 /* swipe down */
#define NAV_CLOSE_OP 0x37 /* swipe up */
#define NAV_MASK     0x3c

#define TMPL_MAX 0x3d400
#define RLEN_CTRL 0xfa140
#define SLEN_CTRL 0xfa040

struct egis_ioc32 {
	uint32_t tx, rx, len, speed_hz;
	uint16_t delay_us;
	uint8_t bits, cs_change, opcode, pad[3];
};
#define EGIS_IOC _IOW('k', 0, struct egis_ioc32)

enum {
	FP_SENSOR_RESET      = 0x04,
	FP_POWER_CONTROL     = 0x05,
	FP_SET_SPI_CLOCK     = 0x06,
	FP_DISABLE_SPI_CLOCK = 0x10,
	FP_SET_SENSOR_TYPE   = 0x14,
	INT_TRIGGER_INIT     = 0xa4,
	INT_TRIGGER_CLOSE    = 0xa5,
};

enum mode { M_NONE, M_NAV, M_IDENTIFY, M_PAUSE, M_IDLE, M_ENROLL };

struct shm_buf {
	void *ptr;
	size_t len;
	uint32_t id;
};

static volatile sig_atomic_t stop_req;
static pid_t supp_pid = -1, load_pid = -1;
static struct shm_buf ctrl_in, ctrl_out;
static struct shm_buf id_ireq, id_irsp, id_dreq, id_drsp, id_freq, id_frsp;
static char last_event[128] = "none";
static char enroll_state[24] = "idle";
static int enroll_pct;
static int nav_enabled = 1;
static int enrolled_flag;
static int ctl_fd = -1;
static char ctl_buf[256];
static size_t ctl_len;
static int enroll_req, cancel_req, delete_req;
static time_t active_until;

static void bump_active(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	active_until = ts.tv_sec + 2;
}

static int is_active(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec <= active_until;
}

static void on_sig(int s) { (void)s; stop_req = 1; }

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int valid_tmpl(const uint8_t *buf, size_t len)
{
	return buf && len > 0x74 && len <= TMPL_MAX && (size_t)be32(buf) + 0x74 == len;
}

static int fp_op(int fd, uint8_t op, uint32_t len, uint32_t spd, uint8_t pad0)
{
	struct egis_ioc32 m = { .opcode = op, .len = len, .speed_hz = spd };
	m.pad[0] = pad0;
	return ioctl(fd, EGIS_IOC, &m);
}

static void write_status(const char *mode_str)
{
	char tmp[] = STATUS_PATH ".tmp", msg[384];
	int n = snprintf(msg, sizeof(msg),
			 "mode=%s\nenrolled=%d\nenroll_state=%s\nenroll_pct=%d\nnav=%d\nlast_event=%s\n",
			 mode_str, enrolled_flag, enroll_state, enroll_pct, nav_enabled, last_event);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || n <= 0) {
		if (fd >= 0) close(fd);
		return;
	}
	(void)!write(fd, msg, (size_t)n);
	close(fd);
	rename(tmp, STATUS_PATH);
}

static void ctl_tell(const char *msg)
{
	int fd = open(ZTMETRO_CTL, O_WRONLY | O_NONBLOCK);
	if (fd < 0)
		return;
	(void)!write(fd, msg, strlen(msg));
	close(fd);
}

static void wake_screen(void)
{
	ctl_tell("screen on\n");
}

static void wake_and_unlock(void)
{
	ctl_tell("screen on\nunlock\n");
}

static void load_nav_pref(void)
{
	char b[8] = {};
	int fd = open(NAV_PATH, O_RDONLY);
	if (fd < 0) {
		nav_enabled = 1;
		return;
	}
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n > 0)
		nav_enabled = (b[0] != '0');
}

static void save_nav_pref(int on)
{
	nav_enabled = on ? 1 : 0;
	int fd = open(NAV_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return;
	(void)!write(fd, nav_enabled ? "1\n" : "0\n", 2);
	close(fd);
}

static void ctl_init(void)
{
	/* shortcut: 0600 ztos matches ztmetro.ctl so ztsettings can talk without a root broker */
	if (mkfifo(CTL_PATH, 0600) != 0 && errno != EEXIST) {
		perror("mkfifo " CTL_PATH);
		return;
	}
	(void)!chown(CTL_PATH, ZTOS_UID, ZTOS_GID);
	chmod(CTL_PATH, 0600);
	ctl_fd = open(CTL_PATH, O_RDWR | O_NONBLOCK | O_CLOEXEC);
}

static void ctl_handle_line(const char *line)
{
	if (!strcmp(line, "enroll")) {
		enroll_req = 1;
		cancel_req = 0;
	} else if (!strcmp(line, "cancel")) {
		cancel_req = 1;
		enroll_req = 0;
	} else if (!strcmp(line, "delete")) {
		delete_req = 1;
		cancel_req = 1;
		enroll_req = 0;
	} else if (!strcmp(line, "nav on")) {
		save_nav_pref(1);
		printf("j8-fingerprintd: nav enabled\n");
		fflush(stdout);
	} else if (!strcmp(line, "nav off")) {
		save_nav_pref(0);
		printf("j8-fingerprintd: nav disabled\n");
		fflush(stdout);
	}
}

static void drain_ctl(void)
{
	if (ctl_fd < 0)
		return;
	ssize_t n;
	while ((n = read(ctl_fd, ctl_buf + ctl_len, sizeof(ctl_buf) - 1 - ctl_len)) > 0) {
		ctl_len += (size_t)n;
		ctl_buf[ctl_len] = 0;
		char *start = ctl_buf, *nl;
		while ((nl = strchr(start, '\n')) != NULL) {
			*nl = 0;
			if (*start)
				ctl_handle_line(start);
			start = nl + 1;
		}
		ctl_len = strlen(start);
		memmove(ctl_buf, start, ctl_len + 1);
		if (ctl_len == sizeof(ctl_buf) - 1)
			ctl_len = 0;
	}
}

static int screen_is_on(void)
{
	char b[16] = {};
	int fd = open(DPMS_PATH, O_RDONLY);
	if (fd < 0)
		return 1;
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	return n <= 0 || strncmp(b, "Off", 3) != 0;
}

static int is_locked(void)
{
	char b[8] = {};
	int fd = open(LOCKED_PATH, O_RDONLY);
	if (fd < 0)
		return 0;
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 && b[0] == '1';
}

static enum mode idle_or_nav(void)
{
	return nav_enabled ? M_NAV : M_IDLE;
}

static enum mode desired_mode(size_t tmpl_len)
{
	char b[32] = {};
	int fd = open(MODE_PATH, O_RDONLY);
	if (fd >= 0) {
		ssize_t n = read(fd, b, sizeof(b) - 1);
		close(fd);
		if (n > 0) {
			if (!strncmp(b, "pause", 5))    return M_PAUSE;
			if (!strncmp(b, "nav", 3))      return M_NAV;
			if (!strncmp(b, "identify", 8)) return tmpl_len ? M_IDENTIFY : idle_or_nav();
		}
	}
	/* auto: identify whenever screen is Off or lock screen is up (if enrolled) */
	if (tmpl_len && (!screen_is_on() || is_locked()))
		return M_IDENTIFY;
	return idle_or_nav();
}

static pid_t spawn_helper(const char *path, char *const argv[])
{
	pid_t p = fork();
	if (p == 0) {
		prctl(PR_SET_PDEATHSIG, SIGTERM);
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			dup2(devnull, 0);
			dup2(devnull, 1);
			dup2(devnull, 2);
			if (devnull > 2) close(devnull);
		}
		execv(path, argv);
		_exit(127);
	}
	return p;
}

static void kill_child(pid_t *p)
{
	if (*p <= 0)
		return;
	kill(*p, SIGTERM);
	for (int i = 0; i < 20; i++) {
		if (waitpid(*p, NULL, WNOHANG) > 0) {
			*p = -1;
			return;
		}
		usleep(50000);
	}
	kill(*p, SIGKILL);
	waitpid(*p, NULL, 0);
	*p = -1;
}

static int children_alive(void)
{
	if (supp_pid > 0 && waitpid(supp_pid, NULL, WNOHANG) != 0) {
		supp_pid = -1;
		return 0;
	}
	if (load_pid > 0 && waitpid(load_pid, NULL, WNOHANG) != 0) {
		load_pid = -1;
		return 0;
	}
	return supp_pid > 0 && load_pid > 0;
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

static void shm_free(struct shm_buf *b)
{
	if (b->ptr) {
		munmap(b->ptr, b->len);
		b->ptr = NULL;
		b->len = 0;
		b->id = 0;
	}
}

static int shm_create(int fd, size_t sz, struct shm_buf *b)
{
	struct tee_ioctl_shm_alloc_data a = { .size = sz };
	int sfd = ioctl(fd, TEE_IOC_SHM_ALLOC, &a);
	if (sfd < 0)
		return -1;
	void *p = mmap(NULL, a.size, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
	close(sfd);
	if (p == MAP_FAILED)
		return -1;
	memset(p, 0, a.size);
	b->ptr = p;
	b->len = a.size;
	b->id = a.id;
	return 0;
}

static int ta_invoke_shm(int fd, uint32_t sid, const struct shm_buf *in, size_t rlen,
			 const struct shm_buf *out, size_t slen)
{
	uint64_t buf[(sizeof(struct tee_ioctl_invoke_arg) + 2 * sizeof(struct tee_ioctl_param) + 7) / 8] = {};
	struct tee_ioctl_invoke_arg *a = (void *)buf;
	a->session = sid;
	a->num_params = 2;
	a->params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT;
	a->params[0].b = rlen;
	a->params[0].c = in->id;
	a->params[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_OUTPUT;
	a->params[1].b = slen;
	a->params[1].c = out->id;
	struct tee_ioctl_buf_data bd = { .buf_ptr = (uintptr_t)buf, .buf_len = sizeof(buf) };
	return ioctl(fd, TEE_IOC_INVOKE, &bd) ? -errno : (a->ret ? -EIO : 0);
}

static int ta_ctrl(int fd, uint32_t sid, uint32_t op, uint32_t in_len,
		   uint32_t *out_op, uint32_t *err, uint32_t *st, uint32_t *out_len)
{
	uint8_t *creq = ctrl_in.ptr, *crsp = ctrl_out.ptr;
	/* Reuse persistent SHM; zero only the headers instead of 2 MB per poll. */
	memset(creq, 0, 0x10c + (in_len <= 0x100 ? in_len : 0x100));
	memset(crsp, 0, 0x10);
	*(uint32_t *)(crsp + 0xfa00c) = 0;
	((uint32_t *)creq)[0] = 0x0c;
	((uint32_t *)creq)[2] = op;
	*(uint32_t *)(creq + 0xfa10c) = in_len;
	int rc = ta_invoke_shm(fd, sid, &ctrl_in, RLEN_CTRL, &ctrl_out, SLEN_CTRL);
	uint32_t *rw = (uint32_t *)crsp;
	if (out_op)  *out_op  = rw[0];
	if (err)     *err     = rw[1];
	if (st)      *st      = rw[2];
	if (out_len) *out_len = *(uint32_t *)(crsp + 0xfa00c);
	return rc;
}

static int ta_prepare(int fd, uint32_t sid, int fp)
{
	uint8_t *req = calloc(1, 0xa040), *rsp = calloc(1, 0xa040);
	if (!req || !rsp) { free(req); free(rsp); return -ENOMEM; }
	uint32_t op = 0x24;
	int rc = 0;
	for (int s = 0; s < 12; s++) {
		memset(req, 0, 0xa040);
		memset(rsp, 0, 0xa040);
		((uint32_t *)req)[0] = 0x01;
		((uint32_t *)req)[2] = op;
		rc = ta_invoke(fd, sid, req, 0xa040, rsp, 0xa040);
		uint32_t oo = ((uint32_t *)rsp)[0], er = ((uint32_t *)rsp)[1];
		if (rc || er || oo == 0)
			break;
		if (oo == 0x08) {
			fp_op(fp, FP_SENSOR_RESET, 0, 0, 0);
			usleep(20000);
		} else if (oo == 0x09 || oo == 0x3e) {
			/* libbauthtzcommon.so skips 0x53/0x54 without calling dualfp. */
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

static int uinput_touch_init(void)
{
	int ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
	if (ufd < 0)
		return -1;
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

static int load_template(uint8_t *tmpl, size_t *tlen, struct timespec *mtime)
{
	struct stat st;
	if (stat(TMPL_PATH, &st) != 0) {
		*tlen = 0;
		enrolled_flag = 0;
		return 0;
	}
	if (*tlen == (size_t)st.st_size &&
	    mtime->tv_sec == st.st_mtim.tv_sec &&
	    mtime->tv_nsec == st.st_mtim.tv_nsec)
		return 0;
	if (st.st_size <= 0x74 || st.st_size > TMPL_MAX) {
		fprintf(stderr, "j8-fingerprintd: ignoring bad template size %ld\n", (long)st.st_size);
		*tlen = 0;
		enrolled_flag = 0;
		return -1;
	}
	int fd = open(TMPL_PATH, O_RDONLY);
	if (fd < 0)
		return -1;
	ssize_t n = read(fd, tmpl, (size_t)st.st_size);
	close(fd);
	if (n != st.st_size || !valid_tmpl(tmpl, (size_t)n)) {
		fprintf(stderr, "j8-fingerprintd: invalid template header/len (%zd)\n", n);
		*tlen = 0;
		enrolled_flag = 0;
		return -1;
	}
	*tlen = (size_t)n;
	enrolled_flag = 1;
	*mtime = st.st_mtim;
	printf("j8-fingerprintd: loaded template (%zu bytes)\n", *tlen);
	fflush(stdout);
	return 1;
}

static void save_template(uint8_t *tmpl, size_t *tlen, struct timespec *mtime,
			  const uint8_t *upd, uint32_t ulen)
{
	if (!valid_tmpl(upd, ulen)) {
		fprintf(stderr, "j8-fingerprintd: skipping invalid updated template (%u B)\n", ulen);
		return;
	}
	char tmp[] = TMPL_PATH ".tmp";
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		perror("save_template open");
		return;
	}
	size_t off = 0;
	while (off < ulen) {
		ssize_t n = write(fd, upd + off, ulen - off);
		if (n <= 0) { close(fd); unlink(tmp); return; }
		off += (size_t)n;
	}
	if (fsync(fd) != 0 || close(fd) != 0 || rename(tmp, TMPL_PATH) != 0) {
		unlink(tmp);
		return;
	}
	memcpy(tmpl, upd, ulen);
	*tlen = ulen;
	enrolled_flag = 1;
	struct stat st;
	if (stat(TMPL_PATH, &st) == 0)
		*mtime = st.st_mtim;
	printf("j8-fingerprintd: saved updated template (%u bytes)\n", ulen);
	fflush(stdout);
}

static void id_finalize(int tee_fd, uint32_t sid)
{
	uint8_t *freq = id_freq.ptr, *frsp = id_frsp.ptr;
	for (int t = 0; t < 40 && !stop_req; t++) {
		memset(freq, 0, 0x40);
		memset(frsp, 0, 0x20);
		((uint32_t *)freq)[0] = 0x07;
		((uint32_t *)freq)[2] = 1;
		int rc = ta_invoke_shm(tee_fd, sid, &id_freq, 0x40, &id_frsp, 0xa040);
		uint32_t *fw = (uint32_t *)frsp;
		if (rc || fw[1] || fw[0] == 0)
			break;
		usleep(fw[0] == 0x07 ? 100000 : 60000);
	}
}

static int session_up(int *fp_out, int *tee_out, uint32_t *sid_out)
{
	mkdir(QSEE_STATE, 0700);
	char *supp_argv[] = { SUPP_BIN, "--state-dir", QSEE_STATE, NULL };
	char *load_argv[] = { LOADER_BIN, "dualfp", NULL };
	supp_pid = spawn_helper(SUPP_BIN, supp_argv);
	if (supp_pid < 0)
		return -1;
	usleep(800000);
	load_pid = spawn_helper(LOADER_BIN, load_argv);
	if (load_pid < 0) {
		kill_child(&supp_pid);
		return -1;
	}
	usleep(800000);

	int fp = open("/dev/esfp0", O_RDWR);
	if (fp < 0) {
		perror("open /dev/esfp0");
		goto fail;
	}
	fp_op(fp, FP_POWER_CONTROL, 1, 0, 0);
	fp_op(fp, FP_SET_SPI_CLOCK, 0, 12500000, 0);
	fp_op(fp, FP_SENSOR_RESET, 0, 0, 0);
	usleep(30000);

	int tee = open("/dev/tee0", O_RDWR);
	if (tee < 0) {
		perror("open /dev/tee0");
		fp_op(fp, FP_DISABLE_SPI_CLOCK, 0, 0, 0);
		fp_op(fp, FP_POWER_CONTROL, 0, 0, 0);
		close(fp);
		goto fail;
	}

	uint32_t sid = 0;
	int opened = 0;
	for (int i = 0; i < 10 && !stop_req; i++) {
		uint32_t nid = 0;
		void *nm = shm_alloc(tee, 64, &nid);
		if (!nm)
			break;
		strcpy(nm, "dualfp");
		uint64_t sb[(sizeof(struct tee_ioctl_open_session_arg) + sizeof(struct tee_ioctl_param) + 7) / 8] = {};
		struct tee_ioctl_open_session_arg *sa = (void *)sb;
		sa->num_params = 1;
		sa->params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT;
		sa->params[0].b = 7;
		sa->params[0].c = nid;
		struct tee_ioctl_buf_data bd = { .buf_ptr = (uintptr_t)sb, .buf_len = sizeof(sb) };
		if (!ioctl(tee, TEE_IOC_OPEN_SESSION, &bd) && !sa->ret) {
			sid = sa->session;
			opened = 1;
			break;
		}
		usleep(500000);
	}
	if (!opened) {
		fprintf(stderr, "j8-fingerprintd: open_session(dualfp) failed\n");
		close(tee);
		fp_op(fp, FP_DISABLE_SPI_CLOCK, 0, 0, 0);
		fp_op(fp, FP_POWER_CONTROL, 0, 0, 0);
		close(fp);
		goto fail;
	}

	uint32_t treq[16] = { 0x10, 4 }, trsp[16] = {};
	if (ta_invoke(tee, sid, treq, 64, trsp, 64) || trsp[0] || !trsp[1]) {
		fprintf(stderr, "j8-fingerprintd: Type_Check failed (%u %#x)\n", trsp[0], trsp[1]);
		struct tee_ioctl_close_session_arg cs = { .session = sid };
		ioctl(tee, TEE_IOC_CLOSE_SESSION, &cs);
		close(tee);
		fp_op(fp, FP_DISABLE_SPI_CLOCK, 0, 0, 0);
		fp_op(fp, FP_POWER_CONTROL, 0, 0, 0);
		close(fp);
		goto fail;
	}
	if (shm_create(tee, RLEN_CTRL, &ctrl_in) || shm_create(tee, SLEN_CTRL, &ctrl_out) ||
	    shm_create(tee, 0x3d9c0, &id_ireq)   || shm_create(tee, 0x1c0, &id_irsp) ||
	    shm_create(tee, 0x40, &id_dreq)      || shm_create(tee, 0x474c0, &id_drsp) ||
	    shm_create(tee, 0x40, &id_freq)      || shm_create(tee, 0xa040, &id_frsp)) {
		fprintf(stderr, "j8-fingerprintd: shm alloc failed\n");
		shm_free(&ctrl_in);  shm_free(&ctrl_out);
		shm_free(&id_ireq);  shm_free(&id_irsp);
		shm_free(&id_dreq);  shm_free(&id_drsp);
		shm_free(&id_freq);  shm_free(&id_frsp);
		struct tee_ioctl_close_session_arg cs = { .session = sid };
		ioctl(tee, TEE_IOC_CLOSE_SESSION, &cs);
		close(tee);
		fp_op(fp, FP_DISABLE_SPI_CLOCK, 0, 0, 0);
		fp_op(fp, FP_POWER_CONTROL, 0, 0, 0);
		close(fp);
		goto fail;
	}
	fp_op(fp, FP_SET_SENSOR_TYPE, trsp[1], 0, 0);
	ta_prepare(tee, sid, fp);

	*fp_out = fp;
	*tee_out = tee;
	*sid_out = sid;
	printf("j8-fingerprintd: dualfp ready (sensor type %#x)\n", trsp[1]);
	fflush(stdout);
	return 0;

fail:
	kill_child(&load_pid);
	kill_child(&supp_pid);
	return -1;
}

static void session_down(int *fp, int *tee, uint32_t *sid)
{
	shm_free(&ctrl_in);  shm_free(&ctrl_out);
	shm_free(&id_ireq);  shm_free(&id_irsp);
	shm_free(&id_dreq);  shm_free(&id_drsp);
	shm_free(&id_freq);  shm_free(&id_frsp);
	if (*tee >= 0) {
		struct tee_ioctl_close_session_arg cs = { .session = *sid };
		ioctl(*tee, TEE_IOC_CLOSE_SESSION, &cs);
		close(*tee);
		*tee = -1;
		*sid = 0;
	}
	if (*fp >= 0) {
		fp_op(*fp, FP_DISABLE_SPI_CLOCK, 0, 0, 0);
		fp_op(*fp, FP_POWER_CONTROL, 0, 0, 0);
		close(*fp);
		*fp = -1;
	}
	kill_child(&load_pid);
	kill_child(&supp_pid);
}

static int wait_drdy(int fp, enum mode expected, size_t tlen, int check_capture)
{
	/* 500 ms when active/capturing; 1 s idle so first touch never feels stuck. */
	int max_slices = (check_capture || is_active()) ? 1 : 2;
	fp_op(fp, INT_TRIGGER_INIT, 0, 0, 1);
	struct pollfd pfd = { .fd = fp, .events = POLLIN };
	int pr = 0;
	for (int i = 0; i < max_slices && !stop_req; i++) {
		pr = poll(&pfd, 1, 500);
		if (pr != 0)
			break;
		if (!children_alive()) {
			pr = -2;
			break;
		}
		drain_ctl();
		if (enroll_req || delete_req) {
			pr = -3;
			break;
		}
		if (!check_capture && desired_mode(tlen) != expected) {
			pr = -3;
			break;
		}
	}
	fp_op(fp, INT_TRIGGER_CLOSE, 0, 0, 0);
	if (pr > 0)
		bump_active();
	return pr;
}

static int run_identify_once(int fp, int tee, uint32_t sid,
			     uint8_t *tmpl, size_t *tlen, struct timespec *mtime)
{
	uint8_t *ireq = id_ireq.ptr, *irsp = id_irsp.ptr;
	uint8_t *dreq = id_dreq.ptr, *drsp = id_drsp.ptr;
	int ok = 0;
	for (int t = 0; t < 40 && !stop_req; t++) {
		memset(ireq, 0, 0x3d9c0);
		memset(irsp, 0, 0x1c0);
		((uint32_t *)ireq)[0] = 0x05;
		((uint32_t *)ireq)[2] = 1;
		memcpy(ireq + 0x0c, "user1", 5);
		memcpy(ireq + 0x10c, tmpl, *tlen);
		*(uint32_t *)(ireq + 0x3d50c) = (uint32_t)*tlen;
		int rc = ta_invoke_shm(tee, sid, &id_ireq, 0x3d9c0, &id_irsp, 0x1c0);
		uint32_t *iw = (uint32_t *)irsp;
		if (rc || iw[1]) {
			fprintf(stderr, "j8-fingerprintd: Identify_Init err rc=%d err=%#x\n", rc, iw[1]);
			return -1;
		}
		if (iw[0] == 0) { ok = 1; break; }
		usleep(iw[0] == 0x07 ? 100000 : 60000);
	}
	if (!ok)
		return -1;

	int capturing = 0, capture_polls = 0, op6_cnt = 0;
	for (int iter = 0; !stop_req; iter++) {
		drain_ctl();
		if (enroll_req || delete_req)
			break;
		if (!capturing && desired_mode(*tlen) != M_IDENTIFY)
			break;
		if (!children_alive()) {
			id_finalize(tee, sid);
			return -2;
		}
		/* Reuse persistent SHM; clear only header + upd_len slot instead of 292 KB per poll. */
		memset(dreq, 0, 0x40);
		memset(drsp, 0, 0x40);
		*(uint32_t *)(drsp + 0x3d438) = 0;
		((uint32_t *)dreq)[0] = 0x06;
		((uint32_t *)dreq)[2] = 1;
		int rc = ta_invoke_shm(tee, sid, &id_dreq, 0x40, &id_drsp, 0x474c0);
		uint32_t *dw = (uint32_t *)drsp;
		uint32_t upd_len = *(uint32_t *)(drsp + 0x3d438);

		if (rc) {
			fprintf(stderr, "j8-fingerprintd: Identify_Do rc=%d\n", rc);
			id_finalize(tee, sid);
			return -2;
		}
		if (dw[1]) {
			const char *ev = dw[1] == 0x27 ? "retry" : (dw[1] == 0x20 ? "nomatch" : "error");
			snprintf(last_event, sizeof(last_event), "%s err=%#x r3=%#x ts=%ld",
				 ev, dw[1], dw[3], (long)time(NULL));
			write_status("identify");
			printf("j8-fingerprintd: %s (err=%#x r3=%#x)\n", ev, dw[1], dw[3]);
			fflush(stdout);
			if (dw[1] == 0x20 || dw[1] == 0x27)
				wake_screen();
			break;
		}
		if (dw[0] == 0) {
			snprintf(last_event, sizeof(last_event), "match fid=%u upd=%u ts=%ld",
				 dw[5], upd_len, (long)time(NULL));
			write_status("identify");
			wake_and_unlock();
			printf("j8-fingerprintd: MATCH (fid=%u upd=%u)\n", dw[5], upd_len);
			fflush(stdout);
			if (upd_len > 0)
				save_template(tmpl, tlen, mtime, drsp + 0x38, upd_len);
			break;
		}
		if (dw[0] == 0x05) {
			capturing = 1;
			op6_cnt = 0;
		} else if (dw[0] == 0x06) {
			if (++op6_cnt >= 100)
				break;
		}
		if (capturing && ++capture_polls > 60)
			break;

		if (dw[0] == 0x04) {
			int pr = wait_drdy(fp, M_IDENTIFY, *tlen, capturing);
			if (pr == -2) {
				id_finalize(tee, sid);
				return -2;
			}
			if (pr == -3)
				break;
			if (pr > 0 && iter > 0)
				capturing = 1;
		} else {
			usleep(dw[0] == 0x07 ? 100000 : 50000);
		}
	}
	id_finalize(tee, sid);
	return 0;
}

static void run_enroll(int fp, int tee, uint32_t sid,
		       uint8_t *tmpl, size_t *tlen, struct timespec *mtime,
		       uint8_t *dreq, uint8_t *drsp, uint8_t *freq, uint8_t *frsp)
{
	uint8_t ereq[0x180], ersp[0x40];
	int got_data = 0, pct = 0, last_pct = -1, stuck = 0, failed = 0;
	cancel_req = 0;
	enroll_pct = 0;
	snprintf(enroll_state, sizeof(enroll_state), "tap");
	write_status("enroll");
	printf("j8-fingerprintd: enroll started\n");
	fflush(stdout);

	for (int cap = 0; cap < 60 && !stop_req && !cancel_req; cap++) {
		int init_err = 0;
		for (int t = 0; t < 40 && !stop_req && !cancel_req; t++) {
			drain_ctl();
			memset(ereq, 0, sizeof(ereq));
			memset(ersp, 0, sizeof(ersp));
			((uint32_t *)ereq)[0] = 0x02;
			((uint32_t *)ereq)[2] = 1;
			memcpy(ereq + 0x0c, "user1", 5);
			*(uint32_t *)(ereq + 0x10c) = 1; /* bio_index (1..4) */
			*(uint32_t *)(ereq + 0x110) = 1;
			int rc = ta_invoke(tee, sid, ereq, sizeof(ereq), ersp, sizeof(ersp));
			uint32_t *ew = (uint32_t *)ersp;
			if (rc || ew[1]) {
				fprintf(stderr, "j8-fingerprintd: Enroll_Init rc=%d err=%#x\n", rc, ew[1]);
				init_err = 1;
				break;
			}
			if (ew[0] == 0)
				break;
			usleep(ew[0] == 0x07 ? 100000 : 60000);
		}
		if (init_err) { failed = 1; break; }

		int done_cap = 0, soft_err = 0;
		for (int s = 0; s < 500 && !stop_req && !cancel_req; s++) {
			drain_ctl();
			if (cancel_req || !children_alive())
				break;
			memset(dreq, 0, 0x40);
			memset(drsp, 0, 0x47440);
			((uint32_t *)dreq)[0] = 0x03;
			((uint32_t *)dreq)[2] = 1;
			int rc = ta_invoke(tee, sid, dreq, 0x40, drsp, 0x47440);
			uint32_t *dw = (uint32_t *)drsp;
			uint32_t out_len = *(uint32_t *)(drsp + 0x3d41c);
			if (rc) { failed = 1; break; }
			if (dw[1]) {
				if (dw[1] == 0x27) {
					snprintf(enroll_state, sizeof(enroll_state), "retry");
					write_status("enroll");
					soft_err = 1;
				} else {
					fprintf(stderr, "j8-fingerprintd: Enroll_Do err=%#x\n", dw[1]);
					failed = 1;
				}
				break;
			}
			if (out_len > 0) {
				if (valid_tmpl(drsp + 0x1c, out_len)) {
					save_template(tmpl, tlen, mtime, drsp + 0x1c, out_len);
					got_data = 1;
				}
			}
			if (dw[0] == 0) {
				pct = (int)(dw[4] > 100 ? 100 : dw[4]);
				enroll_pct = pct;
				snprintf(enroll_state, sizeof(enroll_state), "%s", pct >= 100 ? "done" : "tap");
				write_status("enroll");
				printf("j8-fingerprintd: enroll progress %d%%\n", pct);
				fflush(stdout);
				done_cap = 1;
				break;
			}
			if (dw[0] == 0x04) {
				fp_op(fp, INT_TRIGGER_INIT, 0, 0, 1);
				struct pollfd pfd = { .fd = fp, .events = POLLIN };
				poll(&pfd, 1, 200);
				fp_op(fp, INT_TRIGGER_CLOSE, 0, 0, 0);
			} else {
				usleep(dw[0] == 0x07 ? 100000 : 60000);
			}
		}

		for (int t = 0; t < 40 && !stop_req; t++) {
			memset(freq, 0, 0x40);
			memset(frsp, 0, 0xa040);
			((uint32_t *)freq)[0] = 0x04;
			((uint32_t *)freq)[2] = 1;
			int frc = ta_invoke(tee, sid, freq, 0x40, frsp, 0xa040);
			uint32_t *fw = (uint32_t *)frsp;
			if (frc || fw[1] || fw[0] == 0)
				break;
			usleep(fw[0] == 0x07 ? 100000 : 60000);
		}
		if (failed || pct >= 100 || (!done_cap && !soft_err))
			break;
		if (done_cap) {
			if (pct == last_pct) {
				if (++stuck >= 10) { failed = 1; break; }
			} else {
				stuck = 0;
				last_pct = pct;
			}
		}
		usleep(150000);
	}

	if (cancel_req) {
		snprintf(enroll_state, sizeof(enroll_state), "canceled");
		snprintf(last_event, sizeof(last_event), "enroll canceled ts=%ld", (long)time(NULL));
	} else if (got_data && !failed) {
		enroll_pct = 100;
		snprintf(enroll_state, sizeof(enroll_state), "done");
		snprintf(last_event, sizeof(last_event), "enrolled ts=%ld", (long)time(NULL));
	} else {
		snprintf(enroll_state, sizeof(enroll_state), "error");
		snprintf(last_event, sizeof(last_event), "enroll error ts=%ld", (long)time(NULL));
	}
	cancel_req = 0;
	printf("j8-fingerprintd: enroll finished (%s, got_data=%d, pct=%d)\n",
	       enroll_state, got_data, enroll_pct);
	fflush(stdout);
}

int main(void)
{
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	mkdir(RUN_DIR, 0755);
	mkdir("/var/lib/j8-fp", 0700);
	load_nav_pref();
	ctl_init();

	uint8_t *dreq = calloc(1, 0x40),      *drsp = calloc(1, 0x474c0);
	uint8_t *freq = calloc(1, 0x40),      *frsp = calloc(1, 0xa040);
	uint8_t *tmpl = calloc(1, TMPL_MAX);
	if (!dreq || !drsp || !freq || !frsp || !tmpl) {
		fprintf(stderr, "j8-fingerprintd: oom\n");
		return 1;
	}

	size_t tlen = 0;
	struct timespec mtime = {};
	load_template(tmpl, &tlen, &mtime);

	int ufd = uinput_touch_init();
	printf("j8-fingerprintd: uinput %s (fd=%d, ctl=%d, nav=%d, enrolled=%d)\n",
	       ufd >= 0 ? "ready" : "FAILED", ufd, ctl_fd, nav_enabled, enrolled_flag);
	fflush(stdout);
	int fp = -1, tee = -1;
	uint32_t sid = 0;
	enum mode cur = M_NONE;
	int nav_iter = 0, ret = 0;

	while (!stop_req) {
		drain_ctl();
		if (delete_req) {
			delete_req = 0;
			unlink(TMPL_PATH);
			tlen = 0;
			enrolled_flag = 0;
			memset(&mtime, 0, sizeof(mtime));
			enroll_pct = 0;
			snprintf(enroll_state, sizeof(enroll_state), "idle");
			snprintf(last_event, sizeof(last_event), "deleted ts=%ld", (long)time(NULL));
			write_status(cur == M_NAV ? "nav" : (cur == M_PAUSE ? "pause" : "idle"));
			printf("j8-fingerprintd: template deleted\n");
			fflush(stdout);
		}
		load_template(tmpl, &tlen, &mtime);
		enum mode want = enroll_req ? M_ENROLL : desired_mode(tlen);

		if (want == M_PAUSE) {
			if (cur == M_NAV && tee >= 0)
				ta_ctrl(tee, sid, 0x36, 0, NULL, NULL, NULL, NULL);
			if (fp >= 0 || tee >= 0 || supp_pid > 0)
				session_down(&fp, &tee, &sid);
			if (cur != M_PAUSE) {
				write_status("pause");
				cur = M_PAUSE;
			}
			usleep(500000);
			continue;
		}

		if (fp < 0 || !children_alive()) {
			session_down(&fp, &tee, &sid);
			cur = M_NONE;
			if (session_up(&fp, &tee, &sid) != 0) {
				ret = 1;
				break;
			}
		}

		if (enroll_req) {
			enroll_req = 0;
			if (cur == M_NAV)
				ta_ctrl(tee, sid, 0x36, 0, NULL, NULL, NULL, NULL);
			run_enroll(fp, tee, sid, tmpl, &tlen, &mtime, dreq, drsp, freq, frsp);
			/* Reset TA cleanly after enroll so nav/identify never hits stale state. */
			session_down(&fp, &tee, &sid);
			cur = M_NONE;
			write_status("idle");
			continue;
		}

		if (want != cur) {
			if (cur == M_NAV)
				ta_ctrl(tee, sid, 0x36, 0, NULL, NULL, NULL, NULL);
			if (want == M_NAV) {
				uint32_t oo = 0, er = 0;
				if (ta_ctrl(tee, sid, 0x34, NAV_MASK, &oo, &er, NULL, NULL) || er) {
					fprintf(stderr, "j8-fingerprintd: NavStart err=%#x\n", er);
					ret = 1;
					break;
				}
				nav_iter = 0;
				bump_active();
				write_status("nav");
			} else if (want == M_IDENTIFY) {
				bump_active();
				write_status("identify");
			} else {
				write_status("idle");
			}
			cur = want;
		}

		if (cur == M_NAV) {
			uint32_t oo = 0, er = 0;
			int rc = ta_ctrl(tee, sid, 0x35, 0, &oo, &er, NULL, NULL);
			if (rc || er) {
				printf("j8-fingerprintd: NavDo rc=%d oo=%#x err=%#x (resetting nav)\n", rc, oo, er);
				fflush(stdout);
				if (rc) {
					ret = 1;
					break;
				}
				if (er == 0x26 || er == 0x33) {
					ta_ctrl(tee, sid, 0x36, 0, NULL, NULL, NULL, NULL);
					fp_op(fp, FP_SENSOR_RESET, 0, 0, 0);
					usleep(20000);
					uint32_t so = 0, se = 0;
					if (ta_ctrl(tee, sid, 0x34, NAV_MASK, &so, &se, NULL, NULL) || se) {
						fprintf(stderr, "j8-fingerprintd: NavStart retry err=%#x\n", se);
						ret = 1;
						break;
					}
					nav_iter = 0;
				}
				usleep(100000);
				continue;
			}
			if (oo == NAV_OPEN_OP) {
				bump_active();
				printf("j8-fingerprintd: swipe down (0x38) -> open shade\n");
				fflush(stdout);
				wake_screen();
				inject_swipe(ufd, 6, 760);
				usleep(20000);
			} else if (oo == NAV_CLOSE_OP) {
				bump_active();
				printf("j8-fingerprintd: swipe up (0x37) -> close shade\n");
				fflush(stdout);
				inject_swipe(ufd, 1384, 1000);
				usleep(20000);
			} else if (oo == 0x04) {
				int pr = wait_drdy(fp, M_NAV, tlen, 0);
				if (pr == -2) {
					ret = 1;
					break;
				}
				if (pr > 0 && nav_iter > 0)
					wake_screen();
			} else if (oo == 0x08) {
				fp_op(fp, FP_SENSOR_RESET, 0, 0, 0);
				usleep(20000);
			} else if (oo == 0x09) {
				/* libbauthtzcommon.so skips 0x53/0x54 without calling dualfp. */
			} else if (oo == 0x07) {
				usleep(100000);
			} else {
				if (oo != 0 && oo != 0x3b) {
					printf("j8-fingerprintd: NavDo oo=%#x\n", oo);
					fflush(stdout);
				}
				usleep(50000);
			}
			nav_iter++;
		} else if (cur == M_IDENTIFY) {
			int irc = run_identify_once(fp, tee, sid, tmpl, &tlen, &mtime);
			if (irc == -2) {
				ret = 1;
				break;
			}
			if (irc < 0)
				usleep(500000);
			else if (!stop_req && desired_mode(tlen) == M_IDENTIFY) {
				/* Keep drdy wake-IRQ armed during the idle gap so s2idle can wake on touch. */
				if (wait_drdy(fp, M_IDENTIFY, tlen, 0) == -2) {
					ret = 1;
					break;
				}
			}
		} else {
			usleep(500000);
		}
	}

	if (cur == M_NAV && tee >= 0)
		ta_ctrl(tee, sid, 0x36, 0, NULL, NULL, NULL, NULL);
	session_down(&fp, &tee, &sid);
	if (ctl_fd >= 0)
		close(ctl_fd);
	if (ufd >= 0) {
		ioctl(ufd, UI_DEV_DESTROY);
		close(ufd);
	}
	write_status("stopped");
	free(dreq); free(drsp); free(freq); free(frsp); free(tmpl);
	return ret;
}
