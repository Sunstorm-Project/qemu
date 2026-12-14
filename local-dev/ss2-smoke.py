"""Run SS-2 firmware-independent GX and ESP checks against a built QEMU."""
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import time


def check(qemu, rom, cd):
    args = [qemu, "-M", "SS-2", "-bios", str(rom), "-nodefaults",
            "-display", "none", "-audiodev", "none,id=snd",
            "-global", "am79c30.audiodev=snd", "-qtest", "stdio", "-qtest-log", "/dev/null",
            "-drive", f"if=none,id=cd,readonly=on,file={cd},format=raw",
            "-device", "scsi-cd,drive=cd,scsi-id=6,logical_block_size=512,"
            "physical_block_size=512,scsi_version=2,quirk_mode_sense_rom_use_dbd=on"]
    nvram = rom.with_suffix(".nv")
    nvram.write_bytes(bytes(2040) + b"RTC-KEEP")
    env = dict(os.environ, QEMU_NVRAM_FILE=str(nvram), QEMU_SS2_SAVE_NVRAM="1")
    p = subprocess.Popen(args, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         text=True)

    def command(line):
        print(line, file=p.stdin, flush=True)
        result = p.stdout.readline().split()
        assert result and result[0] == "OK", (line, result)
        return int(result[1], 0) if len(result) > 1 else None

    def write(reg, val):
        command(f"writeb {0x18800000 + 4 * reg:#x} {val}")

    def read(reg):
        return command(f"readb {0x18800000 + 4 * reg:#x}")

    try:
        deadline = time.monotonic() + 5
        while command("readl 0x4000") != 1:
            if time.monotonic() >= deadline:
                raise TimeoutError("SS-2 test firmware did not initialize DVMA")
            time.sleep(0.01)
        assert command("readl 0x4004") == 0x80000
        assert command("readl 0x4008") == 0
        print("PASS: sun4c page flush invalidated a diagnostic VAC tag")
        assert command("readl 0x400c") == 0x280000
        assert command("readl 0x4010") == 0x12345678
        assert command("readl 0x4014") == 0x1234aa78
        assert command("readl 0x4018") == 0x1234aa78
        assert command("readl 0x401c") == 0x1234aa78
        assert command("readl 0x1000") == 0x1234aa78
        print("PASS: VAC allocation, byte write-through and virtual hit")
        # Solaris touches the AMD command port during /devices setup.
        command("writeb 0x17201000 0x21")
        command("writeb 0x17201001 0x42")
        assert command("readb 0x17201000") == 0
        assert command("readb 0x17201001") == 0x42
        print("PASS: Am79C30 idle status and register probe")
        command("writeb 0x120007d9 0x55")
        assert command("readb 0x120007d9") == 0x55
        write(3, 2)
        write(3, 0)
        write(8, 7)
        # Clear initial unit attention with TEST UNIT READY.
        for _ in range(2):
            write(4, 6)
            for _ in range(6):
                write(2, 0)
            write(3, 0x41)
            read(5)
            write(3, 0x11)
            read(5)
            status = read(2)
            read(2)
            write(3, 0x12)
            read(5)
        assert status == 0
        write(4, 6)
        for byte in (0x28, 0, 0, 0, 0, 64, 0, 0, 1, 0):
            write(2, byte)
        write(3, 0x41)
        read(5)
        command("writel 0x18400004 0xff0")
        command("writel 0x18400008 512")
        command("writel 0x18400000 0x2320")
        write(0, 0)
        write(1, 2)
        write(3, 0x90)
        deadline = time.monotonic() + 5
        while command("readl 0x18400004") != 0x11f0:
            if time.monotonic() >= deadline:
                raise TimeoutError("ESP transfer incomplete")
            time.sleep(0.01)
        data = bytes(command(f"readb {a:#x}") for a in
                     [*range(0x1ff0, 0x2000), *range(0x3000, 0x31f0)])
        assert data == bytes(range(256)) * 2
        assert command("readl 0x18400008") == 0
        print("PASS: 512-byte SCSI read across noncontiguous DVMA pages")
        if os.getenv("QEMU_SS2_GX_FCODE"):
            check_gx(command)
    finally:
        p.terminate()
        p.wait(timeout=5)
    saved = nvram.read_bytes()
    assert saved[0x7d9] == 0x55 and saved[2040:] == b"RTC-KEEP"
    print("PASS: NVRAM saved without overwriting RTC bytes")


def check_gx(command):

    def read(offset):
        return command(f'readl {0x1a000000 + offset:#x}')

    def write(offset, value):
        command(f'writel {0x1a000000 + offset:#x} {value:#x}')

    fcode = Path(os.environ["QEMU_SS2_GX_FCODE"]).read_bytes()
    assert read(0) == int.from_bytes(fcode[:4], "big")
    assert read(0x300000) == 0x60800800
    write(0x200000, 0x42000000)
    for color in (10, 30, 0x64):
        write(0x200004, color << 24)
    write(0x200000, 0x42000000)
    assert [read(0x200004) >> 24 for _ in range(3)] == [10, 30, 0x64]

    # Xsun waits for a retrace interrupt when updating the colormap.
    # No display listener or screendump should be needed.
    write(0x301818, 0x420)
    deadline = time.monotonic() + 2
    while not read(0x301818) & 0x10:
        if time.monotonic() >= deadline:
            raise TimeoutError("missing headless GX vertical retrace")
        time.sleep(0.01)
    write(0x301818, 0x410)
    assert read(0x301818) == 0x400
    print("PASS: headless GX retrace interrupt pending and clear")

    def wr(reg, v):
        write(0x700000 + reg, v)
    # Reading DRAW submits indexed geometry with the current clip bounds.
    wr(0x100, 66)
    for xy in [(0, 0), (4, 2)]:
        wr(0x904, xy[1])
        wr(0x900, xy[0])
    assert read(0x700014) == 0
    assert read(0x800000) == read(0x800480) == 0x42424242
    assert read(0x800004) == 0
    for i, (x, y) in enumerate([(0, 0), (3, 0), (4, 2), (7, 2)]):
        wr(0x80 + 16 * i, x)
        wr(0x84 + 16 * i, y)
    assert read(0x700018) == 0
    assert read(0x800904) == 0x42424242
    wr(0x80, 0)
    wr(0x84, 0)
    wr(0x90, 3)
    wr(0x104, 17)
    wr(28, 0xa0000000)
    assert read(0x800000) == 0x42114211
    # Xsun reuses the font port for four packed palette indices.
    wr(0x04, 0x220000)
    wr(0x80, 8)
    wr(0x90, 11)
    wr(0x84, 0)
    wr(0xd0, 4)
    wr(0x1c, 0x12345678)
    wr(0x04, 0)
    wr(0x1c, 0x9abcdef0)
    assert read(0x800008) == 0x12345678
    assert read(0x80000c) == 0x9abcdef0
    # A relative corner specifies width and height from a nonzero origin.
    wr(0x904, 1)
    wr(0x900, 16)
    wr(0x914, 2)
    wr(0x910, 4)
    assert read(0x700014) == 0
    assert read(0x800490) == read(0x800910) == 0x42424242
    assert read(0x800494) == read(0x800d90) == 0
    # Offset a window fill, then paint a transparent glyph over it.
    wr(0xc0, 32)
    wr(0xc4, 1)
    wr(0x108, 0xea80ff00)
    wr(0x904, 0)
    wr(0x900, 0)
    wr(0x914, 1)
    wr(0x910, 4)
    assert read(0x700014) == 0
    assert read(0x8004a0) == 0x42424242
    wr(0xc0, 0)
    wr(0xc4, 0)
    wr(0x04, 0x240000)
    wr(0x108, 0xea80ee22)
    wr(0x100, 0x88)
    wr(0x80, 32)
    wr(0x90, 35)
    wr(0x84, 1)
    wr(0x1c, 0xa0000000)
    assert read(0x8004a0) == 0x88428842
    def vertex(port, x, y):
        wr(port + 4, y)
        wr(port, x)

    def pixels(x, y):
        return read(0x800000 + 1152 * y + x)

    wr(0xc0, 100)
    wr(0xc4, 110)
    wr(0x108, 0xea80ff00)
    wr(0x100, 0x35)
    vertex(0x800, 0, 0)
    assert read(0x700014) == 0
    assert pixels(100, 110) == 0x35000000
    vertex(0x840, 0, 0)
    vertex(0x840, 3, 0)
    assert pixels(100, 110) == 0x35000000  # Wait for DRAW.
    assert read(0x700014) == 0
    assert pixels(100, 110) == 0x35353535
    for xy in [(0, 1), (4, 1), (4, 4), (0, 4)]:
        vertex(0x8c0, *xy)
    assert read(0x700014) == 0
    assert pixels(100, 113) == 0x35353535 and pixels(100, 114) == 0
    for xy in [(0, 4), (4, 4), (0, 8)]:
        vertex(0x880, *xy)
    assert read(0x700014) == 0
    assert pixels(100, 114) == 0x35353535 and pixels(100, 117) == 0x35000000
    # Xsun can resubmit the same geometry against multiple clip bounds.
    vertex(0x800, 0, 12)
    vertex(0x840, 7, 12)
    wr(0xf0, 103)
    assert read(0x700014) == 0
    assert pixels(100, 122) == 0x35353535 and pixels(104, 122) == 0
    wr(0xe0, 104)
    wr(0xf0, 107)
    assert read(0x700014) == 0
    assert pixels(104, 122) == 0x35353535
    print("PASS: offsets, transparency, points, lines, polygons and clipping")
    print("PASS: GX FCode, palette, rectangles, blit, font and COLOR8")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        rom = Path(directory) / "test.rom"
        cd = Path(directory) / "test.iso"
        cd.write_bytes(bytes(32768) + bytes(range(256)) * 8)
        # Map VA 0, 0x1000 and 0x4000 to RAM frames 1, 3 and 4 with
        # ASI 4. Signal readiness by writing 1 to frame 4, then spin.
        code = (0x03300000, 0x82106001, 0xc2a00080, 0x05000004,
                0x82106002, 0xc2a08080, 0x05000010, 0x03300000,
                0x82106004, 0xc2a08080,
                # Write a valid context-zero tag via ASI 2. Store the tag
                # before and after the ASI 6 flush in frame 4.
                0x07200000, 0x09000200, 0xc8a0c040, 0xc880c040,
                0xc820a004, 0xc0a000c0, 0xc880c040, 0xc820a008,
                # g5 = SYSENABLE, g6 = diagnostic data. Initialize RAM
                # before enabling the cache and loading VA zero.
                0x0b100000, 0x0d240000, 0x09048d15, 0x88112278,
                0xc8200000, 0x82102010, 0xc2a94040, 0xc8000000,
                0xc880c040, 0xc820a00c, 0xc8818040, 0xc820a010,
                # Change byte two. Read the diagnostic word and then
                # invalidate the PTE. A VAC hit still supplies the word.
                0x881020aa, 0xc8282002, 0xc8818040, 0xc820a014,
                0xc8000000, 0xc820a018, 0xc0a00080, 0xc8000000,
                0xc820a01c, 0xc0a94040,
                # Restore the mapping for the DVMA tests.
                0x03300000, 0x82106001, 0xc2a00080,
                0x82102001, 0xc2208000,
                0x10800000, 0x01000000)
        rom.write_bytes(struct.pack(f">{len(code)}I", *code))
        check(os.getenv("QEMU_SPARC", "qemu-system-sparc"), rom, cd)
