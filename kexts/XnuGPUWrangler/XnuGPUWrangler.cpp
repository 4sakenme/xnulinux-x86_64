/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * A stand-in for the GPU wrangler service of a Mac's graphics-control driver. WindowServer (CoreDisplay, through the
 * GPUWrangler framework) waits for an IOService of class AppleGPUWrangler before it initializes its displays, polling
 * every 100 ms with no time limit, so without one it never draws; and it aborts if it can't connect
 * ("GPUWranglerOpen failed"). The hosted display is a single framebuffer with no GPUs to switch: publish the class,
 * accept connections, and answer every method with success and zeroed output. Each call is logged with its sizes
 * (the first few times), which shows what a client asks for.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <mach/kmod.h>

class AppleGPUWrangler : public IOService {
	OSDeclareDefaultStructors(AppleGPUWrangler);

public:
	bool start(IOService *provider) override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
};

class AppleGPUWranglerClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleGPUWranglerClient);

public:
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
	    OSObject *target, void *reference) override;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) override;
	IOReturn clientClose(void) override;
};

OSDefineMetaClassAndStructors(AppleGPUWrangler, IOService)
OSDefineMetaClassAndStructors(AppleGPUWranglerClient, IOUserClient)

bool
AppleGPUWrangler::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	registerService();
	IOLog("XnuGPUWrangler: AppleGPUWrangler published (no GPUs to switch)\n");
	return true;
}

IOReturn
AppleGPUWrangler::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
	AppleGPUWranglerClient *client = OSTypeAlloc(AppleGPUWranglerClient);

	if (client == nullptr) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(owningTask, securityID, type) || !client->attach(this) || !client->start(this)) {
		client->detach(this);
		client->release();
		return kIOReturnError;
	}
	IOLog("XnuGPUWrangler: client connected (type %u)\n", (unsigned) type);
	*handler = client;
	return kIOReturnSuccess;
}

IOReturn
AppleGPUWranglerClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
    OSObject *, void *)
{
	static int logged;

	if (logged < 64) {
		logged++;
		IOLog("XnuGPUWrangler: method %#x scalars %u/%u structs %u/%u\n", selector, args->scalarInputCount,
		    args->scalarOutputCount, args->structureInputSize, args->structureOutputSize);
	}
	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = 0;
	}
	if (args->structureOutput != nullptr && args->structureOutputSize != 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

IOReturn
AppleGPUWranglerClient::registerNotificationPort(mach_port_t, UInt32 type, io_user_reference_t)
{
	IOLog("XnuGPUWrangler: notification port registered (type %u)\n", (unsigned) type);
	return kIOReturnSuccess;
}

IOReturn
AppleGPUWranglerClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *);
kern_return_t native_kext_stop(kmod_info_t *, void *);
}

kern_return_t
native_kext_start(kmod_info_t *, void *)
{
	return KERN_SUCCESS;
}

kern_return_t
native_kext_stop(kmod_info_t *, void *)
{
	return KERN_SUCCESS;
}
