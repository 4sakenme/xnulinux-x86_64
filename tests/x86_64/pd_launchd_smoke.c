// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal standalone x86_64 Darwin userspace smoke binary (/sbin/launchd).
 * Uses raw Darwin x86_64 syscalls (0x2000000 + unix_syscall) with no dyld/libc.
 */

static long darwin_syscall3(long num, long a1, long a2, long a3)
{
	long ret;
	unsigned char err = 0;
	__asm__ volatile (
		"syscall\n\t"
		"setc %1"
		: "=a"(ret), "=qm"(err)
		: "a"(num), "D"(a1), "S"(a2), "d"(a3)
		: "rcx", "r11", "memory"
	);
	return err ? -ret : ret;
}

static long darwin_syscall2(long num, long a1, long a2)
{
	long ret;
	__asm__ volatile (
		"syscall"
		: "=a"(ret)
		: "a"(num), "D"(a1), "S"(a2)
		: "rcx", "r11", "memory"
	);
	return ret;
}

static long darwin_syscall1(long num, long a1)
{
	long ret;
	__asm__ volatile (
		"syscall"
		: "=a"(ret)
		: "a"(num), "D"(a1)
		: "rcx", "r11", "memory"
	);
	return ret;
}

static long darwin_syscall0(long num)
{
	long ret;
	__asm__ volatile (
		"syscall"
		: "=a"(ret)
		: "a"(num)
		: "rcx", "r11", "memory"
	);
	return ret;
}

#define SYS_exit    0x2000001L
#define SYS_write   0x2000004L
#define SYS_open    0x2000005L
#define SYS_close   0x2000006L
#define SYS_getpid  0x2000014L
#define SYS_reboot  0x2000037L
#define SYS_dup2    0x200005aL

#define O_RDWR      2L
#define RB_HALT     0x8L

void start(void)
{
	unsigned int bar[320];
	long fd = darwin_syscall3(SYS_open, (long)"/dev/console", O_RDWR, 0);
	if (fd >= 0) {
		darwin_syscall2(SYS_dup2, fd, 1);
		darwin_syscall2(SYS_dup2, fd, 2);
	}
	long pid = darwin_syscall0(SYS_getpid);
	static const char msg[] = "Hello from x86_64 Darwin userspace! PID=1 (/sbin/launchd)\n";
	if (pid == 1) {
		darwin_syscall3(SYS_write, 1, (long)msg, sizeof(msg) - 1);
	} else {
		static const char msg2[] = "Hello from x86_64 Darwin userspace! (/sbin/launchd)\n";
		darwin_syscall3(SYS_write, 1, (long)msg2, sizeof(msg2) - 1);
	}

	long fbfd = darwin_syscall3(SYS_open, (long)"/dev/xnufb", O_RDWR, 0);
	if (fbfd >= 0) {
		static const unsigned int colors[4] = {
			0x00ff0000U, 0x0000ff00U, 0x000000ffU, 0x00ffffffU
		};
		for (int y = 0; y < 800; y++) {
			for (int b = 0; b < 4; b++) {
				for (int x = 0; x < 320; x++)
					bar[x] = colors[b];
				darwin_syscall3(SYS_write, fbfd, (long)bar, sizeof(bar));
			}
		}
		darwin_syscall1(SYS_close, fbfd);
		static const char fbmsg[] = "XnuDisplay framebuffer smoke: wrote 1280x800 RGBW pattern\n";
		darwin_syscall3(SYS_write, 1, (long)fbmsg, sizeof(fbmsg) - 1);
	} else {
		static const char fberr[] = "XnuDisplay framebuffer smoke: /dev/xnufb open failed\n";
		darwin_syscall3(SYS_write, 1, (long)fberr, sizeof(fberr) - 1);
	}

	darwin_syscall1(SYS_reboot, RB_HALT);
	for (;;)
		darwin_syscall1(SYS_exit, 0);
}
