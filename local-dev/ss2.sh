#!/bin/bash
# Boot an isolated SS-2 experiment. No image creation or ROM modification.
set -eu
: "${SS2_ROM:?Set SS2_ROM to the extracted OpenBoot 2.9 ROM}"
: "${SS2_DISK:?Set SS2_DISK to a private qcow2 disk}"
: "${SS2_ISO:?Set SS2_ISO to the SPARC Solaris 2.5.1 install CD}"
: "${QEMU_NVRAM_FILE:?Set QEMU_NVRAM_FILE to a 2048-byte M48T02 image}"
for f in "$SS2_ROM" "$SS2_DISK" "$SS2_ISO" "$QEMU_NVRAM_FILE"; do
    test -r "$f" || { echo "Cannot read $f" >&2; exit 1; }
done
if [[ -n "${SS2_AUDIO:-}" ]]; then
    set -- -audiodev "$SS2_AUDIO,id=ss2sound" -global am79c30.audiodev=ss2sound "$@"
fi
exec "${QEMU_SPARC:-qemu-system-sparc}" -M SS-2 -m 64M -nodefaults \
    -bios "$SS2_ROM" -rtc clock=vm -no-reboot \
    -display "${SS2_DISPLAY:-none}" -serial "${SS2_SERIAL:-stdio}" \
    -drive "if=none,id=hd,file=$SS2_DISK,format=qcow2" \
    -device scsi-hd,drive=hd,scsi-id=3 \
    -drive "if=none,id=cd,media=cdrom,readonly=on,file=$SS2_ISO,format=raw" \
    -device scsi-cd,drive=cd,scsi-id=6,logical_block_size=512,physical_block_size=512,scsi_version=2,quirk_mode_sense_rom_use_dbd=on \
    "$@"
