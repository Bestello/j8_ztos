// Minimal static aarch64 PID 1 rescue init: mounts configfs, binds USB ACM
// serial (ttyGS0) on 7000000.usb, and exposes a tiny root shell over USB.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static void log_con(const char *msg)
{
	int fd = open("/dev/tty0", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)!write(fd, msg, strlen(msg));
		close(fd);
	}
	fd = open("/dev/kmsg", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		dprintf(fd, "<6>usbsh: %s", msg);
		close(fd);
	}
}

static int write_str(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	ssize_t n = write(fd, val, strlen(val));
	int err = errno;
	close(fd);
	errno = err;
	return n < 0 ? -1 : 0;
}

static int setup_usb_acm(char *udc_out, size_t udc_sz)
{
	const char *g = "/sys/kernel/config/usb_gadget/usbsh";
	char path[256];

	mkdir("/sys/kernel/config/usb_gadget", 0755);
	mkdir(g, 0755);
	snprintf(path, sizeof(path), "%s/strings/0x409", g);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/configs/c.1", g);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/configs/c.1/strings/0x409", g);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/functions/acm.GS0", g);
	mkdir(path, 0755);

	write_str("/sys/kernel/config/usb_gadget/usbsh/idVendor", "0x1d6b\n");
	write_str("/sys/kernel/config/usb_gadget/usbsh/idProduct", "0x0104\n");
	write_str("/sys/kernel/config/usb_gadget/usbsh/strings/0x409/manufacturer", "j8_ztos\n");
	write_str("/sys/kernel/config/usb_gadget/usbsh/strings/0x409/product", "J8 USB Rescue Shell\n");
	write_str("/sys/kernel/config/usb_gadget/usbsh/strings/0x409/serialnumber", "j8y18lte\n");
	write_str("/sys/kernel/config/usb_gadget/usbsh/configs/c.1/strings/0x409/configuration", "acm\n");
	if (symlink("/sys/kernel/config/usb_gadget/usbsh/functions/acm.GS0",
		    "/sys/kernel/config/usb_gadget/usbsh/configs/c.1/acm.GS0") != 0 &&
	    errno != EEXIST)
		return -1;

	udc_out[0] = '\0';
	for (int tries = 0; tries < 20 && !udc_out[0]; tries++) {
		if (access("/sys/class/udc/7000000.usb", F_OK) == 0) {
			snprintf(udc_out, udc_sz, "7000000.usb");
			break;
		}
		DIR *d = opendir("/sys/class/udc");
		if (d) {
			struct dirent *e;
			while ((e = readdir(d))) {
				if (e->d_name[0] != '.') {
					snprintf(udc_out, udc_sz, "%s", e->d_name);
					break;
				}
			}
			closedir(d);
		}
		if (!udc_out[0])
			usleep(200000);
	}
	if (!udc_out[0])
		return -1;

	char buf[300];
	snprintf(buf, sizeof(buf), "%s\n", udc_out);
	return write_str("/sys/kernel/config/usb_gadget/usbsh/UDC", buf);
}

static void cmd_dmesg(FILE *out)
{
	int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		fprintf(out, "open /dev/kmsg: %s\r\n", strerror(errno));
		return;
	}
	char buf[4096];
	for (;;) {
		ssize_t n = read(fd, buf, sizeof(buf) - 1);
		if (n <= 0)
			break;
		buf[n] = '\0';
		char *p = strchr(buf, ';');
		p = p ? p + 1 : buf;
		fprintf(out, "%s", p);
		if (n > 0 && buf[n - 1] != '\n')
			fprintf(out, "\r\n");
	}
	close(fd);
}

static void cmd_ls(FILE *out, const char *dir)
{
	DIR *d = opendir(dir);
	if (!d) {
		fprintf(out, "opendir %s: %s\r\n", dir, strerror(errno));
		return;
	}
	struct dirent *e;
	while ((e = readdir(d)))
		fprintf(out, "%s\r\n", e->d_name);
	closedir(d);
}

static void cmd_cat(FILE *out, const char *path)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		fprintf(out, "open %s: %s\r\n", path, strerror(errno));
		return;
	}
	char buf[4096];
	ssize_t n;
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		fwrite(buf, 1, (size_t)n, out);
	close(fd);
}

static void cmd_chroot(int tty_fd, FILE *out, int argc, char **argv)
{
	if (argc < 2) {
		fprintf(out, "usage: chroot <dir> [cmd...]\r\n");
		return;
	}
	pid_t pid = fork();
	if (pid < 0) {
		fprintf(out, "fork: %s\r\n", strerror(errno));
		return;
	}
	if (pid == 0) {
		setsid();
		dup2(tty_fd, 0);
		dup2(tty_fd, 1);
		dup2(tty_fd, 2);
		if (chroot(argv[1]) != 0 || chdir("/") != 0) {
			perror("chroot");
			_exit(127);
		}
		char *def_argv[] = { "/bin/bash", NULL };
		char **cargv = argc > 2 ? &argv[2] : def_argv;
		char *envp[] = {
			"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
			"HOME=/root",
			"TERM=vt100",
			NULL
		};
		execve(cargv[0], cargv, envp);
		perror("execve");
		_exit(127);
	}
	int st = 0;
	waitpid(pid, &st, 0);
	fprintf(out, "\r\n[exit %d]\r\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

static void run_shell(int fd, const char *udc)
{
	struct termios t;
	if (tcgetattr(fd, &t) == 0) {
		t.c_lflag |= ICANON | ECHO;
		t.c_iflag |= ICRNL;
		t.c_oflag |= OPOST | ONLCR;
		tcsetattr(fd, TCSANOW, &t);
	}
	FILE *in = fdopen(dup(fd), "r");
	FILE *out = fdopen(dup(fd), "w");
	if (!in || !out) {
		if (in) fclose(in);
		if (out) fclose(out);
		return;
	}
	setvbuf(out, NULL, _IONBF, 0);
	fprintf(out, "\r\n=== J8 USB Rescue Shell (UDC=%s) ===\r\n", udc);
	fprintf(out, "Commands: dmesg, ls, cat, write, mount, umount, mkdir, chroot, sync, reboot, poweroff, help\r\n");

	char line[1024];
	for (;;) {
		fprintf(out, "j8# ");
		if (!fgets(line, sizeof(line), in))
			break;
		size_t len = strlen(line);
		while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
			line[--len] = '\0';
		if (!len)
			continue;

		char *argv[16];
		int argc = 0;
		char *save = NULL;
		for (char *tok = strtok_r(line, " \t", &save);
		     tok && argc < 15;
		     tok = strtok_r(NULL, " \t", &save))
			argv[argc++] = tok;
		argv[argc] = NULL;

		const char *c = argv[0];
		if (!strcmp(c, "help")) {
			fprintf(out, "dmesg | ls [dir] | cat <f> | write <f> <val> | mkdir <d>\r\n");
			fprintf(out, "mount <dev> <dir> <fs> [ro|rw] | umount <dir> | chroot <dir> [cmd...]\r\n");
			fprintf(out, "sync | reboot | poweroff\r\n");
		} else if (!strcmp(c, "dmesg")) {
			cmd_dmesg(out);
		} else if (!strcmp(c, "ls")) {
			cmd_ls(out, argc > 1 ? argv[1] : "/");
		} else if (!strcmp(c, "cat") && argc > 1) {
			cmd_cat(out, argv[1]);
		} else if (!strcmp(c, "write") && argc > 2) {
			int wfd = open(argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0644);
			if (wfd < 0) {
				fprintf(out, "write: %s\r\n", strerror(errno));
			} else {
				if (write(wfd, argv[2], strlen(argv[2])) < 0)
					fprintf(out, "write: %s\r\n", strerror(errno));
				close(wfd);
			}
		} else if (!strcmp(c, "mkdir") && argc > 1) {
			if (mkdir(argv[1], 0755) != 0)
				fprintf(out, "mkdir: %s\r\n", strerror(errno));
		} else if (!strcmp(c, "mount") && argc > 3) {
			unsigned long flags = (argc > 4 && !strcmp(argv[4], "ro")) ? MS_RDONLY : 0;
			mkdir(argv[2], 0755);
			if (mount(argv[1], argv[2], argv[3], flags, NULL) != 0)
				fprintf(out, "mount: %s\r\n", strerror(errno));
		} else if (!strcmp(c, "umount") && argc > 1) {
			if (umount(argv[1]) != 0)
				fprintf(out, "umount: %s\r\n", strerror(errno));
		} else if (!strcmp(c, "chroot")) {
			cmd_chroot(fd, out, argc, argv);
		} else if (!strcmp(c, "sync")) {
			sync();
		} else if (!strcmp(c, "reboot")) {
			fprintf(out, "rebooting...\r\n");
			sync();
			reboot(RB_AUTOBOOT);
		} else if (!strcmp(c, "poweroff")) {
			fprintf(out, "powering off...\r\n");
			sync();
			reboot(RB_POWER_OFF);
		} else {
			fprintf(out, "unknown or missing args: %s (try help)\r\n", c);
		}
	}
	fclose(in);
	fclose(out);
}

int main(void)
{
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mkdir("/dev/pts", 0755);
	mount("devpts", "/dev/pts", "devpts", 0, NULL);
	mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);
	mkdir("/mnt", 0755);
	mkdir("/sd", 0755);

	log_con("\n[usbsh] init started (bare kernel + USB ACM only)\n");

	char udc[256];
	if (setup_usb_acm(udc, sizeof(udc)) != 0) {
		char msg[320];
		snprintf(msg, sizeof(msg), "[usbsh] ERROR binding UDC '%s': %s\n",
			 udc[0] ? udc : "(none)", strerror(errno));
		log_con(msg);
		for (;;)
			sleep(60);
	}

	char msg[320];
	snprintf(msg, sizeof(msg), "[usbsh] USB ACM ready on UDC=%s (/dev/ttyGS0)\n", udc);
	log_con(msg);

	for (;;) {
		int fd = open("/dev/ttyGS0", O_RDWR);
		if (fd < 0) {
			usleep(200000);
			continue;
		}
		run_shell(fd, udc);
		close(fd);
		usleep(200000);
	}
}
