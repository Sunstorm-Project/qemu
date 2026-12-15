# Solaris SPARC verification

Build `sparc-softmmu` as described in the [README](README.rst). Run these
checks from the source root. The reset test needs local Unix sockets.

```sh
export QEMU_SPARC="$PWD/build/qemu-system-sparc"
python3 local-dev/check-sbus-video.py "$QEMU_SPARC"
python3 local-dev/check-ss20.py "$QEMU_SPARC"
python3 local-dev/ss2-smoke.py
QEMU_SS2_GX_FCODE="$PWD/pc-bios/ss2-gx.fc" python3 local-dev/ss2-smoke.py
python3 local-dev/ss2-reset-test.py
python3 local-dev/ss2-ifetch-test.py
python3 local-dev/ss2-audio-test.py
```

The video test checks the actual device tree, reads back the mapped GX
PROM bytes on both buses, exercises a private card ROM override and
checks that the SS-20 rejects TCX. The synthetic SS-20 check expects
only the boot processor by default. With OpenBoot SMP it checks the
secondary CPUs stay parked until the primary withdraws and restores
the MBus grants, then verifies module IDs 8–11.
The SS-2 tests cover reset, cache, SCSI, GX drawing and codec behavior.

## Private media checks

* SS-2: follow [SS2.md](local-dev/SS2.md) to prepare a private NVRAM
  seed. Run `python3 local-dev/ss2-post-test.py` with SS2_ROM,
  QEMU_NVRAM_FILE and QEMU_SPARC set. The merged macOS build completed
  one cold POST and two warm resets using OpenBoot 2.9.
* SS-4: boot OpenBoot 2.20 with `-M SS-4,openboot-nvram=on` and
  `-prom-env 'auto-boot?=false'`. Verify the serial console reaches
  the firmware prompt. A complete SS-4 install was not repeated.
* SS-20: run `python3 local-dev/check-ss20-rom.py /path/to/ss20.rom`
  to check the original BIOS path and invalid-ROM rejection. Run
  `python3 local-dev/check-ss20-boot.py "$QEMU_SPARC" /path/to/ss20.rom`
  to check repeated diskless boots. This reports failures on a stall or
  incorrect CPU count. A banner alone cannot verify Solaris startup.
  Then follow the [launcher guide](local-dev/README.md#sparcstation-20-mp).
  Check the firmware CPU count before continuing. In Solaris 7, use
  `psrinfo`, `ls -l /dev/fbs/cgsix0` and `mpstat 2 7`. For load tests,
  start four compute workers, bind one to each CPU with `pbind -b`,
  confirm bindings with `pbind -q`, then stop the workers. Check host
  process CPU time separately from the guest utilization counters.

On Apple Silicon, stock OpenBoot 2.25 reported three CPUs for the
three-CPU control and four CPUs for all eight sequential four-CPU cold
boots. With concurrent test guests, six of eight four-CPU boots reached
the banner within 45 seconds. The other two timed out. An overlapping
Solaris load run also timed out before reaching the workers.

The stock-ROM graphical test reached the CDE front panel on the GX
framebuffer. In a separate run with the graphical test stopped, Solaris 7
reported four online SuperSPARC-II processors. With one worker bound to
each CPU, all four were below 10% idle for six samples. QEMU process CPU
time divided by wall time averaged 3.89 host cores during the load. The
guest synchronized its disks and returned to OpenBoot.

## Known limits

Stock OpenBoot 2.25 can stall during multiprocessor timer calibration
before displaying the banner. In repeated cold boots the firmware
sometimes enumerated three CPUs, including on a busy host. Solaris can
also time out starting a secondary. Check for all four CPUs in Solaris
before measuring performance. Host scheduling determines core placement.
A Solaris 7 first-login session panicked during HotJava startup. The CDE
demonstration uses a dedicated account with Solaris registration disabled
via `$HOME/.solregis/disable`. Java stability is unresolved.

The combined tree was exercised on Apple Silicon. Windows and Linux host
builds and physical workstations were not part of these checks.
