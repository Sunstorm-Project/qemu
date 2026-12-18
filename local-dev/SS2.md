# SPARCstation 2 lab

This experimental SS-2 board targets Solaris 2.5.1 on sun4c. It is separate
from the Solaris 7 sun4m profile. Build with configure --target-list=sparc-softmmu --enable-sdl
and ninja qemu-system-sparc. Run the following from the source root with
absolute paths to your private media. Use a new disk and unique MAC per VM.

```sh
export QEMU_SPARC="$PWD/build/qemu-system-sparc"
python3 local-dev/ss2-smoke.py
export SS2_ROM=/path/to/ss2-29.rom
export SS2_ISO=/path/to/solaris251-sparc.iso
export SS2_DISK="$PWD/ss2.qcow2"
export QEMU_NVRAM_FILE="$PWD/ss2.nv"
test ! -e "$SS2_DISK" && qemu-img create -f qcow2 "$SS2_DISK" 1G
python3 local-dev/ss2-nvram.py /path/to/mame/sun4_75/timekpr "$QEMU_NVRAM_FILE"
bash local-dev/ss2.sh
```

Use a 2048-byte MAME sun4_75 seed initialized with v29 and default disk
boot settings. The helper assumes this layout. The tested PROM SHA-1 is
ef26afafa2800b8e2e5e994b3a76ca17ce1314b1. QEMU imports the first 2040
bytes at startup. By default the seed is read-only.
To persist changes on VM stop, point QEMU_NVRAM_FILE at a private writable
copy and export QEMU_SS2_SAVE_NVRAM=1. Never share it between running VMs. No vendor ROM,
NVRAM, installation media or installed disk is included.

OpenBoot normally starts the configured device after POST. At a > prompt enter `b cdrom -v`. Select VT100, standalone, no name
service and Developer System Support. For an unlabeled new disk the
installer may drop to a shell. Run `format`, verify the only disk is
c0t3d0 (target 3), select 0, confirm labeling, quit, then run `suninstall`.
The CD is target 6 with 512-byte sectors and SCSI-2 mode pages.
For the first switch from CD to disk, halt cleanly and remove SS2_ISO.
Generate a new NVRAM file with the same seed and MAC and add `--boot disk`
to the ss2-nvram.py command. Set QEMU_NVRAM_FILE to the new file.
Subsequent Solaris `reboot` commands can run inside the same QEMU process.

The wrapper defaults to a disconnected onboard LANCE. For isolated testing
use the IDPROM MAC and no forwarding rules.

```sh
bash local-dev/ss2.sh -nic user,id=ssnet,model=lance,restrict=on,mac=02:00:20:12:34:56
```

For the optional 1152×900 GX console, run
`SS2_DISPLAY=sdl bash local-dev/ss2.sh -vga cg6 -L "$PWD/pc-bios"`.
The bundled SS-2 GX FCode is separate from the SS-20 version.
The serial installer works without FCode. To rebuild the SS-2 image
and use the legacy override for the smoke test or launcher, run

```sh
toke -o ss2-gx.fc hw/display/ss2-gx.fth
export QEMU_SS2_GX_FCODE="$PWD/ss2-gx.fc"
python3 local-dev/ss2-smoke.py
SS2_DISPLAY=sdl bash local-dev/ss2.sh
```

The smoke test uses synthetic firmware and checks ESP reads across
noncontiguous DVMA pages. With FCode it also checks GX identification,
palette, drawing, blitting and font writes. The GX firmware console has
rendered the OpenBoot banner. Xsun has reached the CDE login screen and desktop. Full acceleration remains unverified.

## POST and reset regression

Run `python3 local-dev/ss2-reset-test.py` with QEMU_SPARC set to exercise
both timers, interrupt masks, SCSI DMA, AUXIO, parity and RAM retention
without a vendor ROM.

Set SS2_ROM, QEMU_NVRAM_FILE and QEMU_SPARC as above. Run
`python3 local-dev/ss2-post-test.py` to check a cold start and two QMP
resets. The test waits for a fresh OpenBoot banner and boot attempt on
each pass and attaches no disk. It verifies both timer interrupts in
the CPU trace and the installed memory in each banner. Run with
`--ram 16` and `--ram 32` to exercise empty onboard banks as well as
the default 64 MiB configuration. Unpopulated banks in the onboard
window ignore writes and return all ones during memory sizing.
The serial-only console can report missing
keyboard and screen devices. A POST failure or unexpected trap fails the test.

The 64 KiB virtual cache has 32-byte lines. The synthetic smoke test checks
tag allocation, diagnostic data, byte write-through, a virtual hit after PTE
invalidation and page flush.

Run `python3 local-dev/ss2-ifetch-test.py` to exercise instruction fetch
without a vendor ROM. The test rewrites one instruction through the VAC
diagnostic port at routine entry, inside a block and in a return delay slot.
It checks that disabling the cache reveals the original RAM word, enabling
it restores the edited instruction and flushing the line discards the edit.

On mapped cacheable RAM the SS2 checks the current instruction against
the translated code before executing it. A mismatch returns to dispatch
with PC and nPC restored. The differing cache word becomes part of the
translation key for a single instruction. This also covers direct jumps
between previously translated blocks.

PROM timing approximates firmware bus latency.
Use the default TCG clock for validation. Explicit icount settings take
control of timing and can change firmware polling results.

No Sunstorm packages have been qualified for this platform.

## Disk boot verification

With the probe model enabled, Solaris 2.5.1 completed device configuration
and reached multiuser console login. The installed system reported
`SunOS sst-ss2 5.5.1 Generic sun4c sparc SUNW,Sun_4_75`.
Root mounted from c0t3d0s0. With the restricted backend above the following
commands established two-way connectivity to the QEMU gateway for this boot.

```sh
ifconfig le0 10.0.2.15 netmask 255.255.255.0 up
ping 10.0.2.2 3
```

The guest returned `10.0.2.2 is alive`. No host forwarding, external routing
or persistent guest network configuration was needed for this check.

## Audio

The launcher defaults to `-audio driver=sdl`, matching the SS-4 launcher.
Use `SS2_AUDIO=none` on headless hosts without an accessible audio device.
For file capture use `SS2_AUDIO=wav,path=ss2.wav,out.frequency=8000,out.channels=2`.
The chip supplies 8 kHz mono. Stereo host output avoids double gain when
the QEMU mixer sums left and right into a single output channel.
Without an audio backend the guest can still service the codec interrupts.

The Am79C30 uses PIL 13 and accepts G.711 µ-law and A-law samples. The
playback path supports mute. Recording returns silence. Programmable gain,
tone generation and ISDN are not implemented.

Run `python3 local-dev/ss2-audio-test.py` with QEMU_SPARC set to check
interrupt timing and PCM without Solaris. For the installed guest, use
the stereo WAV settings above and run the following in an empty guest
directory. This is a 1 kHz test tone. Use file output to avoid a loud tone.

```sh
/usr/bin/printf '\377\237\217\237\377\037\017\037' >wave
for i in 1 2 3 4 5 6 7 8 9 10; do cat wave wave >w; mv w wave; done
cat wave >/dev/audio
```

After a clean guest halt and monitor quit, run
`python3 local-dev/ss2-check-tone.py ss2.wav verified.wav`. This checks all
8192 sample pairs and writes a separate WAV with finalized RIFF lengths.
The first test with the register-only device blocked on close. Solaris
completed the same write with the codec enabled. File playback passed.
The test session exposed no host output devices to SDL. Real-time speaker performance remains unverified.

To exercise the same SDL backend without speakers, use
`SDL_AUDIODRIVER=disk SDL_DISKAUDIOFILE="$PWD/out.raw" bash local-dev/ss2.sh`.
The SDL disk driver records continuous silence while idle, so stop the
guest after the test. Its default host format here is 44100 Hz signed
16-bit stereo. Unlike the 8 kHz WAV check, this output is resampled.
The codec buffers 32 ms before starting playback, flushes shorter clips
on guest stop, and limits delayed interrupt requests to 256 samples.

## CDE 1.0.2 on the SPARC Desktop 1.1 CD

The Solaris 2.5.1 Developer System Support installation includes OpenWindows,
Xsun and SUNWdtcor. The separate desktop CD supplies the login manager.
Start with a cleanly halted private copy of the installed disk. Set SS2_ISO
to the Desktop 1.1 disc, leave QEMU_SS2_GX_FCODE unset for serial login
and boot the disk. Verify the CD and the space on /export/home first.
The lab's default /usr partition only had 30 MB free.

```sh
cd /cdrom/cdrom0/CDE/sparc
./install-cde -loc /export/home/cde -dev
ls -ld /usr/dt /etc/rc2.d/S99dtlogin /usr/dt/bin/dtlogin
ldd /usr/dt/bin/dtlogin
pkginfo -l SUNWdtbas
cd /
halt
```

Sun's installer installed 20 packages, created the /usr/dt link to
/export/home/cde and enabled dtlogin. Keep that filesystem mounted at
startup. After halt, quit QEMU, unset SS2_ISO and enable the GX FCode as described above.
At the graphical OpenBoot prompt use `b disk -rv` for initial device
reconfiguration. Solaris identified cgsix0 in SBus slot 1, revision 8,
1152x900 with 1 MB of framebuffer memory.
