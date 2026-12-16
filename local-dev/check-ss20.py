#!/usr/bin/env python3
"""Check SS20 reset and MBus identities without Solaris or a Sun ROM."""
import os
from pathlib import Path
import re
import select
import struct
import subprocess
import sys
import tempfile
import time


def probe(qemu, rom, machine, cpu='TI-SuperSparc-50', reg=4,
          shadow=False, cpus=4):
    args = [qemu, '-M', machine, '-cpu', cpu, '-smp', str(cpus),
            '-accel', 'tcg,thread=multi', '-bios', str(rom), '-display', 'none',
            '-nodefaults', '-net', 'none', '-audio', 'none', '-monitor', 'stdio']
    if shadow:
        image = str(rom).replace(',', ',,')
        args += ['-device', f'loader,file={image},addr=0,force-raw=on']
    env = os.environ.copy()
    env.pop('QEMU_NVRAM_FILE', None)
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True, env=env) as p:
        try:
            # Start timing after monitor initialization. Cold launch can
            # otherwise consume the entire sampling interval on a busy host.
            if os.name == 'posix':
                if not select.select([p.stdout], [], [], 30)[0]:
                    raise SystemExit(f'{machine}: no monitor greeting')
                p.stdout.readline()
            # A translated x86-64 Linux host can take over a second
            # to finish the RAM timing loop. It spins after sampling.
            time.sleep(4 if shadow else 1)
            commands = ''.join(f'cpu {i}\ninfo registers\n'
                               for i in range(cpus))
            out, _ = p.communicate('stop\n' + commands + 'quit\n', timeout=10)
        finally:
            if p.poll() is None:
                p.kill()
    if p.returncode:
        raise SystemExit(f'{machine}: QEMU exited with {p.returncode}')
    values = [int(row.split()[1 + reg], 16) for row in out.splitlines()
              if row.startswith('%l0-7:')]
    print(machine, cpu, values)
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

    # rd %psr, %l4. SuperSPARC 3.x reports implementation 4, version 0.
    ident = release + (0xa9480000, *words[-2:])
    program = struct.pack(f'>{len(ident)}I', *ident)
    rom.write_bytes(program.ljust(512 * 1024, b'\0'))
    models = [('40', 0x40, 0x01000800), ('40-v2', 0x41, 0x00000800),
              ('61', 0x40, 0x01000000)]
    for model, psr, _ in models:
        cpu = 'TI-SuperSparc-' + model
        values = probe(sys.argv[1], rom, smp, cpu)
        if [v >> 24 for v in values] != [psr] * 4:
            raise SystemExit(f'Unexpected {cpu} PSR implementation/version')

    # The two SM40 revisions retain direct MBus mode (MCR bit 11).
    mcr = release + (0xe8800080, *words[-2:])
    program = struct.pack(f'>{len(mcr)}I', *mcr)
    rom.write_bytes(program.ljust(512 * 1024, b'\0'))
    for model, _, version in models:
        cpu = 'TI-SuperSparc-' + model
        values = probe(sys.argv[1], rom, smp, cpu)
        if [v & 0xff000800 for v in values] != [version] * 4:
            raise SystemExit(f'Unexpected {cpu} MMU version or MBus mode')

    # Each CPU raises soft IRQ 10 on its own SLAVIO page, selected
    # by the low two bits of its module ID. At PIL 10 it must stay
    # masked. Lowering PIL to 9 must take the pending interrupt even
    # though the IRQ line has not changed. Save interrupted PC in %l4.
    pending = [*release, *words[:2], 0xa80d2003, 0xa92d200c,
               0x21000000 | (0xf1400000 >> 10), 0xa0040014, 0xa0142008,
               0x81882ae0, 0x23010000, 0xe2a405e0, 0x01000000,
               0x818829e0]
    resume = len(pending) * 4
    pending.extend(words[-2:])
    pending.extend([0] * (0x1a0 // 4 - len(pending)))
    pending.extend([0xa8100011, *words[-2:]])
    program = struct.pack(f'>{len(pending)}I', *pending)
    rom.write_bytes(program.ljust(512 * 1024, b'\0'))
    if probe(sys.argv[1], rom, smp, 'TI-SuperSparc-II') != [resume] * 4:
        raise SystemExit('Incorrect masked interrupt delivery after WRPSR')

    # Drop boot mode on all CPUs, continuing in an identical RAM copy.
    # Sample the SLAVIO system counter at 0xff1310004 via ASI 0x2f
    # around 524288 iterations of subcc, bne, nop at PIL 0.
    shadow = release + (0xc0a00080, 0x21000000 | (0xf1310000 >> 10),
                        0xa0142004, 0xe28405e0, 0x25000200,
                        0xa4a4a001, 0x12bfffff, 0x01000000,
                        0xe88405e0, 0xa8250011, *words[-2:])
    program = struct.pack(f'>{len(shadow)}I', *shadow)
    rom.write_bytes(program.ljust(512 * 1024, b'\0'))
    elapsed = probe(sys.argv[1], rom, smp, 'TI-SuperSparc-II', shadow=True)
    # At 10 MIPS expect ~157 ms. Allow scheduling and batching slack.
    # The counter increments by 512 every 500 ns and wraps at bit 31.
    for cpu, delta in enumerate(elapsed):
        usec = (delta & 0x7fffffff) // 1024
        if usec < 100000:
            raise SystemExit(f'CPU {cpu}: shadow loop took only {usec} us')

    # Two context tables at 0 and 0x2000 share an identity map at
    # 0x1000. Release the CPUs and branch by module ID.
    prefix = [0xa2102101, 0xe2200000, 0x21000008, 0xe2240000,
              0x21000004, 0xa210206e, 0xe2240000,
              *release, *words[:2], 0xa80d200f, 0x80a52008]
    # At PIL 15 wait for the signal, switch CTPR, sample 0x3004 once.
    wait = [0x81882fe0, 0xa2102001, 0xe2a00080,
            0xe4042000, 0x80a4a000, 0x02bffffe, 0x01000000]
    switch = [0xa6102100, 0xa2102200, 0xe2a4c080]
    secondary = [*wait, *switch, 0xe8042004, *words[-2:]]

    def handoff(caller, peer, cpus):
        code = [*prefix, 0x12800000 | (len(caller) + 2), 0x2100000c,
                *caller, *peer]
        program = struct.pack(f'>{len(code)}I', *code)
        rom.write_bytes(program.ljust(512 * 1024, b'\0'))
        return probe(sys.argv[1], rom, smp, 'TI-SuperSparc-II',
                     shadow=True, cpus=cpus)

    # CPU 0 enables translation, installs a loop at 0x80000, signals
    # its peers at 0x3000 and sets 0x3004 in the return delay slot.
    # The longer loop exceeded 100 ms on a translated Linux host.
    enable = [0x818820e0, 0xa2102001, 0xe2a00080, 0x27000200]
    for count in (8192, 98304):
        caller = [*enable, 0x25042000, 0xe424e000, 0x25004000, 0xe424e004,
                  0xe2242000, 0x25000000 | (count >> 10), 0xa4a4a001,
                  0x12bfffff, 0x01000000, 0x81c4e000, 0xe2242004]
        if handoff(caller, secondary, 4) != [8, 1, 1, 1]:
            raise SystemExit(f'Early release during {count} iterations')

    def windowed(wrapper):
        caller = enable.copy()
        for i, word in enumerate(wrapper):
            caller.extend([0x25000000 | (word >> 10),
                           0xa414a000 | (word & 1023), 0xe424e000 + 4 * i])
        # Set %sp, point %o7 + 8 at 0x80000, retl and signal in the slot.
        return [*caller, 0x9c102500, 0x9e24e008, 0x81c3e008, 0xe2242000]

    # Use one secondary so other callers cannot hide an early release.
    # Read SLAVIO around a delay in the wrapper, set the flag and RESTORE.
    # The longer delay crosses the previous 100 ms wall-clock deadline.
    counter = [0x2b000000 | (0xf1310000 >> 10), 0xaa156004, 0xec8545e0]
    for usec in (8000, 160000):
        wrapper = [*counter, 0x29000000 | usec, 0xee8545e0, 0xae25c016,
                   0x80a5c014, 0x0abffffd, 0x01000000, 0xe2242004,
                   0x81e80000, 0xa8102008, *words[-2:]]
        if handoff(windowed(wrapper), secondary, 2) != [8, 1]:
            raise SystemExit(f'Early release during {usec} us wrapper')

    # OpenBoot uses NVRAM bytes 0x0f and 0x10 for modules 8 and 9.
    # Delay CPU 1 for 80 ms using the SLAVIO counter. CPU 0 must see
    # both the clear before release and the final ack after release.
    # %l2 and %l3 point to the primary and secondary bytes (ASI 0x2f).
    slots = [0x25000000 | (0xf1200000 >> 10), 0xa414a00f, 0xa604a001]
    mark = [0xa2102080, 0xe2ac85e0]  # stba %l1, [%l2] 0x2f
    wake = [0xa21020ff, 0xe2acc5e0]
    sample = [0xe88cc5e0, *words[-2:]]  # lduba [%l3] 0x2f, %l4
    clear = [0xc0acc5e0]
    delay = [*counter, 0x29000000 | 80000, 0xee8545e0, 0xae25c016,
             0x80a5c014, 0x0abffffd, 0x01000000]
    # Use RAM at 0x3000 to start each delay after both CPUs are live.
    signal = [0xa2102001, 0xe2242000]
    receive = [0xe2042000, 0x80a46000, 0x02bffffe, 0x01000000]
    caller = [*slots, *wake, *signal, *mark, *sample]
    peer = [*slots, *receive, *delay, *clear, 0xa8102009, *words[-2:]]
    if handoff(caller, peer, 2) != [0, 9]:
        raise SystemExit('CPU discovery raced the secondary mailbox clear')

    # Enter the identity map, release CPU 1, and sample its response
    # immediately after the second marker. 0x99 is only an interim reply.
    caller = [*slots, *mark, *enable[:3], *wake, *signal, *mark, *sample]
    peer = [*slots, *clear, *receive, 0xa2102099, 0xe2acc5e0,
            *delay, 0xa2102090, 0xe2acc5e0, *sample]
    if handoff(caller, peer, 2) != [0x90, 0x90]:
        raise SystemExit('CPU discovery raced the final mailbox reply')

    # A missing response must not block startup indefinitely. Measure
    # the shared budget with two secondaries that never clear a byte.
    caller = [*slots, *counter, *mark, 0xee8545e0, 0xa825c016, *words[-2:]]
    values = handoff(caller, words[-2:], 3)
    if values[1:] != [9, 10] or not (
            800000 <= (values[0] & 0x7fffffff) // 1024 < 1800000):
        raise SystemExit(f'Unexpected discovery fallback time {values}')

    # Never RESTORE. The secondary must eventually leave the CTPR write.
    # Measure its elapsed time in %l4, distinct from the initial ID 9.
    stuck = windowed([0xa8102008, *words[-2:]])
    timed = [*wait, *counter, *switch, 0xee8545e0, 0xa825c016, *words[-2:]]
    values = handoff(stuck, timed, 2)
    if len(values) != 2 or values[0] != 8 or (
            values[1] & 0x7fffffff) // 1024 < 800000:
        raise SystemExit('Missing or premature fallback for stuck wrapper')

    ross = 'Ross-HyperSparc-RT625'
    # Preserve boot mode while attempting to clear the read-only PCR
    # fields, then write all low ICCR bits and read back ASR31.
    control = release + (0x23000010, 0xe2a00080, 0xe8800080,
                         0xbf802fff, 0xab47c000) + words[-2:]
    # Store 42 at 0x1000, copy to 0x2000 via ASI 0x17, read destination.
    copy = (0x21000004, 0x23000008, 0xa410202a, 0xe4240000,
            0xe2a402e0, 0xe8044000) + words[-2:]
    # Point context 0 at an L1 identity map at 0x1000. Install the
    # continuation in RAM before enabling translation (sta to ASI 4).
    # A user-space store at 0x380 must set the PTE modified bit even
    # when the supervisor instruction fetch already set accessed.
    def mapped_program(follow, handlers=()):
        code = [0xa2102101, 0xe2200000, 0x21000004, 0xa210200e, 0xe2240000]
        count = len(follow) + sum(len(ops) for _, ops in handlers)
        start = 4 * (len(code) + 3 * count + 2)
        for base, ops in [*handlers, (start, follow)]:
            for index, word in enumerate(ops):
                # sethi, or, st
                code.extend([0x23000000 | (word >> 10),
                             0xa2146000 | (word & 1023),
                             0xe2202000 + base + 4 * index])
        code.extend([0xa2102001, 0xe2a00080])
        return code

    # mov 0x380, %l1; sta %l0, [%l1] 0xa; lda [%l0] 0x20, %l4
    loop = words[-2:]
    zero = mapped_program((0xa2102380, 0xe0a44140, 0xe8840400, *loop))

    # Load 0x2000 via bypass, flush the context twice, then store via
    # the user mapping. A stale overlay would hide the PTE modification.
    sweep = mapped_program((0x23000008, 0xe8844400, 0xc0a44260,
                            0xc0a44260, 0xe0a44140, 0xe8840400, *loop))

    # Read an unmapped user text word with LDA (ASI 8), then in a
    # separate boot jump to the same address. The two trap vectors
    # record their trap numbers in %l4 and spin.
    handlers = [(0x10, (0xa8102001, *loop)), (0x90, (0xa8102009, *loop))]
    enable = (0x818820e0, 0x21004000, 0x01000000, 0x01000000)
    load = mapped_program((*enable, 0xe8840100, 0x01000000, *loop), handlers)
    fetch = mapped_program((*enable, 0x81c40000, 0x01000000, *loop), handlers)

    # Mask interrupts and raise soft IRQ 14 via the SS20 interrupt
    # controller at 0xff1400008. Lower PIL to 13 and execute two moves.
    # The trap handler at 0x1e0 copies the interrupted PC from %l1.
    irq = [0x81882fe0, 0x21000000 | (0xf1400000 >> 10), 0xa0142008,
           0x23100000, 0xe2a405e0, 0x81882de0, 0xa8102001, 0xa8102002,
           *words[-2:]]
    irq.extend([0] * (0x1e0 // 4 - len(irq)))
    irq.extend([0xa8100011, *words[-2:]])
    for code, reg, expected in [
        (sweep, 4, [0x6e, 0, 0, 0]),
        (load, 4, [9, 0, 0, 0]),
        (fetch, 4, [1, 0, 0, 0]),
        (irq, 4, [0x20, 0, 0, 0]),
        (zero, 4, [0x6e, 0, 0, 0]),
        (control, 4, [0x17045000 + (i << 15) for i in range(4)]),
        (control, 5, [3] * 4),
        (copy, 4, [42, 0, 0, 0]),
    ]:
        program = struct.pack(f'>{len(code)}I', *code)
        rom.write_bytes(program.ljust(512 * 1024, b'\0'))
        if probe(sys.argv[1], rom, smp, ross, reg) != expected:
            raise SystemExit(f'{ross}: expected {expected}')
