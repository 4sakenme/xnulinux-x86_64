# SPDX-License-Identifier: APSL-2.0
# xnu.ko: the APSL side. Out-of-tree, non-GPL module that only uses fki.h.
obj-m += xnu.o
ccflags-y += -I$(src) -Wno-declaration-after-statement -fno-stack-protector -fno-tree-loop-distribute-patterns

xnu-y := macho.o adt.o
xnu-$(CONFIG_ARM64) += arch/arm64/xnu_main_arm64.o arch/arm64/world.o
xnu-$(CONFIG_X86_64) += arch/x86_64/xnu_main_x86_64.o arch/x86_64/world.o arch/x86_64/macho_x86_64.o arch/x86_64/boot_x86_64.o arch/x86_64/fault_x86_64.o

ifdef CONFIG_X86_64
OBJECT_FILES_NON_STANDARD_arch/x86_64/world.o := y
endif

# Verify that xnu.ko never calls any Linux kernel symbol other than fki_* and standard module/compiler ABI.
ALLOWED_SYMS := ^(fki_|module_layout|param_ops_|__fentry__|_mcount|__x86_return_thunk|__x86_indirect_thunk_|__stack_chk_fail|__this_module|__cfi_|__ubsan_|__asan_|__warn_printk|__fortify_panic|__put_user|__get_user|__memcpy|__memset)

.PHONY: check-imports
check-imports: xnu.ko
	@bad=$$(nm -u xnu.ko | awk '{print $$NF}' | grep -vE '$(ALLOWED_SYMS)' || true); \
	if [ -n "$$bad" ]; then \
		echo "ERROR: xnu.ko references disallowed Linux symbols:"; \
		echo "$$bad"; \
		exit 1; \
	fi; \
	echo "check-imports: OK (xnu.ko only imports fki_* and module ABI)"
