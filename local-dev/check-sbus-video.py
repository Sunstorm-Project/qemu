#!/usr/bin/env python3
"""Verify each Sun board instantiates only the selected framebuffer."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

bios = Path(__file__).resolve().parents[1] / 'pc-bios'
env = os.environ.copy()
for name in ('QEMU_NVRAM_FILE', 'QEMU_SS2_GX_FCODE'):
    env.pop(name, None)


def check(machine, card, expected, extra=()):
    args = [sys.argv[1], '-L', str(bios), '-M', machine, '-bios', str(rom),
            '-S', '-display', 'none', '-audio', 'none', '-net', 'none',
            '-serial', 'none', '-monitor', 'stdio']
    if card:
        args.extend(['-vga', card])
    commands = 'info qtree\n'
    if expected == ['sbus-gx'] and machine in ('SS-2', 'SS-20'):
        addr = 0x1a000000 if machine == 'SS-2' else 0xe20000000
        expected_rom = bios / ('ss2-gx.fc' if machine == 'SS-2' else 'sbus-gx.fc')
        if extra:
            expected_rom = Path(extra[-1].split('=', 1)[1])
        saved = rom.parent / (machine + str(len(extra)) + '.dump')
        commands += f'pmemsave {addr:#x} {expected_rom.stat().st_size} "{saved}"\n'
    else:
        saved = None
    result = subprocess.run([*args, *extra], text=True, env=env, timeout=15,
                            input=commands + 'quit\n', capture_output=True)
    devices = re.findall(r'dev: (sbus-gx|sun-tcx|cgthree),', result.stdout)
    print(machine, card or 'default', devices)
    if saved and (not saved.exists() or saved.read_bytes() != expected_rom.read_bytes()):
        raise SystemExit(f'{machine}: unexpected FCode at {addr:#x}')
    if expected is None:
        if result.returncode != 1 or 'no TCX slot' not in result.stderr:
            raise SystemExit('Expected an unsupported TCX error')
    elif result.returncode or devices != expected:
        raise SystemExit(result.stderr + f'\nExpected {expected}, got {devices}')


with tempfile.TemporaryDirectory() as tmp:
    rom = Path(tmp) / 'test.rom'
    rom.write_bytes(bytes(256 * 1024))
    check('SS-2', 'cg6', ['sbus-gx'])
    check('SS-4', None, ['sun-tcx'])
    check('SS-4', 'cg6', ['sbus-gx'])
    check('SS-20', None, ['sbus-gx'])
    check('SS-20', 'cg3', ['cgthree'])
    check('SS-20', 'none', [])
    check('SS-20', 'tcx', None)
    override = Path(tmp) / 'override.fc'
    override.write_bytes((bios / 'sbus-gx.fc').read_bytes() + bytes(8) + b'override')
    check('SS-20', 'cg6', ['sbus-gx'],
          ['-global', 'sbus-gx.romfile=' + str(override)])
