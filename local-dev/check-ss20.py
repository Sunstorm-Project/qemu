#!/usr/bin/env python3
"""Check SS20 reset and MBus identities without Solaris or a Sun ROM."""
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import time


def probe(qemu, rom, machine):
    args = [qemu, '-M', machine, '-cpu', 'TI-SuperSparc-50', '-smp', '4',
            '-accel', 'tcg,thread=multi', '-bios', str(rom), '-display', 'none',
            '-nodefaults', '-net', 'none', '-audio', 'none', '-monitor', 'stdio']
    env = os.environ.copy()
    env.pop('QEMU_NVRAM_FILE', None)
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True, env=env) as p:
        try:
            time.sleep(1)
            commands = ''.join(f'cpu {i}\ninfo registers\n' for i in range(4))
            out, _ = p.communicate('stop\n' + commands + 'quit\n', timeout=10)
        finally:
            if p.poll() is None:
                p.kill()
    if p.returncode:
        raise SystemExit(f'{machine}: QEMU exited with {p.returncode}')
    values = [int(row.split()[5], 16) for row in out.splitlines()
              if row.startswith('%l0-7:')]
    print(machine, values)
    return values


with tempfile.TemporaryDirectory() as tmp:
    rom = Path(tmp) / 'probe.bin'
    # sethi %hi(ARBEN), %l4; lda [%l4] ASI_M_CTL, %l4; ba .; nop
    words = (0x29000000 | (0xe0002000 >> 10), 0xe8850000 | (0x2f << 5),
             0x10800000, 0x01000000)
    # Module 8 withdraws then restores the secondary grants at AER.
    # sethi %hi(AER), %l3; or %l3, 8, %l3; sta %g0, [%l3] 0x2f
    # mov 15, %l5; sta %l5, [%l3] 0x2f
    release = (0x27000000 | (0xe0001000 >> 10), 0xa614e008,
               0xc0a4c5e0, 0xaa10200f, 0xeaa4c5e0)
    smp = 'SS-20,openboot-smp=on'
    for machine, code, expected in [
        ('SS-20', release + words, [8, 0, 0, 0]),
        (smp, words, [8, 0, 0, 0]),
        (smp, release + words, [8, 9, 10, 11]),
    ]:
        program = struct.pack(f'>{len(code)}I', *code)
        rom.write_bytes(program.ljust(512 * 1024, b'\0'))
        if probe(sys.argv[1], rom, machine) != expected:
            raise SystemExit(f'{machine}: expected {expected}')
