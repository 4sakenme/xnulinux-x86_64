// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal static /init for the QEMU/KVM M1.1 + M1.2 smoke tests.
 * Mounts proc/sysfs, loads fki.ko, tests xnu.ko mode=1 and mode=2,
 * dumps kernel dmesg lines prefixed with fki:/xnu:/darwin, unloads cleanly,
 * and powers off QEMU.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <termios.h>
#include <unistd.h>

static int insmod_file(const char *path, const char *params)
{
	int fd = open(path, O_RDONLY);
	int r;

	if (fd < 0) {
		printf("open(%s) failed: %s\n", path, strerror(errno));
		return -1;
	}
	r = (int)syscall(SYS_finit_module, fd, params, 0);
	if (r < 0)
		printf("finit_module(%s, \"%s\") failed: %s\n", path, params, strerror(errno));
	close(fd);
	return r;
}

static int rmmod_name(const char *name)
{
	int r = (int)syscall(SYS_delete_module, name, 0);

	if (r < 0)
		printf("delete_module(%s) failed: %s\n", name, strerror(errno));
	return r;
}

static void dump_dmesg(void)
{
	static char buf[512 * 1024];
	int n = klogctl(3 /* SYSLOG_ACTION_READ_ALL */, buf, sizeof(buf) - 1);

	if (n < 0) {
		printf("klogctl failed: %s\n", strerror(errno));
		return;
	}
	buf[n] = '\0';
	char *p = buf;
	while (*p) {
		char *nl = strchr(p, '\n');
		if (nl)
			*nl = '\0';
		if (strstr(p, "fki:") || strstr(p, "xnu:") || strstr(p, "xnu]") ||
		    strstr(p, "darwin console:") || strstr(p, "linux64:") ||
		    strstr(p, "libignition:") || strstr(p, "launchd") ||
		    strstr(p, "BUG:") || strstr(p, "Oops") || strstr(p, "panic"))
			printf("%s\n", p);
		if (!nl)
			break;
		p = nl + 1;
	}
}

int main(void)
{
	mkdir("/proc", 0555);
	mkdir("/sys", 0555);
	mkdir("/dev", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);

	/* XNU's memory (XNU_RAM_MB in run-kvm-test.sh): fki's carve-out holds it plus 256 MB for the kernel collection */
	int ram_mb = 768;
	int rfd = open("/xnu_ram_mb", O_RDONLY);
	if (rfd >= 0) {
		char rbuf[32];
		ssize_t rn = read(rfd, rbuf, sizeof(rbuf) - 1);
		close(rfd);
		if (rn > 0) {
			rbuf[rn] = '\0';
			if (atoi(rbuf) >= 256)
				ram_mb = atoi(rbuf);
		}
	}
	char fki_args[96];
	snprintf(fki_args, sizeof(fki_args), "carve_base=0x140000000 carve_mb=%d", ram_mb + 256);

	printf("=== KVM-INIT: loading /fki.ko (%s) ===\n", fki_args);
	fflush(stdout);
	if (insmod_file("/fki.ko", fki_args) < 0)
		printf("FKI_INSMOD_FAILED\n");
	if (access("/dev/xnu-hostcall", F_OK) == 0)
		printf("=== KVM-INIT: /dev/xnu-hostcall ready ===\n");
	else
		printf("HOSTCALL_DEV_MISSING\n");

	printf("=== KVM-INIT: loading /xnu.ko (mode=1) ===\n");
	fflush(stdout);
	if (insmod_file("/xnu.ko", "mode=1 image=xnu/kernel-x86_64.macho") < 0)
		printf("XNU_M1_INSMOD_FAILED\n");
	rmmod_name("xnu");

	printf("=== KVM-INIT: loading /xnu.ko (mode=2) ===\n");
	fflush(stdout);
	const char *disk_dev = NULL;
	if (access("/dev/vda", F_OK) == 0)
		disk_dev = "/dev/vda";
	else if (access("/disk.img", F_OK) == 0)
		disk_dev = "/disk.img";

	int has_disk = (disk_dev != NULL);
	if (has_disk) {
		mkdir("/tmp", 0755);
		int fbd = open("/tmp/fb.raw", O_CREAT | O_RDWR | O_TRUNC, 0644);
		if (fbd >= 0)
			close(fbd);
		int ind = open("/tmp/input.in", O_CREAT | O_RDWR | O_TRUNC, 0644);
		if (ind >= 0) {
			struct { unsigned short type, code; int value; } ev[4] = {
				{ 1, 30, 1 }, /* EV_KEY, KEY_A, down */
				{ 0, 0, 0 },  /* EV_SYN, SYN_REPORT */
				{ 1, 30, 0 }, /* EV_KEY, KEY_A, up */
				{ 0, 0, 0 },  /* EV_SYN, SYN_REPORT */
			};
			write(ind, ev, sizeof(ev));
			close(ind);
		}
		/* Live input: QEMU's second serial port (run-kvm-test.sh QEMU_INPUT) carries the same evdev records from the
		 * host (tools/hosted/xnu-input.py); a child appends them, whole records only, to the file xnu.ko polls. */
		if (fork() == 0) {
			int sd = open("/dev/ttyS1", O_RDONLY | O_NOCTTY);
			struct termios tio;
			if (sd < 0 || tcgetattr(sd, &tio) != 0)
				_exit(0);
			cfmakeraw(&tio);
			tcsetattr(sd, TCSANOW, &tio);
			unsigned char buf[512 + 8];
			size_t have = 0;
			for (;;) {
				ssize_t r = read(sd, buf + have, 512);
				if (r <= 0)
					_exit(0);
				have += (size_t)r;
				size_t whole = have & ~(size_t)7;
				if (whole) {
					int fd = open("/tmp/input.in", O_WRONLY | O_APPEND);
					if (fd >= 0) {
						write(fd, buf, whole);
						close(fd);
					}
					memmove(buf, buf + whole, have - whole);
					have -= whole;
				}
			}
		}
	}
	char bootargs[256] = "-v serial=3 debug=0x8 rd=disk0s1";
	int bad = open("/xnu_bootargs", O_RDONLY);
	if (bad >= 0) {
		ssize_t bn = read(bad, bootargs, sizeof(bootargs) - 1);
		close(bad);
		if (bn > 0) {
			while (bn > 0 && (bootargs[bn - 1] == '\n' || bootargs[bn - 1] == '\r'))
				bn--;
			bootargs[bn] = '\0';
		}
	}
	int idle_max = 2000;
	int idfd = open("/xnu_idle_max", O_RDONLY);
	if (idfd >= 0) {
		char ibuf[32];
		ssize_t in = read(idfd, ibuf, sizeof(ibuf) - 1);
		close(idfd);
		if (in > 0) {
			ibuf[in] = '\0';
			int v = atoi(ibuf);
			if (v > 0)
				idle_max = v;
		}
	}

	char m2_buf[768];
	if (has_disk) {
		snprintf(m2_buf, sizeof(m2_buf),
			 "mode=2 ram_mb=%d idle_max=%d disk=%s fb_dump=/tmp/fb.raw input_in=/tmp/input.in bootargs=\"%s\" image=xnu/kernel-m12.macho",
			 ram_mb, idle_max, disk_dev, bootargs);
	} else {
		snprintf(m2_buf, sizeof(m2_buf),
			 "mode=2 ram_mb=256 idle_max=200 image=xnu/kernel-m12.macho");
	}
	const char *m2_args = m2_buf;
	if (insmod_file("/xnu.ko", m2_args) < 0)
		printf("XNU_M2_INSMOD_FAILED\n");

	if (has_disk) {
		int fbd = open("/tmp/fb.raw", O_RDONLY);
		if (fbd >= 0) {
			static unsigned int fb[1280 * 800];
			ssize_t tot = 0, r;
			while (tot < (ssize_t)sizeof(fb) &&
			       (r = read(fbd, (char *)fb + tot, sizeof(fb) - (size_t)tot)) > 0)
				tot += r;
			close(fbd);
			unsigned long nonzero = 0;
			for (size_t i = 0; i < 1280 * 800; i++) {
				if (fb[i])
					nonzero++;
			}
			printf("=== KVM-INIT: fb_dump verified: size=%zd px=%08x/%08x/%08x/%08x nonzero=%lu ===\n",
			       tot, fb[0], fb[320], fb[640], fb[960], nonzero);
		}
	}

	printf("=== KVM-INIT: dmesg (fki/xnu) ===\n");
	fflush(stdout);
	dump_dmesg();

	printf("=== KVM-INIT: unloading modules ===\n");
	fflush(stdout);
	if (rmmod_name("xnu") < 0)
		printf("XNU_RMMOD_FAILED\n");
	if (rmmod_name("fki") < 0)
		printf("FKI_RMMOD_FAILED\n");

	printf("=== KVM-INIT: DONE ===\n");
	fflush(stdout);
	sync();
	reboot(RB_POWER_OFF);
	return 0;
}
