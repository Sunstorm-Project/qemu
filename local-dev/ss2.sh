#!/bin/bash
# Boot an isolated SS-2 experiment. No image creation or ROM modification.
set -eu
: "${SS2_ROM:?Set SS2_ROM to the extracted OpenBoot 2.9 ROM}"
: "${SS2_DISK:?Set SS2_DISK to a private qcow2 disk}"
: "${QEMU_NVRAM_FILE:?Set QEMU_NVRAM_FILE to a 2048-byte M48T02 image}"
for f in "$SS2_ROM" "$SS2_DISK" "$QEMU_NVRAM_FILE"; do
    test -r "$f" || { echo "Cannot read $f" >&2; exit 1; }
done
if [[ -n "${SS2_ISO:-}" ]]; then
    test -r "$SS2_ISO" || { echo "Cannot read $SS2_ISO" >&2; exit 1; }
    set -- -drive "if=none,id=cd,media=cdrom,readonly=on,file=$SS2_ISO,format=raw" \
        -device scsi-cd,drive=cd,scsi-id=6,logical_block_size=512,physical_block_size=512,scsi_version=2,quirk_mode_sense_rom_use_dbd=on \
        "$@"
fi
# Match the SS-4 launcher. Set SS2_AUDIO=none for headless sessions.
set -- -audio "driver=${SS2_AUDIO:-sdl}" "$@"
exec "${QEMU_SPARC:-qemu-system-sparc}" -M SS-2 -m 64M -nodefaults \
    -bios "$SS2_ROM" -rtc clock=vm -no-reboot \
    -display "${SS2_DISPLAY:-none}" -serial "${SS2_SERIAL:-stdio}" \
    -drive "if=none,id=hd,file=$SS2_DISK,format=qcow2" \
    -device scsi-hd,drive=hd,scsi-id=3 \
    "$@"
