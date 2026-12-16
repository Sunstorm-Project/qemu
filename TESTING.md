# Solaris SPARC verification

Build `sparc-softmmu` as described in the [README](README.rst). Run these
checks from the source root. The reset test needs local Unix sockets.

```sh
export QEMU_SPARC="$PWD/build/qemu-system-sparc"
python3 local-dev/check-sbus-video.py "$QEMU_SPARC"
python3 local-dev/check-ss20.py "$QEMU_SPARC"
python3 local-dev/check-mxcc.py "$QEMU_SPARC"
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
the MBus grants, then verifies module IDs 8–11. The RT625 probes check the module ID
and cache fields after a PCR write, masked ICCR readback on all four
processors and the direction of a 32-byte block copy. The following
probes cover SMP regressions.

* Delay the secondary by 80 ms before clearing its NVRAM byte, then
  in a separate run delay its final reply. CPU 0 samples the byte after
  marking itself primary. The earlier build read 0xff in both cases.
  Expect 0x00 for the clear and 0x90 for the reply. The interim 0x99
  must not complete discovery. With two silent secondaries, check
  that the primary continues after one shared second. The SLAVIO
  counter must measure at least 0.8 s and less than 1.8 s.
* Run a copy of the synthetic ROM from RAM on all four SuperSPARC-II
  CPUs at PIL 0. Use the SLAVIO counter to measure 524,288 iterations of
  a three-instruction loop. The 10 MIPS pacing target gives about 157 ms.
  Allow a lower bound of 100 ms for every CPU. Previously CPU 0 took
  166 ms and CPUs 1–3 took 2–3 ms. On the fixed build all four took
  165–167 ms. This exercises the same path as a Solaris firmware call
  that migrates to a secondary CPU.
* Switch context tables on three secondaries while CPU 0 runs loops
  of 8,192 and 98,304 iterations in firmware. Check that each secondary
  sees the flag set by the caller in its return delay slot. With only
  the pacing fix, the register values were [8, 0, 0, 0]. The expected
  result is [8, 1, 1, 1].
* Repeat with one secondary and a caller that returns into a register
  window wrapper in RAM. Wait 8 ms and then, in a separate run, 160 ms
  before setting the flag and executing RESTORE. Releasing on the
  change of mapping alone gave [8, 0] on macOS. The 100 ms wall-clock
  limit also gave [8, 0] in the longer test. Both must give [8, 1].
* Loop forever in the wrapper without executing RESTORE. Sample the
  SLAVIO timer around the context table write on the secondary. Check
  that the secondary progresses after the one-second fallback, allowing
  200 ms of sampling tolerance on the lower bound.
* Raise software interrupt 10 on each CPU at PIL 10 and lower PIL to 9
  without changing the interrupt line. All four handlers must record
  PC 0x44. This checks masked delivery after removing the global lock
  from SS-20 SMP priority changes.
* Check all four CPUs against the [SuperSPARC II addendum](https://www.ele.uva.es/~jesman/BigSeti/ftp/Microprocesadores/SPARC/STP1021UG.pdf),
  Table A-51. The later SM40 and SM61 report PSR high byte 0x40 and
  MMU version 1. The earlier SM40 reports 0x41 and version 0. Only
  the two SM40s have the direct MBus bit set in this test. With PSR
  high byte 0x44, the SM61 hit a fatal data access trap in Solaris 7.
* Load an unmapped user text word using ASI 8, then jump to the same
  address in another boot. The load must enter the data fault vector
  (9) while execution enters the instruction fault vector (1). Both
  previously took trap 1. The archived Solaris Java panic occurred on
  an ASI 8 load in a kernel routine reading user text.
* With soft interrupt 14 pending, lowering PIL must allow two instructions
  before the handler saves PC 0x20. The following loop must remain
  interruptible.
* A user store to virtual address 0x380 must walk the page table even
  when the cache overlay is empty. Check for both accessed and modified
  bits in the L1 entry (0x6e). Before the fix only accessed was set
  (0x2e), despite the completed store.

The SS-2 tests cover reset, cache, SCSI, GX drawing and codec behavior.

## SS-20 MXCC

`check-mxcc.py` uses synthetic firmware and single-threaded TCG with
one virtual nanosecond per instruction. Each guest marks completion in
%g1 before QMP samples CPU 0. This prevents a slow startup from passing
a zero-value check. The four-instruction poll loop resolves delays to
within 4 ns. The observed cold and repeated 32-byte reads were as follows.

| Module | Module / MBus MHz | Cold read | Repeated read |
| --- | --- | --- | --- |
| SM51 | 50 / 40 | 544 ns | 120 ns |
| SM61 501-2571 | 60 / 40 | 524 ns | 100 ns |
| SuperSPARC-II | 75 / 50 | 420 ns | 80 ns |

The [module table](https://cartman.ipv7.net/mirror/sun/mbus.sunhelp.org/modules/index.htm)
informs the frequency choices. The model charges four module clocks
for a critical word, six for a full refill and seven for a full write.
It estimates 17 MBus clocks per memory transfer, including each owned
sector displaced on a conflict. This extrapolates from the older
40 MHz example in [Sun Performance Tuning Overview](https://www.dcs.ed.ac.uk/home/rah/Resources/Sun/SunPerfOvDec92.pdf#page=61),
pp. 57–61. These tests verify the implemented estimates. Physical SS20
latency, DMA coherence and MBus contention remain uncalibrated.

The probes cover cacheable and uncached access, I-cache and D-cache flushes,
adjacent sectors, prefetch bounds, read filtering, counter freeze,
stream alignment, copy ordering and peer invalidation. They also
check tag state, writeback time and readiness through both local ASI 2
and the MBus slot. Direct MBus models 40, 40-v2, 50 and 60 must leave
the destination and controller registers untouched. See the
[Sun-4M specification](https://www.netbsd.org/~mrg/Sun4M_SystemArchitecture_edited2.pdf#page=117),
revision 50, sections B.III.2.3 and B.III.5.4.

To sample Solaris, use `xp /2wx 0xff8c00300` at the QEMU monitor.
The first word counts misses and the second counts references. Replace
the module ID 8 with 9, a and b for the other CPUs. The control word
at `0xff8c00a04` read 0x3c on the tested MXCC modules. Instruction
fetches are sampled at translated block entries and 32-byte boundaries.
The model batches ordinary access costs in 50 microsecond intervals.
Stream data moves immediately and the ready bit reflects the deadline.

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
  to check repeated diskless boots. Repeat with
  `--cpu Ross-HyperSparc-RT625 --runs 8` to verify the RT625 banner.
  Use `--runs 18 --parallel 6` to stress startup. The script flags a stall or
  incorrect CPU count. A banner alone cannot verify Solaris startup.
  Then follow the [launcher guide](local-dev/README.md#sparcstation-20-mp).
  Check the firmware CPU count before continuing. In Solaris 7, use
  `psrinfo`, `ls -l /dev/fbs/cgsix0` and `mpstat 2 7`. For load tests,
  start four compute workers, bind one to each CPU with `pbind -b`,
  confirm bindings with `pbind -q`, then stop the workers. Check host
  process CPU time separately from the guest utilization counters.

### SS-20 results on Apple Silicon

With the stock 2.25 ROM, the RT625 three-CPU control reported three
processors. All eight sequential four-CPU boots reported four RT625s.
In an earlier stress test with six concurrent guests and a 25-second
banner deadline, SuperSPARC-II reached four CPUs in 13 of 18 boots
before the timer and ROM pacing changes and 18 of 18 afterward.
HyperSPARC reached four CPUs in 17 of 18 boots. One timed out.
After extending pacing to the boot CPU's RAM copy of the firmware,
both models passed their three-CPU controls and 18 of 18 four-CPU
boots with six concurrent guests and the standard 45-second deadline.

With caller pacing on all CPUs and the bounded handoff, 8 of 8
initial SuperSPARC-II Solaris cold boots in parallel pairs reported
processors 0 through 3 online. A final pair overlapping a CDE test
had one success and one 210-second timeout after the hostname message.
The initial build passed 18 of 18 diskless boots at
six-way concurrency. With four additional Solaris guests running, one
of another 18 diskless boots reported only three CPUs. In a separate
four-way Solaris run all guests reached the hostname message but none
reached psrinfo within 210 seconds. Repeating with a 330-second
deadline also yielded four timeouts, with changing kernel PCs.
Keep firmware enumeration, Solaris startup and workload tests separate.

After tracking the wrapper return and reducing contention on priority
changes and idle polling, two batches of four simultaneous SuperSPARC-II
Solaris boots passed (8 of 8, 97.7–118.0 seconds, 180-second deadline).
Each guest had 512 MiB and private overlays. All four processors had to
be online in psrinfo before the first worker binding. In a separate
boot, all four bound workers ran concurrently for six busy samples,
averaging 3.43 host cores before a clean sync and halt. The three-CPU
firmware control and all 18 four-CPU diskless boots passed at six-way
concurrency. These runs used the unmodified OpenBoot 2.25 image.

With the instruction-counted handoff, four simultaneous cold boots
reported all CPUs online in 125.6–127.2 seconds. Four more guests
started 12 seconds apart while a translated Linux host was also
running the Solaris test. All four passed the binding checks, recorded
six samples with all CPUs busy and returned to OpenBoot after sync
in 140.1–157.3 seconds. Each guest ran on its own temporary overlays.
Another Solaris boot overlapped the three-CPU control and 18 diskless
boots at six-way concurrency. All banners had the requested count.
Solaris completed the bound worker test with six busy samples and
3.46 host cores on average, then synced and halted.
Timing varies with host load. These batches do not establish a failure
rate for other hosts or workloads.

The [SM40 revision guide](https://cartman.ipv7.net/mirror/sun/mbus.sunhelp.org/misc/genconf.htm)
distinguishes the early 2.x and later 3.x modules. With the earlier
revision, OpenBoot counted four processors and Solaris 7 explicitly
disabled MP, leaving only CPU 0 online. The later revision ran four
bound workers without an MXCC. In one concurrent batch the later SM40,
SM51, SM61 and SuperSPARC-II all booted Solaris 7, reported CPUs 0–3
online, passed the bound worker checks and halted cleanly in 173–235
seconds. Each MXCC module recorded its own references and misses.

In an overlapping retest one SM40 reached the hostname message and
timed out after 240 seconds. A separate SuperSPARC-II diskless series
reported four CPUs in 7 of 8 runs and two in the remaining run. After
the MBus instruction-counting fix, each model passed its three-CPU
control and 8 of 8 four-CPU diskless boots at four-way concurrency.
Four more SM40 Solaris cold boots in parallel pairs completed the
bound worker tests and halted in 64.3–82.5 seconds. The earlier
failures occurred under multithreaded TCG without instruction counting.
The following tests isolate a firmware miscount. The later Solaris
hostname timeout remains unexplained.

### OpenBoot CPU discovery

A diagnostic build traced ASI 0x2f byte accesses to NVRAM offsets
0x0f through 0x12. With CPU 2 delayed by 50 ms, CPU 0 wrote 0xff to
offset 0x11 about 8 ms before CPU 2 cleared it. The secondary then
polled a zero byte at PC 0x266fc. In a different ordering a secondary
cleared its byte in time but failed to publish 0x90 before discovery
ended. Both paths left the stock ROM reporting fewer CPUs.

A local TCG test plugin paused CPU 2 once on entry to a translated
block. At PC 0x26528 the delays were 50, 200 and 800 ms. At 0x55d54
and 0xffd56184 they were 50, 100 and 500 ms. Repeat each site once
with CPUs 2 and 3 both delayed 200 ms. Require the plugin to confirm
each requested delay and the serial banner to show four processors.
The test PCs are specific to this ROM and used only by the test plugin.

The same 12-case series passed 5 of 12 on the previous build and 12 of
12 after the two mailbox waits and the secondary polling change. The
previous build reported only two processors with both final replies
delayed. Both builds passed an ordinary three-CPU control and 24 of 24
four-CPU diskless boots with six at a time while two SM40 Solaris guests
ran the workload through halt. Three VM pauses of 1.2 s during the
synthetic clear test stopped CPU 0 at the uncommitted store. CPU 0
retried after resume and read zero in all three tests. When the plugin
delayed CPU 2 by 2.2 seconds before the final reply, the one-second
guard expired and OpenBoot reported three processors. The controller
does not manufacture an acknowledgment for an absent peer.

### Earlier RT625 and SuperSPARC-II desktop checks

In separate Solaris 7 runs with private disk overlays, RT625 and
SuperSPARC-II reported four online processors. With one worker bound to each CPU,
all four were busy for six samples. QEMU process CPU time divided
by wall time averaged 3.38 host cores for RT625 and 2.60 for
SuperSPARC-II. Another guest was booting during the latter test.
Both guests synced their disks and returned to OpenBoot.
These measurements indicate concurrency. They do not compare guest
instruction throughput or establish hardware clock rates.

With four CPUs online, both models reached CDE on GX and rendered the
HotJava 1.0.2 welcome page under Java 1.1.7. To repeat, use an isolated
desktop overlay, check `psrinfo`, then run `java -version` and
`/usr/dt/bin/hotjava` in a terminal. Verify the local welcome page
renders its graphics and links. The test needs no network access.

## Known limits

Stock OpenBoot 2.25 can stall during multiprocessor timer calibration
before displaying the banner. In repeated cold boots the firmware
sometimes enumerated three CPUs, including on a busy host. Solaris can
also time out starting a secondary. Check for all four CPUs in Solaris
before measuring performance. Host scheduling determines core placement.

The CDE demo disables registration with `$HOME/.solregis/disable`.
To exercise the original first-login path, use a disposable guest
overlay with the opt-out removed, no network and a fresh session.
Confirm that the HotJava registration applet renders, without submitting
the form. This covers startup only. Other Java workloads are untested.

## Linux x86-64

A headless sparc-softmmu build with GCC 14.2 in a translated x86-64
Linux container on Apple Silicon passed the 27 SS-20 probes, 14 MXCC
probes, SBus video checks and stock 2.25 diskless boots (one three-CPU
control, two four-CPU runs). All 14 MXCC register traces matched the
macOS build. In a separate pre-MXCC run with read-only disk
images and temporary snapshots, Solaris 7 reported four SuperSPARC-II
CPUs online. Four bound workers produced six samples with all four
processors busy. Solaris synced and returned to OpenBoot 165.6 seconds
after launch. This was a translated Linux build and run. Native
x86-64 hosts, Windows builds and physical SPARC machines were untested.

Allow the RAM probes to finish before sampling. On this translated
host the timing loop ran for about 1.2 seconds. The original 98,304
iteration caller outlasted the 100 ms wall-clock bound. Both loop
lengths now pass with the firmware instruction budget. The one-second
fallback can still release a secondary if its caller stalls that long.
