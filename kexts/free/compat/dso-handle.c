// SPDX-License-Identifier: APSL-2.0
/*
 * Provide __dso_handle for C++ static object registration in free kexts
 * linked into the x86_64 Kernel Collection without a dynamic linker stub.
 */
void *__dso_handle = (void *)&__dso_handle;
