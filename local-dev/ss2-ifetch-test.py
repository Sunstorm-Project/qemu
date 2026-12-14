# SPDX-License-Identifier: GPL-2.0-or-later
"""Test SS2 instruction fetch from the VAC without Sun ROMs."""
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import time


def firmware(index):
    def constant(reg, word):
        return [0x01000000 | reg << 25 | word >> 10,
                0x80102000 | reg << 25 | reg << 14 | (word & 1023)]

    nop = 0x01000000
    # Map page zero to RAM. While in boot mode, fetches still come from ROM.
    boot = constant(1, 0xc0000000) + [0xc2a00080]
    routine = [0x82102001, nop, 0x81c3e008, nop]
    routine[0], routine[index] = routine[index], routine[0]
    main = constant(3, 0x90000800 + index * 4) + constant(4, 0x800)

    def call(slot):
        pc = 0x400 + 4 * len(main)
        # call 0x800; nop; st %g1, [0x900 + slot*4]
        main.extend([0x40000000 | ((0x800 - pc) // 4), nop,
                     0xc2202900 + slot * 4])

    call(0)
    for value in (2, 3):
        # Replace one instruction via ASI_CONTROL, then call
        # the same routine again. The RAM instruction must stay unchanged.
        main.extend(constant(2, 0x82102000 | value))
        main.append(0xc4a0c040)  # sta %g2, [%g3] 2
        call(value - 1)
    # Bypass the cached word, then re-enable the VAC without flushing.
    for slot, enable in ((3, 0x80), (4, 0x90)):
        main.extend([0x82102000 | enable, 0xc2a94040])
        call(slot)
    main.append(0xc0a101a0)  # sta %g0, [%g4] 0xd (flush line)
    call(5)
    main.extend([0x10800000, nop])

    for base, words in ((0x400, main), (0x800, routine)):
        for i, word in enumerate(words):
            boot.extend(constant(2, word))
            boot.append(0xc4202000 | (base + 4 * i))
    boot.extend(constant(5, 0x40000000))
    boot.extend([0x82102090, 0x81c02400, 0xc2a94040])  # Enable in delay slot
    return struct.pack(f">{len(boot)}I", *boot)


def check(rom, index):
    rom.write_bytes(firmware(index))
    env = os.environ.copy()
    for key in ("QEMU_NVRAM_FILE", "QEMU_SS2_SAVE_NVRAM", "QEMU_SS2_GX_FCODE"):
        env.pop(key, None)
    args = [env.get("QEMU_SPARC", "qemu-system-sparc"), "-M", "SS-2",
            "-bios", str(rom), "-nodefaults", "-display", "none",
            "-qtest", "stdio", "-qtest-log", os.devnull]
    with subprocess.Popen(args, env=env, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as vm:
        def read(addr):
            print(f"readl {addr:#x}", file=vm.stdin, flush=True)
            reply = vm.stdout.readline().split()
            assert reply and reply[0] == "OK", reply
            return int(reply[1], 0)

        try:
            deadline = time.monotonic() + 5
            while not read(0x914):
                if time.monotonic() >= deadline:
                    raise TimeoutError("Synthetic routine did not return")
                time.sleep(0.01)
            assert read(0x800 + index * 4) == 0x82102001
            results = [read(addr) for addr in range(0x900, 0x918, 4)]
            assert results == [1, 2, 3, 1, 3, 1], results
            print(f"PASS: routine word {index}, VAC edits, bypass, flush")
        finally:
            if vm.poll() is None:
                vm.terminate()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        # Entry, interior instruction and return delay slot.
        for index in (0, 1, 3):
            check(Path(tmp) / "test.rom", index)
