// SPDX-License-Identifier: APSL-2.0
/*
 * xnu.ko (x86_64): hosts an XNU x86_64 kernel image inside Linux.
 * Talks to Linux ONLY through FKI (fki.h); <linux/module.h> provides the module ABI.
 */
#include <linux/module.h>
#include "xnu_x86_64.h"
#include "world.h"
#include "../../xrt.h"
#include "../../../xnu-patches/include/linux64_abi.h"

static char *image = "xnu/kernel-x86_64.macho";
module_param(image, charp, 0444);
static int mode = 1;
module_param(mode, int, 0444);
static int ram_mb = 256;
module_param(ram_mb, int, 0444);
static char *bootargs = "";
module_param(bootargs, charp, 0444);
static int cpus = 1;
module_param(cpus, int, 0444);
static int idle_max = 0;
module_param(idle_max, int, 0444);
static char *disk = "";
module_param(disk, charp, 0444);
static char *fb_dump = "";
module_param(fb_dump, charp, 0444);
static int fb_dump_ms = 200;
module_param(fb_dump_ms, int, 0444);
static char *input_in = "";
module_param(input_in, charp, 0444);

struct xnu_world xnu_W;
struct xnu_world *xnu_worlds[LINUX64_CPU_SLOTS];
struct xnu_image xnu_img;
volatile int xnu_in_xnu;
static void *blob;
static void *dk_file;
static fki_u64 dk_size;
static void *fb_file;
static void *fb_thread;
static void *in_file;
static fki_u64 in_off;

void xnu_logs(const char *s) { fki_log(s, x_strlen(s)); }

void xnu_logkv(const char *k, u64_t v)
{
	char buf[96];
	char *p = buf;

	while (*k)
		*p++ = *k++;
	*p++ = ' ';
	*p++ = '0';
	*p++ = 'x';
	for (int i = 60; i >= 0; i -= 4)
		*p++ = "0123456789abcdef"[(v >> i) & 15];
	*p = 0;
	xnu_logs(buf);
}

long xnu_hook(unsigned long stage, unsigned long a1, unsigned long a2)
{
	if (stage == LINUX64_CALL_KPRINTF) {
		char m[260];
		const char *f = (const char *)a1;
		unsigned i = 0, j = 0;

		m[j++] = 'x'; m[j++] = 'n'; m[j++] = 'u'; m[j++] = ']'; m[j++] = ' ';
		while (f && f[i] && j < sizeof(m) - 1) {
			if (f[i] != '\n')
				m[j++] = f[i];
			i++;
		}
		m[j] = 0;
		xnu_logs(m);
		return 0;
	}
	if (stage == LINUX64_CALL_CONSOLE_WRITE) {
		static char line[512];
		static unsigned n;
		const char *b = (const char *)a1;

		for (unsigned long i = 0; b && i < a2; i++) {
			char c = b[i];
			if (c == '\r')
				continue;
			if (c != '\n' && n < sizeof(line) - 1)
				line[n++] = c;
			if (c == '\n' || n == sizeof(line) - 1) {
				char m[540];
				const char *p = "darwin console: ";
				unsigned j = 0;

				while (*p)
					m[j++] = *p++;
				for (unsigned k = 0; k < n; k++)
					m[j++] = line[k];
				m[j] = 0;
				xnu_logs(m);
				n = 0;
			}
		}
		return 0;
	}
	if (stage == LINUX64_CALL_WALLCLOCK) {
		if (a1)
			fki_realtime(&((fki_u64 *)a1)[0], &((fki_u64 *)a1)[1]);
		return 0;
	}
	if (stage == LINUX64_CALL_RANDOM) {
		if (a1)
			fki_random((void *)a1, a2);
		return 0;
	}
	if (stage == LINUX64_CALL_PREEMPTED) {
		fki_yield();
		return 0;
	}
	if (stage == LINUX64_CALL_IDLE) {
		static int idle_cnt;

		if (idle_max > 0 && ++idle_cnt >= idle_max) {
			xnu_logs("xnu: idle_max reached, exiting cleanly");
			return 1;
		}
		if (!a1) {
			fki_yield();
		} else {
			u64_t ns = a1 < 20000000ULL ? a1 : 20000000ULL;
			fki_idle_until(fki_counter() + ns * fki_counter_frequency() / 1000000000ULL, ns,
				       (const volatile unsigned int *)a2);
		}
		return 0;
	}
	if (stage == LINUX64_CALL_ASSERT) {
		const struct linux64_assert_info *ai = (const struct linux64_assert_info *)a1;
		xnu_logs("xnu: XNU assert failed");
		if (ai) {
			if (ai->file)
				xnu_logs((const char *)(uintptr_t)ai->file);
			xnu_logkv("xnu: assert line", ai->line);
			if (ai->expr)
				xnu_logs((const char *)(uintptr_t)ai->expr);
		}
		return 1;
	}
	if (stage == LINUX64_CALL_CPU_START || stage == LINUX64_CALL_IPI ||
	    stage == LINUX64_CALL_KFLUSH) {
		return 0;
	}
	if (stage == LINUX64_CALL_KMAP) {
		const struct linux64_map_req *r = (const struct linux64_map_req *)a1;
		static int kmap_err_cnt;
		if (r) {
			int err = xnu_kmap_x86_64_as(r->as_handle, r->va, r->pa, r->size, r->prot);
			if (err < 0 && kmap_err_cnt < 8) {
				kmap_err_cnt++;
				xnu_logkv("xnu: kmap failed, err", (u64_t)(long long)err);
				xnu_logkv("xnu: kmap failed, va", r->va);
			}
		}
		return 0;
	}
	if (stage == LINUX64_CALL_KUNMAP) {
		const struct linux64_map_req *r = (const struct linux64_map_req *)a1;
		if (r)
			xnu_kunmap_x86_64_as(r->as_handle, r->va, r->size);
		return 0;
	}
	if (stage == LINUX64_CALL_AS_FLUSH) {
		xnu_as_switch_x86_64(a1);
		return 0;
	}
	if (stage == LINUX64_CALL_AS_DESTROY) {
		xnu_as_destroy_x86_64(a1);
		return 0;
	}
	if (stage == LINUX64_CALL_AS_UNMAP) {
		const struct linux64_map_req *r = (const struct linux64_map_req *)a1;
		if (r)
			xnu_as_unnest_x86_64(r->as_handle, r->va, r->size);
		return 0;
	}
	if (stage == LINUX64_CALL_AS_MAP) {
		const struct linux64_map_req *r = (const struct linux64_map_req *)a1;
		if (r)
			xnu_as_nest_x86_64(r->as_handle, r->pa, r->va, r->size);
		return 0;
	}
	if (stage == LINUX64_CALL_RUN_USER) {
		struct fki_x86_user_frame *uf = (struct fki_x86_user_frame *)a1;
		if (!uf)
			return 1;
		if (xnu_W.xnu_cr3)
			fki_x86_cr3_write(xnu_W.xnu_cr3);
		fki_x86_run_user(uf);
		if (xnu_W.xnu_cr3 && xnu_W.linux_cr3)
			fki_x86_cr3_write(xnu_W.linux_cr3);
		return 0;
	}
	if (stage == LINUX64_CALL_DISK_SIZE) {
		if (a1)
			*(u64_t *)a1 = dk_file ? dk_size : 0;
		return 0;
	}
	if (stage == LINUX64_CALL_DISK_RW) {
		struct linux64_rw_req *q = (struct linux64_rw_req *)a1;
		if (q)
			q->result = dk_file ? fki_file_rw(dk_file, (int)q->write, q->buf, (unsigned long)q->len, q->off) : -6;
		return 0;
	}
	if (stage == LINUX64_CALL_INPUT_READ) {
		struct linux64_buf_req *q = (struct linux64_buf_req *)a1;
		static int in_logged;
		if (!q)
			return 0;
		q->result = 0;
		if (in_file && q->len >= 8) {
			long n = fki_file_rw(in_file, 0, q->buf, (unsigned long)(q->len & ~7ULL), in_off);
			if (n > 0) {
				n &= ~7L;
				in_off += (fki_u64)n;
				q->result = n;
				if (!in_logged) {
					in_logged = 1;
					xnu_logkv("xnu: input_in delivered bytes", (u64_t)n);
				}
			}
		}
		return 0;
	}
	if (stage == LINUX64_CALL_NET_SEND || stage == LINUX64_CALL_NET_RECV) {
		struct linux64_buf_req *q = (struct linux64_buf_req *)a1;
		if (q) {
			q->result = (stage == LINUX64_CALL_NET_SEND)
				? fki_net_send(q->buf, (unsigned long)q->len)
				: fki_net_recv(q->buf, (unsigned long)q->len);
		}
		return 0;
	}
	if (stage == LINUX64_CALL_HOSTCALL) {
		struct linux64_hostcall_req *q = (struct linux64_hostcall_req *)a1;
		if (q)
			q->result = fki_hostcall(q->req, (unsigned long)q->len, q->reply, (unsigned long)q->max);
		return 0;
	}
	if (stage == LINUX64_CALL_HALT) {
		if (xnu_fb_va && xnu_fb_size >= 1280ULL * 800ULL * 4ULL) {
			const u32_t *px = (const u32_t *)xnu_fb_va;
			u64_t nonzero = 0;
			for (u64_t i = 0; i < 1280ULL * 800ULL; i++) {
				if (px[i])
					nonzero++;
			}
			xnu_logkv("xnu: fb_smoke px0", px[0]);
			xnu_logkv("xnu: fb_smoke px1", px[320]);
			xnu_logkv("xnu: fb_smoke px2", px[640]);
			xnu_logkv("xnu: fb_smoke px3", px[960]);
			xnu_logkv("xnu: fb_smoke nonzero", nonzero);
			if (fb_file) {
				long wr = fki_file_rw(fb_file, 1, xnu_fb_va, (unsigned long)xnu_fb_size, 0);
				xnu_logkv("xnu: fb_dump written", (u64_t)wr);
			}
		}
		xnu_logs(a1 ? "xnu: hosted system requested restart" : "xnu: hosted system halted");
		return 1;
	}
	if (stage == LINUX64_CALL_PANIC) {
		char m[260];
		const char *f = (const char *)a1;
		unsigned i = 0;

		while (f && f[i] && i < sizeof(m) - 1) {
			m[i] = f[i];
			i++;
		}
		m[i] = 0;
		fki_log_alert("xnu: XNU panic:", 15);
		fki_log_alert(m, i);
		xnu_logkv("xnu: panic caller", a2);
		return 1;
	}
	xnu_logkv("xnu: unknown call from XNU", stage);
	return 0;
}

typedef unsigned long (*strlen_fn)(const char *);
typedef unsigned int (*crc32_fn)(unsigned int, const void *, unsigned long);

static int run_m1(void)
{
	int n = macho_rebase(&xnu_img);
	xnu_logkv("xnu: x86_64 rebase count", (u64_t)n);
	if (n < 0)
		return n;

	u64_t v = macho_sym(&xnu_img, "_version");
	u64_t sl = macho_sym(&xnu_img, "_strlen");
	u64_t cr = macho_sym(&xnu_img, "_crc32");
	if (!v || !sl || !cr) {
		xnu_logs("xnu: symbols missing (_version/_strlen/_crc32)");
		return -2;
	}

	struct fki_pac_keys saved;
	unsigned long c = fki_enter(NULL, &saved);
	unsigned long len = ((strlen_fn)sl)((const char *)v);
	unsigned int crc = ((crc32_fn)cr)(0, (const void *)v, len);
	fki_leave(c, &saved);

	xnu_logs("xnu: XNU code ran inside Linux; XNU's version string:");
	fki_log((const char *)v, len);
	xnu_logkv("xnu: strlen(version) computed by XNU", len);
	xnu_logkv("xnu: crc32(version) computed by XNU", crc);

	u64_t a_entry = macho_sym(&xnu_img, "_xnu_smoke_entry");
	u64_t a_hook = macho_sym(&xnu_img, "_linux64_hook");
	if (a_entry && a_hook) {
		*(u64_t *)a_hook = (u64_t)xnu_world_upcall;
		long r = xnu_world_call((unsigned long)a_entry, 0);
		xnu_logkv("xnu: xnu_smoke_entry returned", (u64_t)r);
	}
	return 0;
}

static int fb_fn(void *arg)
{
	(void)arg;
	while (!fki_thread_should_stop()) {
		fki_msleep((unsigned int)fb_dump_ms);
		if (fb_file && xnu_fb_va && xnu_fb_size)
			fki_file_rw(fb_file, 1, xnu_fb_va, (unsigned long)xnu_fb_size, 0);
	}
	return 0;
}

static void xnu_cleanup(void)
{
	if (fb_thread) {
		fki_thread_stop(fb_thread);
		fb_thread = 0;
	}
	if (mode == 2) {
		xnu_boot_cleanup_x86_64();
	} else if (xnu_img.region.va) {
		fki_region_free(&xnu_img.region);
		xnu_img.region.va = 0;
	}
	if (dk_file) {
		fki_file_close(dk_file);
		dk_file = 0;
		dk_size = 0;
	}
	if (fb_file) {
		fki_file_close(fb_file);
		fb_file = 0;
	}
	if (in_file) {
		fki_file_close(in_file);
		in_file = 0;
		in_off = 0;
	}
	if (blob) {
		fki_blob_put(blob);
		blob = 0;
	}
}

static int __init xnu_init(void)
{
	const void *data;
	unsigned long size;
	int err;

	if (fki_version() != FKI_VERSION)
		return -22;
	err = fki_bind_cpu(0);
	if (err) {
		xnu_logkv("xnu: cannot bind to cpu0, err", (u64_t)err);
		return err;
	}
	xnu_worlds[0] = &xnu_W;

	err = fki_blob_get(image, &data, &size, &blob);
	if (err) {
		xnu_logkv("xnu: cannot read image, err", (u64_t)err);
		return err;
	}
	err = macho_load(&xnu_img, data, size, mode == 2 ? ~0UL : 0);
	if (err) {
		xnu_logkv("xnu: load failed", (u64_t)err);
		goto fail;
	}
	xnu_logkv("xnu: loaded x86_64 Mach-O, vmlow", xnu_img.vmlow);

	if (disk && disk[0]) {
		dk_file = fki_file_open(disk, 1, &dk_size);
		if (!dk_file) {
			xnu_logs("xnu: cannot open disk");
			err = -2;
			goto fail;
		}
		xnu_logkv("xnu: disk size", dk_size);
	}
	if (fb_dump && fb_dump[0]) {
		fb_file = fki_file_open(fb_dump, 1, 0);
		if (!fb_file)
			xnu_logs("xnu: cannot open fb_dump");
		else if (fb_dump_ms > 0 && mode == 2)
			fb_thread = fki_thread_start(fb_fn, 0, -1, "xnu-fb");
	}
	if (input_in && input_in[0]) {
		in_file = fki_file_open(input_in, 0, 0);
		in_off = 0;
		if (!in_file)
			xnu_logs("xnu: cannot open input_in");
	}
	if (mode == 1) {
		err = run_m1();
		goto fail;
	}
	if (mode == 2) {
		err = xnu_boot_m2_x86_64(ram_mb, bootargs);
		goto fail;
	}

	xnu_logs("xnu: unsupported mode");
	err = -22;
fail:
	xnu_cleanup();
	return err;
}

static void __exit xnu_exit(void)
{
	xnu_cleanup();
}

module_init(xnu_init);
module_exit(xnu_exit);

MODULE_LICENSE("Proprietary");
MODULE_DESCRIPTION("Hosted XNU x86_64 (APSL-2.0)");
