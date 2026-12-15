#!/usr/bin/env python3
"""Cold boot a prepared three-disk Solaris 7 SS20 guest with OpenBoot 2.25."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile


ROM_SHA256 = '7a0ab6f299dcc6d72a33d119a7d7737ac0910c328ad6ffc68bd2605add1bcb43'


def firmware(path):
    data = bytearray(path.read_bytes())
    if hashlib.sha256(data).hexdigest() != ROM_SHA256:
        raise ValueError("Expected the verified SPARCstation 20 OpenBoot 2.25 ROM")
    # The guest CPUs share a writable trap vector. Concurrent calibration
    # can restore the clock handler while another CPU still expects the
    # calibration handler. Keep PIL 15 and use a fixed delay-loop estimate.
    data[0x5ce76] |= 2
    data[0x5ce80:0x5ce88] = bytes.fromhex('27000050 01000000')
    # OBP's level-15 cross-call saves one frame per CPU. Re-enabling traps
    # before RETT can overwrite that frame with the restore routine itself.
    data[0x55aa0:0x55aa4] = bytes.fromhex('01000000')
    return data


def nvram(auto_boot=True, graphics=False):
    # Configuration offsets and XOR residue measured from this ROM's defaults.
    data = bytearray(0x1ff8)
    data[15:19] = bytes.fromhex('80ffffff')
    data[0x5a8] = 255 if auto_boot else 0
    data[0x5b3] = 7
    data[0x5b7:0x5ba] = bytes.fromhex('012250')
    data[0x5e0] = data[0x5e2] = data[0x7ad] = 255
    for offset, value in [(0x29f, b'disk3'), (0x423, b'net'), (0x5a9, b'fe0123'),
                          (0x5bc, b'9600,8,n,1,-'), (0x5ce, b'9600,8,n,1,-'),
                          (0x769, b'keyboard' if graphics else b'ttya'),
                          (0x78b, b'screen' if graphics else b'ttya')]:
        data[offset] = len(value)
        data[offset + 1:offset + 1 + len(value)] = value
    data[0] = 0xc8
    for byte in data[32:0x7ae]:
        data[0] ^= byte
    # SS20 IDPROM with the same address as the isolated LANCE adapter.
    data[0x1fd8:0x1fe8] = bytes.fromhex('01725254001234560000000012345675')
    return data


def command(qemu, rom, disks, cpu='TI-SuperSparc-II', display='none'):
    bios = Path(__file__).resolve().parents[1] / 'pc-bios'
    if not (bios / 'sbus-gx.fc').is_file():
        raise FileNotFoundError('Missing GX FCode in ' + str(bios))
    args = [str(qemu), '-L', str(bios), '-M', 'SS-20,openboot-smp=on',
            '-vga', 'cg6', '-cpu', cpu,
            '-smp', '4', '-m', '512', '-accel', 'tcg,thread=multi',
            '-bios', str(rom), '-display', display, '-audio', 'none', '-net', 'none']
    for name, target in [('root', 3), ('usr', 4), ('export', 1)]:
        image = (disks / (name + '.qcow2')).resolve(strict=True)
        args += ['-drive', 'file=' + str(image).replace(',', ',,') +
                 ',format=qcow2,if=none,id=' + name,
                 '-device', f'scsi-hd,drive={name},scsi-id={target}']
    return args


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('rom', type=Path)
    parser.add_argument('disks', type=Path, help='writable SS20 guest disk directory')
    parser.add_argument('--qemu', default='qemu-system-sparc')
    parser.add_argument('--prompt', action='store_true', help='stop at the OpenBoot prompt')
    parser.add_argument('--cpu', default='TI-SuperSparc-II',
                        choices=['TI-SuperSparc-' + x for x in ('50', '60', 'II', '51')])
    parser.add_argument('--display', default='none', choices=['none', 'cocoa', 'sdl', 'gtk'])
    parser.add_argument('--snapshot', action='store_true', help='discard disk writes on exit')
    parser.add_argument('--gx-rom', type=Path, help='override the GX FCode file')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        rom = Path(tmp) / 'openboot.bin'
        nv = Path(tmp) / 'nvram.bin'
        rom.write_bytes(firmware(args.rom))
        nv.write_bytes(nvram(not args.prompt, args.display != 'none'))
        cmd = command(args.qemu, rom, args.disks, args.cpu, args.display) + ['-serial', 'mon:stdio']
        if args.snapshot:
            cmd.append('-snapshot')
        if args.gx_rom:
            cmd.extend(['-global', 'sbus-gx.romfile=' + str(args.gx_rom.resolve(strict=True))])
        return subprocess.call(cmd, env=dict(os.environ, QEMU_NVRAM_FILE=str(nv)))


if __name__ == '__main__':
    raise SystemExit(main())
