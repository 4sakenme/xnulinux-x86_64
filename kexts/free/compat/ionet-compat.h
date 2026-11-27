// SPDX-License-Identifier: APSL-2.0
/*
 * Header compatibility for building Apple's open-source IONetworkingFamily (apple-oss-distributions,
 * tag IONetworkingFamily-188) against the xnu-12377 Kernel.framework headers. Force-included.
 */
#ifdef __cplusplus
/* IOKit/skywalk/IOSkywalkSupport.h (pulled in by net/bpf_private.h) uses OSSymbol before declaring it. */
class OSSymbol;
#endif
