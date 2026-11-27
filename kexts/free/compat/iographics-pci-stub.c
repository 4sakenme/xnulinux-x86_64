// SPDX-License-Identifier: APSL-2.0
/*
 * Compat stubs for IOGraphicsFamily in the free x86_64 Kernel Collection:
 * - IOPCIDevice::metaClass (IOPCIFamily is not linked; safeMetaCast returns NULL)
 * - IOFramebuffer::diagnoseReport (diagnose source not compiled)
 * - lzvn_decode (Apple boot logo decompression, skipped when returning 0)
 */
const void *xnu_iopci_metaclass_stub __asm("__ZN11IOPCIDevice9metaClassE") = (const void *)0;

int xnu_iofb_diagnose_stub(void *self, void *p1, void *p2, void *p3, void *p4)
	__asm("__ZN13IOFramebuffer14diagnoseReportEPvS0_S0_S0_");
int xnu_iofb_diagnose_stub(void *self, void *p1, void *p2, void *p3, void *p4)
{
	(void)self; (void)p1; (void)p2; (void)p3; (void)p4;
	return (int)0xe00002c7U; /* kIOReturnUnsupported */
}

unsigned long lzvn_decode(void *dst, unsigned long dst_size, const void *src, unsigned long src_size);
unsigned long lzvn_decode(void *dst, unsigned long dst_size, const void *src, unsigned long src_size)
{
	(void)dst; (void)dst_size; (void)src; (void)src_size;
	return 0;
}
