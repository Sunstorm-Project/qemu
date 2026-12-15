"""Prepare a lab IDPROM from a private MAME sun4_75 OpenBoot 2.9 seed."""
import argparse
from functools import reduce
from operator import xor
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("seed", type=Path)
parser.add_argument("output", type=Path)
parser.add_argument("--mac", default="02:00:20:12:34:56")
parser.add_argument("--boot", choices=("cdrom", "disk"), default="cdrom")
args = parser.parse_args()
data = bytearray(args.seed.read_bytes())
mac = bytes.fromhex(args.mac.replace(":", ""))
if len(data) != 2048 or len(mac) != 6 or mac[0] & 1:
    parser.error("Expected a 2048-byte seed and a unicast MAC")
# Match the diagnostic byte left by MAME after the reference POST.
data[3] = 0x55
data[0x7d8:0x7e7] = b"\x01\x55" + mac + bytes(4) + mac[-3:]
data[0x7e7] = reduce(xor, data[0x7d8:0x7e7])
# Preserve the configuration XOR using padding in the boot-device field.
old = data[0x2a4:0x2ab]
device = args.boot.encode("ascii")
data[0x2a4:0x2ab] = (bytes([len(device)]) + device + b"\0").ljust(7, b"\xff")
data[0x2c0] ^= reduce(xor, old + data[0x2a4:0x2ab])
with args.output.open("xb") as output:
    output.write(data)
