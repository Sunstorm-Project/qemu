# SPDX-License-Identifier: GPL-2.0-or-later
"""Check SS-2 counter thresholds and warm reset without vendor firmware."""
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile


def check(directory):
    (directory / "test.rom").write_bytes(bytes(4096))
    env = os.environ.copy()
    for name in ("QEMU_NVRAM_FILE", "QEMU_SS2_SAVE_NVRAM", "QEMU_SS2_GX_FCODE"):
        env.pop(name, None)
    args = [env.get("QEMU_SPARC", "qemu-system-sparc"), "-M", "SS-2",
            "-accel", "qtest", "-nodefaults", "-display", "none",
            "-bios", "test.rom", "-qtest", "stdio", "-qtest-log", os.devnull,
            "-qmp", "unix:reset.sock,server=on,wait=off"]
    with subprocess.Popen(args, env=env, cwd=directory, text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
        def command(line):
            print(line, file=vm.stdin, flush=True)
            result = vm.stdout.readline().split()
            assert result and result[0] == "OK", (line, result)
            return int(result[1], 0) if len(result) > 1 else None

        def counter(offset):
            return command(f"readl {0x13000000 + offset:#x}")

        def qmp(name):
            print(json.dumps({"execute": name}), file=stream, flush=True)
            for line in stream:
                reply = json.loads(line)
                assert "error" not in reply, reply
                if "return" in reply:
                    return
            raise RuntimeError("QMP disconnected")

        try:
            command("clock_step 1")
            with socket.socket(socket.AF_UNIX) as conn:
                conn.settimeout(5)
                conn.connect(str(directory / "reset.sock"))
                with conn.makefile("rw") as stream:
                    qmp("qmp_capabilities")
                    command("writeb 0x15000000 0xa1")
                    command("writel 0x13000004 0x10000")
                    command("writel 0x1300000c 0x10000000")
                    command("clock_step 62000")
                    assert counter(0) == 0xfc00
                    command("clock_step 1000")
                    assert counter(0) == 0x80000400
                    assert counter(4) == 0x80010000
                    assert counter(0) == 0x400
                    command("clock_step 262080000")
                    assert counter(8) == 0x80000400
                    assert counter(12) == 0x90000000
                    print("PASS: PIL10 and PIL14 expiry and acknowledgement")
                    command("writel 0x18400004 0x12340000")
                    command("writel 0x18400008 512")
                    command("writel 0x18400000 0x210")
                    command("writeb 0x17400003 5")
                    command("writel 0x14000000 0x20")
                    command("writel 0x1000 0x12345678")
                    qmp("system_reset")
                    command("clock_step 300000000")
                    assert command("readb 0x15000000") == 0
                    assert counter(4) == counter(12) == 0
                    assert command("readl 0x18400000") == 0x80000000
                    assert command("readl 0x18400004") == 0
                    assert command("readl 0x18400008") == 0
                    assert command("readb 0x17400003") == 0xc0
                    assert command("readl 0x14000000") == 0
                    command("writel 0x14000000 0x10")
                    assert command("readl 0x1000") == 0x12345678
                    print("PASS: reset clears devices and preserves RAM")
        finally:
            if vm.poll() is None:
                vm.terminate()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp))
