#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise SS-20 MXCC registers with a synthetic SPARC V8 program."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

SOURCE = 0x01c00100
DEST = 0x01c00200
COUNT = 0x01c00300
CONTROL = 0x01c00a00
NOP = 0x01000000
DONE = 0x53533230


def mov(rd, value):
    return [0x01000000 | rd << 25 | value >> 10,
            0x80102000 | rd << 25 | rd << 14 | (value & 1023)]


def stda(rd, base):
    return 0xc0b80040 | rd << 25 | base << 14


def ldda(rd, base):
    return 0xc0980040 | rd << 25 | base << 14


def store(rd, base, offset=0):
    return 0xc0202000 | rd << 25 | base << 14 | offset


def load(rd, base, offset=0):
    return 0xc0002000 | rd << 25 | base << 14 | offset


def control(bits):
    return [*mov(6, CONTROL), *mov(4, 0), *mov(5, bits), stda(4, 6)]


def stream(base, pa, cacheable=True):
    return [*mov(4, 16 if cacheable else 0), *mov(5, pa), stda(4, base)]


def poll(rd, base):
    # lda (high word), tst, bpos .-8, add 1 in the delay slot.
    return [*mov(rd, 0), 0xc0800040 | 7 << 25 | base << 14,
            0x80900007, 0x1cbffffe, 0x80002001 | rd << 25 | rd << 14]


def qmp(vm, command, **args):
    print(json.dumps({'execute': command, 'arguments': args}),
          file=vm.stdin, flush=True)
    for line in vm.stdout:
        message = json.loads(line)
        if 'error' in message:
            raise RuntimeError(message['error'])
        if 'return' in message:
            return message['return']
    raise EOFError('QEMU exited during probe')


def finish():
    # Mark completion in %g1 so slow hosts cannot pass with reset values.
    return [*mov(1, DONE), 0x10800000, NOP]


def probe(cpu, code, cpus=1):
    code = [*mov(1, SOURCE), *mov(2, DEST), *mov(3, COUNT), *code,
            *finish()]
    image = struct.pack(f'>{len(code)}I', *code)
    with tempfile.TemporaryDirectory() as tmp:
        rom = Path(tmp) / 'synthetic.rom'
        rom.write_bytes(image.ljust(512 * 1024, b'\0'))
        args = [sys.argv[1], '-M', 'SS-20,openboot-smp=on', '-cpu', cpu,
                '-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off',
                '-smp', str(cpus), '-bios', str(rom), '-device',
                f'loader,file={rom},addr=0,force-raw=on', '-nodefaults',
                '-display', 'none', '-net', 'none', '-audio', 'none',
                '-qmp', 'stdio']
        env = os.environ.copy()
        env.pop('QEMU_NVRAM_FILE', None)
        with subprocess.Popen(args, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, text=True, env=env) as vm:
            try:
                qmp(vm, 'qmp_capabilities')
                deadline = time.monotonic() + 15
                while True:
                    out = qmp(vm, 'human-monitor-command',
                              **{'command-line': 'info registers',
                                 'cpu-index': 0})
                    if any(line.startswith('%g0-7:') and
                           int(line.split()[2], 16) == DONE
                           for line in out.splitlines()):
                        break
                    if time.monotonic() >= deadline:
                        raise SystemExit(f'{cpu} probe timed out\n{out}')
                    time.sleep(0.05)
                qmp(vm, 'quit')
                vm.wait(timeout=10)
            finally:
                if vm.poll() is None:
                    vm.kill()
        if vm.returncode:
            raise SystemExit(f'{cpu} QEMU returned {vm.returncode}')
        values = next([int(x, 16) for x in line.split()[1:]]
                      for line in out.splitlines() if line.startswith('%l0-7:'))
        print(cpu, values, flush=True)
        return values


def streams(cpu):
    # Same sector twice, an aligned copy, then a cold adjacent sector.
    return probe(cpu, [
        *control(4), *mov(6, 0x4000), *mov(7, 42), store(7, 6),
        *stream(1, 0x401f), *poll(16, 1),
        *stream(1, 0x4000), *poll(17, 1),
        *stream(2, 0x501f), *poll(18, 2),
        *mov(6, 0x5000), load(19, 6),
        *stream(1, 0x4020), *poll(20, 1),
        ldda(22, 3)])


def memory(ctl, body):
    # Map code at 0 as uncached, data at 16 MiB as cacheable. The ROM
    # and RAM copies match when enabling the MMU and the L1 data cache.
    return [*control(ctl), *mov(6, 0x1000), *mov(7, 0x101), store(7, 0),
            *mov(7, 0x6e), store(7, 6), *mov(7, 0x1000ee), store(7, 6, 4),
            *mov(7, 0x101), 0xcea00080, *mov(6, 0x1000000), *body]


def normal(cpu):
    # Repeated L1 hit, write-through store, D-cache flash clear,
    # L2 hit, second sector, uncached read, conflict and refill.
    return probe(cpu, memory(4, [
        load(7, 6), load(7, 6), ldda(16, 3),
        store(7, 6), 0xc0a006e0, load(7, 6), ldda(18, 3),
        load(7, 6, 32), load(7, 0, 128), ldda(20, 3),
        *mov(7, 0x1100000), load(7, 7), load(7, 6), ldda(22, 3)]))


def ifetch(cpu):
    # Enable the MMU and I-cache with a cacheable identity mapping.
    code = [*control(4), *mov(6, 0x1000), *mov(7, 0x101), store(7, 0),
            *mov(7, 0xee), store(7, 6), *mov(7, 0x201), 0xcea00080]
    # Pad to PC 0x80 accounting for the six-word probe prefix. Branch
    # within this sector twice, clearing the I-cache before the second
    # branch. The final counter read crosses the next sector boundary.
    padding = [NOP] * (32 - 6 - len(code))
    return probe(cpu, [*code, *padding,
                       ldda(16, 3), 0x10800002, NOP, ldda(18, 3),
                       0xc0a006c0, 0x10800002, NOP, ldda(20, 3),
                       ldda(22, 3)])


def prefetch(cpu):
    # PF must stop at 128 bytes. RC excludes writes from both counts.
    return probe(cpu, memory(0x224, [
        load(7, 6), load(7, 6, 32), ldda(16, 3),
        load(7, 6, 96), load(7, 6, 128), ldda(18, 3),
        store(7, 6, 256), ldda(20, 3), load(7, 6, 384), ldda(22, 3)]))


def counters(cpu):
    # Readiness is read-only. A noncacheable stream does not allocate.
    # CRC crossing bit 31 freezes CMC and CRC until reprogrammed.
    return probe(cpu, [
        *control(4), *mov(4, 0xfffffff0), *mov(5, 0x401f), stda(4, 1),
        ldda(16, 1), *poll(20, 1), ldda(18, 1),
        *stream(1, 0x5000, False), *poll(20, 1), ldda(20, 3),
        *mov(4, 42), *mov(5, 0x7fffffff), stda(4, 3),
        *stream(1, 0x6000), *stream(1, 0x7000), ldda(22, 3)])


def interlock(cpu):
    # The second command cannot retire ahead of the first one. Transfer
    # four distinct doublewords, and read back data from both ends.
    return probe(cpu, [
        *control(4), *mov(6, 0x4000),
        *[op for i in range(8) for op in [*mov(7, i + 1), store(7, 6, i * 4)]],
        *stream(1, 0x4000), *stream(2, 0x5000), *poll(16, 2),
        *mov(6, 0x5000), load(17, 6), load(18, 6, 12),
        load(19, 6, 16), load(20, 6, 28), *poll(21, 1), ldda(22, 3)])


def slot(cpu):
    # Poll via both MBus slot 8 (ASI 0x2f) and local ASI 2. Inspect the
    # owned sector, then displace it with a read one MiB higher.
    return probe(cpu, [
        *control(4), *mov(6, 0xf8c00200), *stream(2, 0x4000),
        0xe08185e0, *poll(17, 2), 0xe48185e0,
        *mov(6, 0x01804000), ldda(20, 6),
        *stream(1, 0x104000), *poll(19, 1), ldda(22, 3)])


def direct_mbus(cpu):
    # Direct MBus SuperSPARCs must not copy data through a phantom MXCC.
    return probe(cpu, [
        *control(4), *mov(6, 0x4000), *mov(7, 42), store(7, 6),
        *stream(1, 0x4000), *stream(2, 0x5000),
        *mov(6, 0x5000), load(16, 6), ldda(18, 3),
        *mov(6, CONTROL), ldda(20, 6)])


def snoop(cpu):
    # Give both CPUs access to the MBus, then branch by module ID.
    # Signal each other with two flags outside the cacheable test block.
    release = [*mov(7, 0xe0001008), 0xc0a1c5e0, *mov(6, 15), 0xcca1c5e0,
               *mov(7, 0xe0002000), 0xe881c5e0, 0xa80d200f, 0x80a52008]

    def signal(offset):
        return [*mov(6, 0x3000), *mov(7, 1), store(7, 6, offset)]

    def wait(offset):
        # ld, tst, be .-8, nop
        return [*mov(6, 0x3000), load(7, 6, offset), 0x80900007,
                0x02bffffe, NOP]

    reader = [*control(4), *stream(1, 0x4000), *poll(16, 1),
              *signal(0), *wait(4), *stream(1, 0x4000), *poll(17, 1),
              ldda(22, 3), *finish()]
    writer = [*control(4), *wait(0), *stream(2, 0x4000), *poll(16, 2),
              *signal(4)]
    return probe(cpu, [*release, 0x12800000 | (len(reader) + 2), NOP,
                       *reader, *writer], cpus=2)


def check(label, actual, expected):
    if actual != expected:
        raise SystemExit(f'{label} expected {expected}, got {actual}')


if __name__ == '__main__':
    # One nanosecond per instruction, four instructions per polling
    # loop. Allow up to one loop of rounding around the modelled delay.
    for model, module, bus in [('II', 75, 50), ('61', 60, 40), ('51', 50, 40)]:
        values = streams('TI-SuperSparc-' + model)
        check('copy / misses / references', values[3:4] + values[6:],
              [42, 3, 4])
        cold, hit, write = values[:3]
        for loops, ns in [(cold, 6000 / module + 17000 / bus),
                          (hit, 6000 / module),
                          (write, 7000 / module + 17000 / bus)]:
            if abs((loops - 1) * 4 - ns) > 4:
                raise SystemExit(f'{model} expected {ns} ns, got {loops} polls')
        check('adjacent cold sector', values[4], cold)

    cpu = 'TI-SuperSparc-II'
    check('RAM', normal(cpu), [1, 1, 1, 3, 2, 4, 4, 6])
    check('instruction fetch', ifetch(cpu), [2, 2, 2, 2, 2, 3, 3, 4])
    check('prefetch and read filter', prefetch(cpu), [1, 2, 3, 4, 3, 4, 4, 5])
    check('reserved bits and freeze', counters(cpu),
          [16, 0x4000, 0x80000010, 0x4000, 1, 1, 43, 0x80000000])
    values = interlock(cpu)
    check('interlocked copy', values[1:], [1, 4, 5, 8, 1, 2, 2])
    if not 211 <= values[0] <= 215:
        raise SystemExit('Overlapping stream commands completed out of order')
    check('MBus ready, writeback and tag', slot(cpu),
          [16, 109, 0x80000010, 191, 0, 6, 2, 2])
    check('peer invalidation', snoop(cpu)[6:], [2, 2])
    for model in ('40', '40-v2', '50', '60'):
        check('no MXCC', direct_mbus('TI-SuperSparc-' + model), [0] * 8)
