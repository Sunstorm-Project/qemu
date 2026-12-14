# SPARCstation 2 lab

This experimental SS-2 board targets Solaris 2.5.1 on sun4c. It is separate
from the Solaris 7 sun4m profile. Build with configure --target-list=sparc-softmmu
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
bytes at startup. Changes inside OpenBoot do not persist. No vendor ROM,
NVRAM, installation media or installed disk is included.

At the > prompt enter `b cdrom -v`. Select VT100, standalone, no name
service and Developer System Support. For an unlabeled new disk the
installer may drop to a shell. Run `format`, verify the only disk is
c0t3d0 (target 3), select 0, confirm labeling, quit, then run `suninstall`.
The CD is target 6 with 512-byte sectors and SCSI-2 mode pages.
Choose no reboot. Halt cleanly and start a fresh process for `b disk -v`.

The wrapper defaults to a disconnected onboard LANCE. For isolated testing
use the IDPROM MAC and no forwarding rules.

```sh
bash local-dev/ss2.sh -nic user,id=ssnet,model=lance,restrict=on,mac=02:00:20:12:34:56
```

For the optional 1152x900 GX console, tokenize the supplied source and select
an available graphical backend. The serial installer works without FCode.

```sh
toke -o sbus-gx.fc hw/display/sbus-gx.fth
export QEMU_SS2_GX_FCODE="$PWD/sbus-gx.fc"
python3 local-dev/ss2-smoke.py
SS2_DISPLAY=gtk bash local-dev/ss2.sh
```

The smoke test uses synthetic firmware and checks ESP reads across
noncontiguous DVMA pages. With FCode it also checks GX identification,
palette, drawing, blitting and font writes. The GX firmware console has
rendered the OpenBoot banner. Xsun and full acceleration remain unverified.

Known limitations include a level 14 POST interrupt failure or cache tag
failure depending on timing, incomplete virtual cache behavior, unreliable
warm reset and incorrect initial clock. Set the date during installation.
The AMD Am79C30 supports register probing only. There is no sample clock,
audio transfer or interrupt generation. No Sunstorm packages
have been qualified for this platform.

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
