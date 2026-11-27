// SPDX-License-Identifier: APSL-2.0
/*
 * XnuDisplay (x86_64): IOFramebuffer bridge kext for hosted XNU x86_64.
 * Maps the shared boot_args Video framebuffer (1280x800x4) and exposes /dev/xnufb
 * so Ring-3 userspace can write RGBA frames directly to the host-visible scanout.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

extern "C" {
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
}

class XnuDisplay : public IOFramebuffer {
	OSDeclareDefaultStructors(XnuDisplay)

private:
	IOBufferMemoryDescriptor *fFBMem = nullptr;
	IOMemoryDescriptor *fBootFBDesc = nullptr;
	IOMemoryMap *fBootFBMap = nullptr;
	uint8_t *fFBPtr = nullptr;
	uint64_t fFBPhys = 0;
	uint64_t fFBSize = 0;
	int fCdevMajor = -1;
	void *fDevfsNode = nullptr;
	static constexpr uint32_t kWidth = 1280;
	static constexpr uint32_t kHeight = 800;
	static constexpr uint32_t kBytesPerRow = kWidth * 4;

public:
	bool start(IOService *provider) override;
	IOReturn enableController(void) override;
	const char *getPixelFormats(void) override;
	IOItemCount getDisplayModeCount(void) override;
	IOReturn getDisplayModes(IODisplayModeID *allDisplayModes) override;
	IOReturn getInformationForDisplayMode(IODisplayModeID displayMode,
	    IODisplayModeInformation *info) override;
	UInt64 getPixelFormatsForDisplayMode(IODisplayModeID displayMode, IOIndex depth) override;
	IOReturn getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
	    IOPixelAperture aperture, IOPixelInformation *pixelInfo) override;
	IOReturn getCurrentDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) override;
	IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;
	void free(void) override;
};

static XnuDisplay *gXnuDisplay = nullptr;
static uint8_t *gFBPtr = nullptr;
static uint64_t gFBSize = 0;

static int xnufb_open(dev_t, int, int, struct proc *) { return 0; }
static int xnufb_close(dev_t, int, int, struct proc *) { return 0; }

static int xnufb_write(dev_t, struct uio *uio, int)
{
	if (!gFBPtr || !gFBSize)
		return ENXIO;
	off_t off = uio_offset(uio);
	if (off < 0 || static_cast<uint64_t>(off) >= gFBSize)
		return 0;
	user_ssize_t rem = uio_resid(uio);
	uint64_t avail = gFBSize - static_cast<uint64_t>(off);
	int n = static_cast<int>(static_cast<uint64_t>(rem) < avail ? static_cast<uint64_t>(rem) : avail);
	if (n <= 0)
		return 0;
	return uiomove(reinterpret_cast<caddr_t>(gFBPtr + off), n, uio);
}

static const struct cdevsw xnufb_cdevsw = {
	.d_open = xnufb_open,
	.d_close = xnufb_close,
	.d_read = eno_rdwrt,
	.d_write = xnufb_write,
	.d_ioctl = eno_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_ttys = nullptr,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0,
};

#define super IOFramebuffer
OSDefineMetaClassAndStructors(XnuDisplay, IOFramebuffer)

bool XnuDisplay::start(IOService *provider)
{
	gXnuDisplay = this;
	if (!fFBPtr) {
		uint64_t want = static_cast<uint64_t>(kBytesPerRow) * kHeight;
		if (PE_state.video.v_baseAddr && PE_state.video.v_width == kWidth &&
		    PE_state.video.v_height == kHeight) {
			fFBPhys = static_cast<uint64_t>(PE_state.video.v_baseAddr);
			fFBPtr = reinterpret_cast<uint8_t *>(0xffffff8000000000ULL + fFBPhys);
			fFBSize = want;
		}
		if (!fFBPtr) {
			fFBMem = IOBufferMemoryDescriptor::withOptions(
			    kIODirectionInOut | kIOMemoryKernelUserShared, want, page_size);
			if (fFBMem) {
				fFBPtr = static_cast<uint8_t *>(fFBMem->getBytesNoCopy());
				fFBPhys = fFBMem->getPhysicalAddress();
				fFBSize = fFBMem->getLength();
				bzero(fFBPtr, fFBSize);
			}
		}
		gFBPtr = fFBPtr;
		gFBSize = fFBSize;
	}
	if (fCdevMajor < 0 && fFBPtr) {
		fCdevMajor = cdevsw_add(-1, &xnufb_cdevsw);
		if (fCdevMajor >= 0) {
			fDevfsNode = devfs_make_node(makedev(fCdevMajor, 0), DEVFS_CHAR,
			    UID_ROOT, GID_WHEEL, 0666, "xnufb");
		}
	}
	bool ok = super::start(provider);
	if (!ok && IOService::start(provider)) {
		registerService();
		ok = true;
	}
	IOLog("XnuDisplay: x86_64 IOFramebuffer ready (%ux%u, /dev/xnufb major=%d node=%p phys=0x%llx)\n",
	    kWidth, kHeight, fCdevMajor, fDevfsNode, static_cast<unsigned long long>(fFBPhys));
	return ok;
}

IOReturn XnuDisplay::enableController(void)
{
	return super::enableController();
}

const char *XnuDisplay::getPixelFormats(void)
{
	return IO32BitDirectPixels "\0";
}

IOItemCount XnuDisplay::getDisplayModeCount(void)
{
	return 1;
}

IOReturn XnuDisplay::getDisplayModes(IODisplayModeID *allDisplayModes)
{
	if (!allDisplayModes)
		return kIOReturnBadArgument;
	allDisplayModes[0] = 1;
	return kIOReturnSuccess;
}

IOReturn XnuDisplay::getInformationForDisplayMode(IODisplayModeID displayMode,
    IODisplayModeInformation *info)
{
	if (displayMode != 1 || !info)
		return kIOReturnBadArgument;
	bzero(info, sizeof(*info));
	info->nominalWidth = kWidth;
	info->nominalHeight = kHeight;
	info->refreshRate = 60 << 16;
	info->maxDepthIndex = 0;
	info->flags = kDisplayModeDefaultFlag | kDisplayModeValidFlag | kDisplayModeSafeFlag;
	return kIOReturnSuccess;
}

UInt64 XnuDisplay::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex)
{
	return 0;
}

IOReturn XnuDisplay::getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
    IOPixelAperture aperture, IOPixelInformation *pixelInfo)
{
	if (displayMode != 1 || depth != 0 || aperture != kIOFBSystemAperture || !pixelInfo)
		return kIOReturnBadArgument;
	bzero(pixelInfo, sizeof(*pixelInfo));
	pixelInfo->bytesPerRow = kBytesPerRow;
	pixelInfo->bytesPerPlane = kBytesPerRow * kHeight;
	pixelInfo->bitsPerPixel = 32;
	pixelInfo->pixelType = kIORGBDirectPixels;
	pixelInfo->componentCount = 3;
	pixelInfo->bitsPerComponent = 8;
	pixelInfo->componentMasks[0] = 0x00ff0000;
	pixelInfo->componentMasks[1] = 0x0000ff00;
	pixelInfo->componentMasks[2] = 0x000000ff;
	strlcpy(pixelInfo->pixelFormat, IO32BitDirectPixels, sizeof(pixelInfo->pixelFormat));
	pixelInfo->activeWidth = kWidth;
	pixelInfo->activeHeight = kHeight;
	return kIOReturnSuccess;
}

IOReturn XnuDisplay::getCurrentDisplayMode(IODisplayModeID *displayMode, IOIndex *depth)
{
	if (!displayMode || !depth)
		return kIOReturnBadArgument;
	*displayMode = 1;
	*depth = 0;
	return kIOReturnSuccess;
}

IODeviceMemory *XnuDisplay::getApertureRange(IOPixelAperture aperture)
{
	if (aperture != kIOFBSystemAperture || !fFBSize)
		return nullptr;
	return IODeviceMemory::withRange(fFBPhys, fFBSize);
}

void XnuDisplay::free(void)
{
	if (fDevfsNode) {
		devfs_remove(fDevfsNode);
		fDevfsNode = nullptr;
	}
	OSSafeReleaseNULL(fBootFBMap);
	OSSafeReleaseNULL(fBootFBDesc);
	OSSafeReleaseNULL(fFBMem);
	if (gXnuDisplay == this) {
		gXnuDisplay = nullptr;
		gFBPtr = nullptr;
		gFBSize = 0;
	}
	super::free();
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
