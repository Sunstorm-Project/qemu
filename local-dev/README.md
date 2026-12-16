# Solaris on emulated SPARC workstations

See the [SS-2 guide](SS2.md) or [SS-20 guide](#sparcstation-20-mp).

## SPARCstation 4 on macOS

## What's here

- `setup.sh` — creates blank SCSI disk images for a fresh install.
- `install.sh` — boots from a Solaris 7 install ISO with the Cocoa
  framebuffer display attached. Used once per fresh install.
- `start.sh` — normal boot / snapshot resume. Three modes:
    - default: cold boot to CDE on the framebuffer
    - `--local`: resume `local-ready` snapshot (CDE + SSH ready)
    - `--ci`: resume `ready` snapshot (serial console, CI mode)
- `dga_test.c` — direct framebuffer access test (open `/dev/fb`,
  mmap, write pixels, FBIOPUTCMAP). Cross-build with
  `sparc-sun-solaris2.7-gcc -O2 -o dga_test dga_test.c`, run as root
  on the guest.

## Dependencies on the sst-build-pipeline sibling

These scripts pull from the sst-build-pipeline (formerly sparc-build-host)
sibling repo for things that don't live here:
- `roms/ss4.bin` — original SS-4 OBP ROM
- `disc-images/sun-solaris-7-install-sparc.iso` — Solaris 7 install media

The scripts find that sibling via `$SST_BUILD_HOST` (env var). If unset,
they probe a few default locations relative to this repo:
  `../../../`  (for the current `<sst-build-pipeline>/libs/qemu-rewind/` layout)
  `../sst-build-pipeline/`
  `../sparc-build-host/`

If none of those are readable, the scripts error with a clear message —
set `SST_BUILD_HOST` explicitly to fix.

The local launchers use the stock SS-4 ROM and initialize OpenBoot NVRAM
in memory. Connect to the serial console for firmware and installation.
Create fresh QEMU 11.1 snapshots before using the snapshot resume modes.
The previous fork used SPARC CPU state version 7, which 11.1 rejects.

## Building qemu-system-sparc

These scripts assume a built `qemu-system-sparc` binary at `bin/qemu-system-sparc`
under this directory. Build it from the qemu-rewind source root:

```
mkdir -p build && cd build
../configure --target-list=sparc-softmmu --enable-sdl --enable-cocoa
make -j$(sysctl -n hw.ncpu) qemu-system-sparc
mkdir -p ../local-dev/bin
cp qemu-system-sparc ../local-dev/bin/
```

`bin/`, `disks/`, `*.bin`, and the binary itself are gitignored.

## SPARCstation 20 MP

Build this fork for `sparc-softmmu` and supply a stock SS20 OpenBoot 2.25
ROM and a writable directory of SS20-compatible Solaris 7 qcow2 disks.
The serial launcher uses SCSI targets 3 (root), 4 (usr), and 1 (export).
By default it cold-boots four TI SuperSPARC-II processors with 512 MiB and multithreaded
TCG. Networking is isolated. Use a private overlay for each disk.

```sh
python3 local-dev/check-ss20.py /path/to/qemu-system-sparc
python3 local-dev/check-mxcc.py /path/to/qemu-system-sparc
python3 local-dev/ss20.py --qemu /path/to/qemu-system-sparc /path/to/ss20.rom /path/to/disks
```

Use `--cpu TI-SuperSparc-40` for the later 3.x SM40. It connects
directly to the MBus and supports multiprocessing in Solaris 7.
The early 2.x revision is available as `--cpu TI-SuperSparc-40-v2`.
Solaris 7 restricts that revision to CPU 0. Use the v2 name for the
old Model 40 identity and cold boot when switching revisions.

Use `--cpu TI-SuperSparc-51` or `--cpu TI-SuperSparc-61` for
SuperSPARC 3.x modules with an MXCC. The default SuperSPARC-II
also has an MXCC. Each module has its own 1 MiB external cache model.
The timing estimates use module and MBus frequencies of 50/40, 60/40
and 75/50 MHz respectively. Firmware MHz readings depend on the host.

Use `--cpu Ross-HyperSparc-RT625` for a four-processor ROSS HyperSPARC
system. Cold boot with `--snapshot` when trying a new CPU on existing disks.
OpenBoot should report `4 X RT625`. The model implements the module ID,
cache control register and block operations used by Solaris. Firmware MHz
estimates depend on host scheduling and do not represent a speed grade.

Add `--prompt` to stop at OpenBoot, for example to enter `boot disk3 -rv`.
Check `psrinfo -v` and `mpstat 2 4` in Solaris. Halt the guest before
exiting QEMU with Ctrl-A then X. Firmware settings are temporary.

With `openboot-smp=on`, the boot processor releases the secondary CPUs
when it restores their MBus arbitration grants. Each CPU sees its own
MBus module ID. During discovery, OpenBoot uses a separate NVRAM byte
for each CPU. Under multithreaded TCG, QEMU lets the secondaries clear
their bytes before the boot CPU sends the wakeup. It then lets them
finish their replies before OpenBoot counts them. Each phase has one
second of virtual time shared across all secondary CPUs. An unresponsive
CPU can still miss discovery. The firmware supplies all mailbox values.

QEMU paces execution from ROM and queues a second level-15 cross-call
while the first handler is active. When WRPSR unmasks the
level 14 timer, QEMU allows two instructions for the new mask to take
effect. This lets OpenBoot rearm the timer during CPU calibration.
OpenBoot also runs startup services from RAM. QEMU compares code at
translation time with the corresponding 64 bytes in the mapped ROM.
For a match, QEMU paces the caller at interrupt level zero. Solaris can
start the next CPU from any online processor. A secondary polling in
shadow firmware at interrupt level 15 can yield for 50 microseconds
after 256 repeats of the same short block. This scheduling heuristic
excludes active cross-calls and pending interrupts.

When a secondary changes the MMU context table after acknowledging
its mailbox, it waits for the caller to leave the same firmware mapping
with traps enabled and PIL back at zero. For a return to a windowed
wrapper, QEMU also waits for the matching stack frame to execute
RESTORE. The wrapper can still have preemption disabled after leaving
firmware. Under multithreaded TCG, a waiting secondary allows a caller
one million paced firmware instructions, about 100 ms at the target
rate. Time off the host CPU does not consume that instruction budget.
A one-second wall-clock limit covers stopped callers and wrappers
that never return. A VM pause interrupts the wait before the context
table write takes effect. The secondary retries the write on resume.

Priority changes on this board use CPU-local state. Pending interrupt
lines are checked against the new mask when the translated block exits.
Solaris polls the run queue even on idle CPUs. Under multithreaded TCG,
repeated drops from PIL 15 to zero with the same stack and return link
can yield the host thread for 50 microseconds every 32 repetitions if
no hard interrupt is pending. This scheduling heuristic can also match
busy kernel loops. The default reset behavior stays unchanged.

The launcher checks the SHA-256 digest of OpenBoot 2.25 and passes the
original ROM directly to QEMU. It generates temporary NVRAM settings.

With OpenBoot SMP, MXCC modules track cache tags, references, misses
and peer invalidations. Stream ready bits follow serial completion
deadlines. RAM transfers execute in program order at issue time.
Ordinary cache delays are batched and only pace a vCPU running ahead
of the model. With `-icount`, the instruction clock drives stream
readiness and ordinary references add no host sleeps. See the
[timing assumptions and tests](../TESTING.md#ss-20-mxcc) for limits.

Use `--display cocoa` on macOS for the SBus GX framebuffer and keyboard.
The launcher selects `-vga cg6` on the SS20. The emulated GX is a
revision 8 CG6 in slot 2 with 1 MiB VRAM and 1152×900 indexed output.
The OpenBoot FCode lives in `pc-bios/sbus-gx.fc`. To rebuild it, run
`toke -o pc-bios/sbus-gx.fc hw/display/sbus-gx.fth` from the source root.
The firmware files under `pc-bios` must remain available beside the source
directories. The serial console is the default. Use `--cpu TI-SuperSparc-50`
for the earlier configuration.

SS4 snapshots cannot resume on this board. On the tested SS4-derived
installation we booted the Solaris maintenance CD, mounted only the private
root overlay and backed up /etc/path_to_inst. To retain controller numbers
we changed the iommu/sbus path from @0,10000000 and @0,10001000 to
@f,e0000000 and @f,e0001000, espdma/esp from @4,8400000 and @4,8800000 to
@f,400000 and @f,800000, and ledma/le from @4,8400010 and @4,8c00000 to
@f,400010 and @f,c00000. A reconfiguration boot then mounted /usr on
c0t4d0s6. Other disk layouts may have different instance assignments.


### Starting CDE

Install the Solaris 7 CG6 driver, Xsun CG6 support and CDE in the guest.
Use a private disk overlay for a reconfiguration boot with `boot disk3 -r`.
Check that `prtconf` lists `cgsix` and `/dev/fbs/cgsix0` exists. Remove
any SS-4-specific TCX startup override from that overlay. If the guest
has a custom Xservers file, use `-dev /dev/fbs/cgsix0` with Xsun.
Use `/usr/dt/bin/dtconfig -e` as guest root to enable graphical login
on subsequent boots. Sign in and select the Common Desktop Environment.

For a temporary run from the source root, use

```sh
python3 local-dev/ss20.py --qemu ./build/qemu-system-sparc --snapshot \
    --display cocoa /path/to/ss20.rom /path/to/disks
```

Leave off `--snapshot` when saving guest configuration changes to your
own writable overlays. The launcher accepts `--gx-rom /path/to/card.fc`
to override just the GX FCode. The SS-2 image uses different interrupt
properties. Do not interchange the two images.

The SS-20 DBRI audio device is unimplemented. The GX configuration
provides a disabled DBRI firmware node so Solaris can discover the
following SBus devices. The GX model implements the indexed display
and drawing operations used by Xsun. It lacks complete TEC and raster
operation support.
