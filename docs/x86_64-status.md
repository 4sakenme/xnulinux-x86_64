# x86_64 port: state, internals and open problems

Written 2026-12-22 for `feat/x86_64-support` at `fe983ee`. [README-x86_64.md](../README-x86_64.md) says what the port is and how
to build it. This file is for whoever works on it next: what was seen to work, the rules the code depends on, what is still
broken and what is known about it, and what a real machine needs.

**Everything here was seen in QEMU only.** Nobody has loaded these modules on a real machine as far as this file knows.

## What works

| What | Where it was seen | How to repeat it |
|---|---|---|
| PureDarwin `launchd` in user mode, clean halt | CI, on the runner's CPU and on Haswell, SandyBridge, Westmere, Nehalem, Penryn and Conroe models | step 6 of README-x86_64.md; `QEMU_CPU=Westmere,+invtsc` for a model |
| The same under 5-level paging (LA57) | CI, emulated CPU | `QEMU_ACCEL=tcg GUEST_5LEVEL=1` and a CPU model with `la57` |
| The same on two sockets, 24 threads, up to 96 GB | locally, see "A real machine" | below |
| Tahoe Recovery, single user: `/bin/bash` | locally, needs Apple's Recovery image | `mk-tahoe-disk-x86_64.sh`, boot arguments with `-s` |
| Tahoe Recovery, multi-user: `launchd` and 100+ daemons | locally | the same without `-s` |
| Tahoe Recovery's screen: boot logo, language chooser, Recovery Assistant window, mouse clicks | locally, **with two changes that are not in this repository** (see "IOSurface" and "bluetoothd" below) | |

Boot arguments used for Tahoe: `-v serial=3 debug=0x8 rd=disk0s1 lp-sip0=0xfef amfi_get_out_of_my_way=1`. Without `lp-sip0` the
dyld shared cache is refused ("vnode is not SIP-protected").

## Rules the code depends on

Each of these was a bug once. Breaking one gives crashes far from the cause.

- **GS base only through the MSR.** Linux and XNU both use `%gs` for per-CPU data. The switch and the shadow IDT stubs save and
  load `MSR_GS_BASE` with `rdmsr`/`wrmsr`, never `swapgs`.
- **The CPU number comes from the limit of Linux's segment 0x7b** (`LSL`, as `vgetcpu` does). It works before Nehalem, which has
  no RDTSCP, and without `%gs`. The limit is `node << 12 | cpu`, so it must be masked on a machine with two sockets; all three
  places do. XNU has to keep Linux's GDT for this.
- **The shadow IDT's limit is 0x1000 + CPU number**, one per CPU. macOS reads the CPU number from it (`SIDT`). With Linux's
  0xfff, every daemon looked 32 GB past its heap and died.
- **XCR0 is swapped with the world, also around host calls.** Linux's own code in a host call may use AVX-512 (its random number
  generator does) and faults under XNU's smaller XCR0.
- **FP and SIMD registers are loaded when XNU returns to user mode** (patch 0014) and **kept across Linux code that can sleep**
  (`fki_arch_linux_runs`). XNU loads them lazily, on a `#NM` fault that never comes here. Without both, threads got each
  other's registers: about 5 of 8 Tahoe boots had crashing programs, and 0 of 10 since.
- **The CPU walks the host's page tables, not XNU's.** `boot_x86_64.c` keeps a second copy of every address space. So every change
  XNU makes must be passed on (map, unmap, protect, nest, unnest: 0006), and XNU never sees the modified bit (0007: a writable
  page counts as modified).
- **Two windows share pages.** XNU's 2 MB identity window over the kernel image also covers pages XNU hands out for other
  things. A mapping inside it splits the 2 MB page and maps the page that was asked for; skipping it put two addresses on one page
  and corrupted the heap in half of all boots.
- **An address space's page tables are freed with it.** Before, each process that ended leaked its tables, and the machine
  stopped after two or three minutes.
- **`rbp` is zero at return to user mode** (0004). Otherwise XNU's backtraces run in a circle with interrupts off.
- **Under LA57 every CR3 points at a PML5** whose first and last entries are XNU's PML4; entries 256 to 510 are Linux's.
- **XNU's clock is Linux's.** The loader publishes the measured TSC rate; XNU must not work it out itself (0002).

## The XNU patches (`xnu-patches/x86_64`)

| Patch | What it is for |
|---|---|
| 0001 | The machine layer: entry, traps, pmap calls, timer, console, user mode |
| 0002 | Penryn: use the published TSC rate |
| 0003 | `lp-dump=SECONDS`: list every thread and where it waits |
| 0004 | End the frame chain at return to user mode |
| 0005 | A copy from or to a bad user address returns EFAULT instead of ending the run |
| 0006 | `pmap_unnest` reaches the host's page tables |
| 0007 | Referenced and modified state |
| 0008 | `PMAP_OPTIONS_NOENTER` maps nothing |
| 0009 | Publish the platform's UUID (without it `cfprefsd` hangs) |
| 0010 | Load none of Apple's kernel collections when `kernelmanagerd` asks |
| 0011 | Answer `hw.machine` and `hw.model` (without it `configd` restarts forever) |
| 0012 | A fix in `kalloc`: stop at the end of the list |
| 0013 | A CPU model that isn't in the table gets the nearest family |
| 0014 | Load a thread's FP and SIMD registers at return to user mode |

Kexts that exist only so that Tahoe Recovery gets further: `XnuTmpfs` (a memory file system), `XnuSandbox` (answers the Sandbox
calls as for a process without a sandbox) and `XnuGPUWrangler` (says yes to WindowServer). `XnuSandbox` allows everything: there is
no sandbox here.

## Open problems

**1. Recovery Assistant stays at "Examining volumes…".** Watched for 400 seconds. Seen at the same time, not proven to be the
cause: `fskitd` starts and exits over and over, because the kernel has no `lifs` file system, and
`eligibility.plist` ends in a loop of symbolic links (ELOOP). RecoveryOS Agent never gets as far as
`applicationDidFinishLaunching`. Next step: `lp-dump` at that point, and find out which reply Recovery Assistant waits for.

**2. IOSurface.** WindowServer needs the kernel's `IOSurfaceRoot` and stops without it ("unable to locate IOSurface kernel
service"). Apple's kext is not open source and is only inside the prelinked kernel collection of the Recovery image. For the local test it
was turned back into an object file and linked with ours. That works, but the result is Apple's code and can't be
published. Ways out: a script that does this on the user's own image, the way the arm64 port takes kexts from the user's
install, or a kext of our own that speaks the same protocol.

**3. bluetoothd.** With no Bluetooth hardware, `bluetoothd` never starts listening, and Language Chooser waits for it forever
behind the boot logo. Locally its launchd job was switched off in the disk image. The arm64 port passes the boot argument
`bt-transport-override=10` for the same problem (`scripts/xnulinux-boot.sh`), which may be enough here. **Not tried on x86.**

**4. One CPU.** XNU is told of one CPU and runs on the first one Linux gives it (`cpu_list=N` in `fki.ko` picks another). `xnu.ko`
has a `cpus` option that nothing uses yet. The arrays for more CPUs exist (`xnu_worlds`, `linux64_vint`, `linux64_ipi_pending`,
256 slots).

**5. At most 1 GB for XNU.** `boot_x86_64.c` maps 1 GB of its memory at start. A larger `ram_mb` changes nothing.

**6. AMD.** CI has run on AMD machines, but with Intel models. With AMD's vendor name on an Intel host, the test's own Linux stops
before `xnu.ko` loads. Nothing is known about a real AMD CPU.

**7. Interrupts XNU can't hold off.** A non-maskable interrupt or machine check while XNU runs goes through the shadow IDT
(vectors 2 and 18) to Linux. No test does that on purpose, and a real machine has both.

**8. FRED.** With FRED, the newest Intel CPUs deliver interrupts without the IDT, so the shadow IDT can't work. On such a CPU, start
Linux with `fred=off`. `fki.ko` checks for IBT and refuses, but does not check for FRED. Not tested.

## A real machine

The target people ask for is an older Intel Mac or PC. This was checked in QEMU on 2026-12-22 for a **Mac Pro 5,1 with two
Xeon X5690** (Westmere, 24 threads), with the PureDarwin smoke test. Every row passed:

| Emulated machine | Linux's options | Module options |
|---|---|---|
| 2 sockets, 8 GB | `nokaslr pti=off mem=4G` | `fki.ko carve_base=0x140000000 carve_mb=1024` (as the CI test does) |
| 2 sockets, 8 GB | `nokaslr pti=off cma=1200M` | `fki.ko reserve_mb=1024` |
| 2 sockets, 8 GB, XNU on the second socket | `nokaslr pti=off cma=1200M` | `fki.ko reserve_mb=1024 cpu_list=12` |
| 2 sockets, 96 GB | `nokaslr pti=off cma=1200M` | `fki.ko reserve_mb=1024` |
| 2 sockets, 8 GB, page table isolation on | `nokaslr pti=on cma=1200M` | `fki.ko reserve_mb=1024` |
| 2 sockets, 8 GB, kernel address randomised | `pti=off cma=1200M` | `fki.ko reserve_mb=1024` |

All rows also had `ibt=off no5lvl`, which mean nothing on this CPU.

**Use `cma=` and `reserve_mb`, not `mem=` and `carve_base`.** The CI test keeps Linux below 4 GB and gives XNU the memory above it.
On a real machine Linux would lose all the rest. With `cma=1200M`, Linux sets a movable area aside at start and `fki.ko` takes XNU's memory from
it, and Linux keeps everything else. `reserve_mb` has to be XNU's memory plus 256 MB, and `cma=` a bit more than that. The
guest kernel (Ubuntu 6.17) has `CONFIG_DMA_CMA` on.

**About the last two rows:** these are single boots of a short test. Randomised memory could one day put something of Linux's at
the page-table entry XNU uses (`PML4[480]`), and nobody has checked. Keep `nokaslr` until someone has.

To repeat a row: change `fki_args` in `tests/x86_64/kvm_init.c`, change `-append` in `scripts/x86_64/run-kvm-test.sh`, and add
```
-m 8G -smp 24,sockets=2,cores=6,threads=2 \
-object memory-backend-ram,id=m0,size=4G -object memory-backend-ram,id=m1,size=4G \
-numa node,nodeid=0,cpus=0-11,memdev=m0 -numa node,nodeid=1,cpus=12-23,memdev=m1
```

**What is missing for a real machine**, in the order it will be needed:

1. **A way to try it safely.** A USB stick with its own Linux and no driver for the internal disks, which runs the smoke test and
   saves the log. A crash there can stop the machine, so nothing on it may be mounted.
2. **A screen.** XNU draws into memory, and `xnu.ko` copies that to a file (`fb_dump`, every `fb_dump_ms`). Something has to put it
   on Linux's display. The picture is always 1280x800.
3. **Keyboard and mouse.** `input_in` is a file of evdev records. A small program has to copy them from `/dev/input` to it.
4. **A disk.** `disk=` takes a file or a block device. Use a file.
5. **Network.** `XnuEthernet` and the `fki_net_*` calls exist. They have not been tested with Tahoe.
6. **Graphics.** There is no acceleration. macOS draws with the CPU, whatever card is in the machine.

## Finding faults

- **It hangs:** boot argument `lp-dump=SECONDS` prints every thread's wait and stack. If XNU is not even idle, open QEMU's monitor
  (`QEMU_MONITOR=PATH`) and read the CPU's registers a few times.
- **It crashes sometimes:** boot it 8 to 10 times in a row before believing a fix. The FP register bug and the page-table bugs
  each hit only about half of all boots, and on some CPU models much more often than on others.
- **A program dies in a library:** first suspect registers (FP, `%gs`, XCR0) and pages mapped twice, not the library.
- **A daemon waits forever:** most often a kernel service that isn't there. `IOServiceWaitForMatching` and synchronous XPC have no
  time limit.
- **Mouse and keyboard in the test:** `QEMU_INPUT=PATH` and `tools/hosted/xnu-input.py`.
- **After changing a patch,** build XNU from a clean tree once. Then run the smoke test on `host`, `Westmere` and `Conroe`: they
  differ in XSAVE, RDTSCP and SSE, where most of the CPU trouble was.
