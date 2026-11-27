// SPDX-License-Identifier: APSL-2.0
/*
 * XnuDisplay (x86_64): IOFramebuffer bridge kext for hosted XNU x86_64.
 * Subclasses IOFramebuffer from open-source IOGraphicsFamily so macOS/PureDarwin
 * IOGraphics clients have an active display framebuffer without Apple binary kexts.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <mach/kmod.h>

class XnuDisplay : public IOFramebuffer {
	OSDeclareDefaultStructors(XnuDisplay)

private:
	IOBufferMemoryDescriptor *fFBMem = nullptr;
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

#define super IOFramebuffer
OSDefineMetaClassAndStructors(XnuDisplay, IOFramebuffer)

bool XnuDisplay::start(IOService *provider)
{
	bool ok = super::start(provider);
	if (!ok && IOService::start(provider)) {
		registerService();
		ok = true;
	}
	IOLog("XnuDisplay: x86_64 IOFramebuffer ready (%ux%u, ok=%d)\n", kWidth, kHeight, ok);
	return ok;
}

IOReturn XnuDisplay::enableController(void)
{
	if (!fFBMem) {
		fFBMem = IOBufferMemoryDescriptor::withOptions(
		    kIODirectionInOut | kIOMemoryKernelUserShared,
		    static_cast<vm_size_t>(kBytesPerRow) * kHeight, page_size);
		if (fFBMem)
			bzero(fFBMem->getBytesNoCopy(), fFBMem->getLength());
	}
	IOLog("XnuDisplay: x86_64 IOFramebuffer ready (%ux%u)\n", kWidth, kHeight);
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
	if (aperture != kIOFBSystemAperture || !fFBMem)
		return nullptr;
	IOPhysicalAddress pa = fFBMem->getPhysicalAddress();
	return IODeviceMemory::withRange(pa, fFBMem->getLength());
}

void XnuDisplay::free(void)
{
	OSSafeReleaseNULL(fFBMem);
	super::free();
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
