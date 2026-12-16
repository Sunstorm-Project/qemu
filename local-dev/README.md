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
python3 local-dev/ss20.py --qemu /path/to/qemu-system-sparc /path/to/ss20.rom /path/to/disks
```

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
MBus module ID. QEMU paces execution from ROM and queues a second level-15
cross-call while the first handler is active. When WRPSR unmasks the
level 14 timer, QEMU allows two instructions for the new mask to take
effect. This lets OpenBoot rearm the timer during CPU calibration.
Execution from RAM still
uses multithreaded TCG. The default reset behavior stays unchanged.

The launcher checks the SHA-256 digest of OpenBoot 2.25 and passes the
original ROM directly to QEMU. It generates temporary NVRAM settings.
The SuperSPARC-II model supports the MXCC register and stream operations
used by Solaris 7. Cache timing is not modeled.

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
