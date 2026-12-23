# xnulinux x86_64 Support (`feat/x86_64-support`)

Hosted Darwin/XNU (`xnu-12377.121.6 / RELEASE_X86_64`) running in Ring 0 on Linux `x86_64` via `fki.ko` (`GPL-2.0-only`) and `xnu.ko` (`APSL-2.0`), with isolated QEMU/KVM testing.

Current state, the rules the code depends on, open problems and notes on real machines: [docs/x86_64-status.md](docs/x86_64-status.md).

## Milestones Achieved

1. **M1.1 & M1.2 — Linux Ring-0 Host Layer & Shadow IDT**
   - Multi-architecture split: `fki-ko/arch/{arm64,x86_64}` and `xnu-ko/arch/{arm64,x86_64}` while keeping `xnu.ko` imports strictly limited to `fki_*` and Linux module ABI (`make -C xnu-ko check-imports`).
   - Shadow IDT (`fki_idt_x86_64.S`) wrapping vectors `0..31` with `MSR_GS_BASE` save/restore via `wrmsr` (never `swapgs` in Ring 0) and `PML4[511]` / `PML4[480]` kernel & physmap windows.

2. **M1.3 — Real PureDarwin XNU `x86_64` Boot (`bsd_init`)**
   - Built `build/kernel-x86_64.macho` from PureDarwin XNU (`xnu-12377.121.6`) with `xnu-patches/x86_64/0001-x86_64-linux64-machine-layer.patch` using `clang`/`ld64.lld` + `mig` on Arch Linux.
   - Booted through `i386_init()`, `pmap_startup()`, `machine_startup()`, `kernel_bootstrap()`, and `bsd_init()` inside QEMU/KVM.

3. **M2 — Zero-Apple-Binary Kernel Collection, All 6 Bridge Kexts & Ring-3 `/sbin/launchd`**
   - Extended `scripts/kclink/` (`macho.py`, `kextld.py`, `kclink.py`) and `scripts/free-kc/` (`layout-x86_64.json`, `mk-template.py`, `kcc.py`, `genspec.py`) to link `x86_64` `MH_FILESET` collections (`build/kc-x86_64.bin`).
   - Ported and compiled 5 open-source Apple/PureDarwin families (`IOStorageFamily`, `HFSEncodings`/`hfs`, `IONetworkingFamily`, `IOHIDFamily`, `IOGraphicsFamily`) alongside `corecrypto` (mbedTLS), `amfi`, and `pthread`.
   - Compiled and linked all 6 bridge kexts (`XnuCPU`, `XnuDisk`, `XnuDrm`, `XnuEthernet`, `XnuInput`, `XnuDisplay`) with **`0 problem slots`** in `kclink` vtable verification.
   - Implemented Ring-3 `IRETQ` / `SYSCALL` transition (`fki_x86_run_user` + `linux64_x86_return_to_user`), mounted an HFS+ root disk (`build/puredarwin-x86_64.img`), and executed `/sbin/launchd` (`tests/x86_64/pd_launchd_smoke.c`) in Ring 3 printing to `/dev/console` and halting cleanly via `SYS_reboot(RB_HALT)`.

4. **M3 — `xnudrmd` (Venus/VirGL), Shared `1280x800` Framebuffer & Host Input**
   - Built `gpu/xnu-drm/xnudrmd` (`-DXNUDRM_VIRGL` with `virglrenderer 1.3.0`) and verified `make -C gpu/xnu-drm test-virgl` on Intel Iris Xe (`/dev/dri/renderD128`).
   - Wired `/dev/xnu-hostcall` (`LINUX64_CALL_HOSTCALL` -> `fki_hostcall`), `fb_dump`, `input_in` (`LINUX64_CALL_INPUT_READ`), and `fki_net_*` in `xnu-ko/arch/x86_64/xnu_main_x86_64.c`.
   - Exposed `/dev/xnufb` from `kexts/XnuDisplay/XnuDisplay_x86_64.cpp` backed by the shared `boot_args.Video` `1280x800x4` framebuffer, added `__builtin_setjmp`/`__builtin_longjmp` syscall loop unwinding in `linux64_x86.c`, and verified end-to-end in QEMU/KVM (`fb_dump` = `4,096,000` bytes / `1,024,000` RGBW pixels, `input_in` delivering 32 bytes to `XnuInput`).

5. **M4 — macOS 26 Tahoe (`x86_64`) Real Userland Bring-Up & Live Framebuffer (`fb_dump_ms`)**
   - Added `scripts/x86_64/mk-tahoe-disk-x86_64.sh` (local-only extraction into `.gitignore`d `build/tahoe-x86_64.img`) and `XNU_BOOTARGS` / `XNU_IDLE_MAX` / `KVM_LOGLEVEL` support in `tests/x86_64/kvm_init.c` and `scripts/x86_64/run-kvm-test.sh`.
   - Implemented macOS 26 userland compatibility in `xnu-patches/x86_64/0001-x86_64-linux64-machine-layer.patch`: `lp-sip0`, `linux64_amfi_off()`, `sys_dup3`, `pipe2`, `fchflagsat`, `getumask`, `HW_TARGET` (`MacPro7,1`), UMIP clearing (`X86_CR4_UMIP`) across `fki_x86_run_user`, and `pal_sti()` guard in `user_trap()`.
   - Implemented per-`pmap` `user_as[128]` CR3 address spaces (`xnu_as_nest_x86_64` with `PTE_NESTED` COW un-nesting) and synced `pmap_enter_options`, `pmap_remove_range_options`, `pmap_protect_options`, `pmap_page_protect_options`, `pmap_nest`, `pmap_switch_context`, and `pmap_destroy`.
   - Verified in QEMU/KVM: `libignition` completes, `dyld` maps `/System/Library/dyld/dyld_shared_cache_x86_64`, real `/sbin/launchd` executes boot tasks (`mount`, `sysctl`, `grep`, `bs-data-tasks`, `umount`), and single-user boot (`-s`) reaches the interactive `/bin/bash` prompt cleanly.
   - Added periodic `fb_dump_ms` host kthread (`xnu-fb`) in `xnu-ko/arch/x86_64/xnu_main_x86_64.c` for continuous live framebuffer streaming alongside halt-time flush.

## CPUs

The hosted kernel runs on Intel CPUs from the Core 2 on. CI boots the launchd smoke test on the runner's CPU and on
QEMU's Haswell, SandyBridge, Westmere, Nehalem, Penryn and Conroe models, each one an instruction set short of the one
before it (AVX2, AVX, AES-NI, SSE4.2, SSE4.1); set `QEMU_CPU` to run any of them locally.

- A CPU model that XNU's family table doesn't name gets the nearest family instead of an "Unsupported CPU" panic
  (patch 0013). That covers both the Core 2s before Penryn (Merom, Conroe) and Intel parts newer than the table.
- Tahoe Recovery multi-user (a local disk, see M4) has been booted to the Recovery Assistant window on the SandyBridge,
  Penryn and Conroe models, with no process killed for an unsupported instruction.
- 5-level paging (LA57) works. Linux turns it on wherever the CPU has it (Zen 4 and later, Ice Lake Xeons and later).
  `fki.ko` then finds XNU's windows in the PML4 under PML5[511], and every CR3 XNU runs on is a PML5 whose first and
  last entries point at XNU's PML4. CI boots that case emulated (`QEMU_ACCEL=tcg GUEST_5LEVEL=1` with an `la57` CPU
  model). Its other boots pass `no5lvl` to the guest kernel, so they don't depend on the runner's CPU.
- All of this is QEMU's CPU models on a newer host, not old machines. AMD is untested: under KVM on an Intel host the
  guest keeps Intel's vendor string, and forcing AMD's stops the guest's own Linux before `xnu.ko` loads. The reverse
  does run: on an AMD runner, KVM shows the Intel models with AMD's vendor string, and they boot.

## Build & QEMU/KVM Verification

> **Safety Note:** Never load `fki.ko` or `xnu.ko` on the host machine. All module tests run inside an isolated QEMU/KVM guest via `scripts/x86_64/run-kvm-test.sh`.

Host packages (Ubuntu 24.04; `.github/workflows/x86_64.yml` runs these steps on every push): clang, lld and llvm 21
(apt.llvm.org), `build-essential autoconf automake libtool pkg-config bison flex gawk unifdef tcsh uuid-dev libssl-dev
libxml2-dev zstd cpio qemu-system-x86 hfsprogs parted`. XNU's generators need gawk, not mawk.

```bash
# 1. Build the Mach-O toolchain (cctools-port ld64, MIG) and fetch PureDarwin, all from source at pinned revisions
bash scripts/x86_64/build-toolchain-x86_64.sh

# 2. Build the XNU x86_64 kernel
bash scripts/x86_64/build-xnu-x86_64.sh

# 3. Build open-source Kernel Collection + all 6 bridge kexts
bash scripts/x86_64/build-kc-x86_64.sh

# 4. Fetch the guest's kernel (a pinned Ubuntu kernel, unpacked under build/; the guest boots it and the modules are
#    built against its headers). Without these variables, the scripts use the host's /boot/vmlinuz-linux and modules.
eval "$(bash scripts/x86_64/guest-kernel.sh)"; export GUEST_KERNEL GUEST_KDIR GUEST_MODULES

# 5. Build minimal HFS+ root disk with Ring-3 /sbin/launchd smoke binary
bash scripts/x86_64/mk-puredarwin-disk-x86_64.sh

# 6. Verify xnu.ko symbol imports & boot in QEMU/KVM
KERNEL_IMAGE=build/kc-x86_64.bin DISK_IMAGE=build/puredarwin-x86_64.img bash scripts/x86_64/run-kvm-test.sh
```
