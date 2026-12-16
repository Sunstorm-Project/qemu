#!/usr/bin/env python3
"""Stress the OpenBoot CPU handshake without attaching any guest disks."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

import ss20


def boot(qemu, rom, expected, cpu):
    with tempfile.TemporaryDirectory(prefix='ss20-check-') as d:
        nv, log = (Path(d) / name for name in ('nv', 'serial'))
        nv.write_bytes(ss20.nvram(auto_boot=False))
        args = ss20.board_args(qemu, rom, cpu)
        args[args.index('-smp') + 1] = str(expected)
        args += ['-serial', 'file:' + str(log), '-monitor', 'none']
        with open(Path(d) / 'stderr', 'w+b') as err, subprocess.Popen(
                args, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                stderr=err, env=dict(os.environ, QEMU_NVRAM_FILE=str(nv))) as vm:
            try:
                deadline = time.monotonic() + 45
                while time.monotonic() < deadline and vm.poll() is None:
                    data = log.read_bytes() if log.exists() else b''
                    match = re.search(
                        rb'SPARCstation 20(?: MP)? \((\d+) X ([^)]+)\)', data)
                    if match:
                        if (cpu == "Ross-HyperSparc-RT625" and
                                match[2] != b"RT625"):
                            raise SystemExit(f'Unexpected CPU {match[0]!r}')
                        return int(match[1])
                    time.sleep(0.05)
                err.seek(0)
                print(err.read()[-600:].decode(errors='replace'))
                return 0
            finally:
                if vm.poll() is None:
                    vm.terminate()
                    try:
                        vm.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        vm.kill()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('qemu')
    parser.add_argument('rom', type=Path)
    parser.add_argument('--cpu', choices=ss20.CPU_MODELS,
                        default='TI-SuperSparc-II')
    parser.add_argument('--runs', type=int, default=6)
    parser.add_argument('--parallel', type=int, default=1)
    options = parser.parse_args()
    if options.runs < 1 or options.parallel < 1:
        parser.error('runs and parallel must be positive')
    rom = ss20.stock_rom(options.rom)
    # Check the requested processor count with a smaller configuration.
    count = boot(options.qemu, rom, 3, options.cpu)
    if count != 3:
        raise SystemExit(f'Three-CPU control reported {count}')
    with ThreadPoolExecutor(options.parallel) as pool:
        results = list(pool.map(
            lambda _: boot(options.qemu, rom, 4, options.cpu),
            range(options.runs)))
    print(f'{results.count(4)}/{len(results)} four-CPU banners', results)
    if any(count != 4 for count in results):
        raise SystemExit(1)


if __name__ == '__main__':
    main()
