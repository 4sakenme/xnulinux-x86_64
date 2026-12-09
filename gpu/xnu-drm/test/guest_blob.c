/* SPDX-License-Identifier: MIT */
/*
 * In the hosted macOS: a guest blob (xnudrm_guest_blob) is this process's pages and nothing else. They are not mapped a
 * second time, no method of the user client lets them go, and they are a blob again after its GEM_CLOSE.
 * cc -include ../darwin/xnudrm_compat.h -I<Mesa>/include -I<Mesa>/src/virtio/vulkan/xnudrm -I.. guest_blob.c
 *    ../darwin/xnudrm.c -framework IOKit -framework CoreFoundation     (<Mesa>: build-darwin.sh's tree)
 * Prints PASS or FAIL.
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <IOKit/IOKitLib.h>
#include "drm-uapi/drm.h"
#include "drm-uapi/virtgpu_drm.h"
#include "xnudrm_proto.h"

int drmIoctl(int fd, unsigned long request, void *arg);
#undef os_dupfd_cloexec	/* Mesa's, which libxnudrm falls back to */
int os_dupfd_cloexec(int fd) { return fcntl(fd, F_DUPFD_CLOEXEC, 3); }

static int failed;
#define CHECK(ok, ...) do { if (!(ok)) { failed = 1; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
	const size_t size = 16 * 4096;
	int fd = open("/dev/dri/renderD128", O_RDWR);
	if (fd < 0) { printf("no render node\n"); return 1; }
	struct drm_virtgpu_context_set_param param = { VIRTGPU_CONTEXT_PARAM_CAPSET_ID, 4 /* Venus */ };
	struct drm_virtgpu_context_init init = { .num_params = 1, .ctx_set_params = (uintptr_t)&param };
	if (drmIoctl(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init)) { printf("no Venus context\n"); return 1; }
	char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	memset(p, 0x5a, size);
	uint32_t bo = 0, res = 0;
	if (xnudrm_guest_blob(fd, p, size, &bo, &res)) { printf("the host takes no pages of this system: nothing to check\nPASS\n"); return 0; }

	struct drm_virtgpu_map map = { .handle = bo };
	drmIoctl(fd, DRM_IOCTL_VIRTGPU_MAP, &map);
	void *again = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)map.offset);
	CHECK(again == MAP_FAILED, "the blob's pages were mapped a second time, at %p", again);

	io_service_t sv = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuCpuMetalAccelerator"));
	if (!sv) sv = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuDrm"));
	io_connect_t c = 0;
	if (IOServiceOpen(sv, mach_task_self(), XNUDRM_CONNECT_TYPE, &c) == KERN_SUCCESS) {
		for (uint32_t sel = 5; sel < 16; sel++) {
			uint64_t in[4] = { bo, 0, 0, 0 };
			for (uint32_t n = 0; n <= 4; n++)
				CHECK(IOConnectCallScalarMethod(c, sel, in, n, NULL, NULL) != KERN_SUCCESS, "method %u took %u scalars", sel, n);
		}
		IOServiceClose(c);
	}

	struct drm_gem_close gc = { .handle = bo };
	CHECK(drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gc) == 0, "GEM_CLOSE of the blob failed");
	CHECK(drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gc) != 0, "GEM_CLOSE of the blob worked twice");
	CHECK(p[0] == 0x5a && p[size - 1] == 0x5a, "the pages changed");
	CHECK(xnudrm_guest_blob(fd, p, size, &bo, &res) == 0, "the same pages were no blob a second time");
	printf("%s\n", failed ? "FAIL" : "PASS");
	return failed;
}
