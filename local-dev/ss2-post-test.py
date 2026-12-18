# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise unmodified SS2 firmware across repeated machine resets."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time


def check(directory, ram):
    log = Path(directory) / "serial"
    trace = Path(directory) / "interrupts"
    memory = f", {ram} MB memory installed".encode()
    env = dict(os.environ, QEMU_SS2_SAVE_NVRAM="0")
    env.pop("QEMU_SS2_GX_FCODE", None)
    args = [env.get("QEMU_SPARC", "qemu-system-sparc"), "-M", "SS-2",
            "-m", f"{ram}M", "-d", "int", "-D", str(trace),
            "-nodefaults", "-display", "none", "-audio", "driver=none",
            "-bios", env["SS2_ROM"], "-rtc", "clock=vm", "-serial",
            f"file:{log}", "-qmp", "stdio"]
    with subprocess.Popen(args, env=env, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as vm:
        def request(name):
            print(json.dumps({"execute": name}), file=vm.stdin, flush=True)
            for line in vm.stdout:
                reply = json.loads(line)
                if "error" in reply:
                    raise RuntimeError(reply)
                if "return" in reply:
                    return
            raise RuntimeError("QEMU exited during " + name)

        try:
            request("qmp_capabilities")
            offset = trace_offset = 0
            for cycle in range(3):
                if cycle:
                    request("system_reset")
                deadline = time.monotonic() + 120
                while vm.poll() is None and time.monotonic() < deadline:
                    data = log.read_bytes() if log.exists() else b""
                    serial = data[offset:]
                    if any(x in serial for x in (b"FAIL", b"ERROR:", b"Trap")):
                        raise RuntimeError(serial[-500:])
                    if (b"SPARCstation 2" in serial and
                            b"Boot device:" in serial):
                        if memory not in serial:
                            raise RuntimeError(serial[-1000:])
                        events = trace.read_bytes()
                        for level in (10, 14):
                            name = f"External Interrupt {level} (".encode()
                            if name not in events[trace_offset:]:
                                raise RuntimeError(f"Missing PIL {level}")
                        offset = len(data)
                        trace_offset = len(events)
                        print(f"PASS: {ram} MiB, PIL10 and PIL14, "
                              f"OpenBoot POST cycle {cycle + 1}",
                              flush=True)
                        break
                    time.sleep(0.1)
                else:
                    raise RuntimeError("No successful firmware boot attempt")
        finally:
            if vm.poll() is None:
                vm.terminate()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ram", type=int, default=64, choices=(16, 32, 64),
                        help="installed RAM in MiB (default 64)")
    with tempfile.TemporaryDirectory() as tmp:
        check(tmp, parser.parse_args().ram)
