// SPDX-License-Identifier: APSL-2.0
// XnuTmpfs: registers the memory file system "tmpfs" (tmpfs.c) once BSD is up, as hfs's kext registers "hfs".
//
// The collection has no kext daemon to load a file system on demand: mount_tmpfs looks for "tmpfs" with getvfsbyname
// and, when it is missing, runs kextload and fails. Matching on the IOBSD resource registers it at boot instead, before
// launchd runs anything.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>

extern "C" int tmpfs_register(void);
extern "C" int tmpfs_unregister(void);

class XnuTmpfs : public IOService {
    OSDeclareDefaultStructors(XnuTmpfs)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(XnuTmpfs, IOService)

bool XnuTmpfs::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    int error = tmpfs_register();
    if (error) {
        IOLog("XnuTmpfs: tmpfs not registered (%d)\n", error);
        return false;
    }
    IOLog("XnuTmpfs: tmpfs registered\n");
    return true;
}

void XnuTmpfs::stop(IOService *provider)
{
    tmpfs_unregister();
    IOService::stop(provider);
}

#include <mach/kmod.h>
extern "C" {
kern_return_t native_kext_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t native_kext_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
