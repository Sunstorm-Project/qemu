"""Check SS-2 codec timing, interrupt edges and G.711 without a guest ROM."""
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import tempfile


def check(qemu, directory, playback):
    args = [qemu, "-M", "SS-2", "-accel", "qtest", "-nodefaults",
            "-bios", str(directory / "test.rom"), "-display", "none",
            "-qtest", "stdio", "-qtest-log", os.devnull,
            "-qmp", "unix:qmp.sock,server=on,wait=off"]
    if playback:
        args += ["-audio", "wav,path=codec.wav,out.frequency=8000,out.channels=2"]
    env = os.environ.copy()
    for key in ("QEMU_NVRAM_FILE", "QEMU_SS2_SAVE_NVRAM", "QEMU_SS2_GX_FCODE"):
        env.pop(key, None)
    edges = []
    p = subprocess.Popen(args, cwd=directory, env=env, text=True,
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def command(line):
        print(line, file=p.stdin, flush=True)
        while True:
            reply = p.stdout.readline().split()
            if reply and reply[0] == "IRQ":
                assert reply[2] == "0", reply
                edges.append(reply[1])
                continue
            assert reply and reply[0] == "OK", (line, reply)
            return int(reply[1], 0) if len(reply) > 1 else None

    def write(offset, value):
        command(f"writeb {0x17201000 + offset:#x} {value}")

    def read(offset):
        return command(f"readb {0x17201000 + offset:#x}")

    def indirect(reg, value):
        write(0, reg)
        write(1, value)

    def qmp(name, **params):
        print(json.dumps({"execute": name, "arguments": params}),
              file=stream, flush=True)
        while True:
            reply = json.loads(stream.readline())
            assert "error" not in reply, reply
            if "return" in reply:
                return reply["return"]

    try:
        command("clock_step 1")
        with socket.socket(socket.AF_UNIX) as conn:
            conn.settimeout(5)
            conn.connect(str(directory / "qmp.sock"))
            with conn.makefile("rw") as stream:
                assert "QMP" in json.loads(stream.readline())
                qmp("qmp_capabilities")
                root = "/machine/unattached"
                device, = [item["name"] for item in qmp("qom-list", path=root)
                           if item["type"] == "child<am79c30>"]
                command(f"irq_intercept_out {root}/{device} sysbus-irq")

                # Solaris audio_79C30 connects BA to Bb, then unmasks INIT.
                indirect(0x21, 5)
                indirect(0x41, 0x43)
                indirect(0x44, 8)
                command("clock_step 250000")
                assert read(0) == 0
                indirect(0x21, 1)
                command("clock_step 124999")
                assert read(0) == 0 and not edges
                command("clock_step 1")
                assert read(0) == 0x10 and read(0) == 0
                assert edges == ["raise", "lower"], edges
                if not playback:
                    # The host may wake late. Consume eight pending samples,
                    # then check that a longer stall cannot starve the CPU.
                    for periods in (8, 300):
                        command(f"clock_step {125000 * periods}")
                        for _ in range(min(periods, 256)):
                            assert read(0) == 0x10
                        assert read(0) == 0
                if playback:
                    cases = ((0, 0, False), (1, 0x2a, False), (1, 0x2a, True))
                    for law, code, muted in cases:
                        if muted:
                            # Infinite GR attenuation.
                            indirect(0x64, 8)
                            write(1, 0x90)
                            write(0, 0x64)
                            assert (read(1), read(1)) == (8, 0x90)
                        indirect(0x69, law)
                        assert read(5) == (0xd5 if law else 0xff)
                        for i in range(800):
                            write(5, code ^ (128 if i % 8 < 4 else 0))
                            command("clock_step 125000")
                            assert read(0) == 0x10
                    assert edges == ["raise", "lower"] * 2401
                indirect(0x21, 5)
                for _ in range(20):
                    command("clock_step 10000000")
                assert read(0) == 0
                indirect(0x21, 1)
                command("clock_step 125000")
                qmp("system_reset")
                command("clock_step 250000")
                assert read(0) == 0
                write(0, 0x21)
                assert read(1) == 0
                qmp("quit")
                assert p.wait(timeout=5) == 0
    finally:
        if p.poll() is None:
            p.kill()
            p.wait()
    if playback:
        # QEMU's WAV backend can leave size fields unset at exit.
        wav = (directory / "codec.wav").read_bytes()
        assert wav[:4] == b"RIFF" and wav[36:40] == b"data"
        samples = struct.unpack("<4800h", wav[44:])
        expected = tuple(level if i % 8 < 4 else -level
                         for level in (32124, 32256, 0)
                         for i in range(800) for _ in range(2))
        assert samples == expected
        print("PASS: Am79C30 8 kHz IRQ edges, G.711 mu-law, A-law and mute")
    else:
        print("PASS: Am79C30 timing, acknowledgement and reset without a backend")


if __name__ == "__main__":
    binary = os.getenv("QEMU_SPARC", "qemu-system-sparc")
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp).resolve()
        (path / "test.rom").write_bytes(bytes(512 * 1024))
        for audio in (False, True):
            check(str(Path(shutil.which(binary) or binary).resolve()), path, audio)
