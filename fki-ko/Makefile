# SPDX-License-Identifier: GPL-2.0-only
obj-m += fki.o
ccflags-y += -I$(src)
fki-y := fki_common.o fki_hostcall.o
ifeq ($(CONFIG_L4H),y)
fki-y += arch/arm64/fki_l4h.o
else
fki-$(CONFIG_ARM64) += arch/arm64/fki_arm64.o
fki-$(CONFIG_X86_64) += arch/x86_64/fki_x86_64.o arch/x86_64/fki_idt_x86_64.o
OBJECT_FILES_NON_STANDARD_arch/x86_64/fki_idt_x86_64.o := y
endif
