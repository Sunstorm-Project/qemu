"""Verify the Solaris /dev/audio fixture and write a finalized WAV copy."""
import argparse
from pathlib import Path
import struct
import wave

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("capture", type=Path)
parser.add_argument("output", type=Path)
args = parser.parse_args()
raw = args.capture.read_bytes()
# The fork can leave both RIFF sizes at zero after monitor quit.
if (raw[:4] != b"RIFF" or raw[8:16] != b"WAVEfmt " or
        raw[36:40] != b"data" or
        struct.unpack_from("<HHIIHH", raw, 20) != (1, 2, 8000, 32000, 4, 16)):
    parser.error("Expected a QEMU stereo 8 kHz S16 WAV")
cycle = (0, 8316, 16764, 8316, 0, -8316, -16764, -8316)
expected = b"".join(struct.pack("<hh", x, x) for x in cycle) * 1024
if raw[44:] != expected:
    parser.error("Captured samples differ from the 8192-frame Solaris fixture")
with args.output.open("xb") as stream, wave.open(stream, "wb") as out:
    out.setparams((2, 2, 8000, 0, "NONE", "not compressed"))
    out.writeframes(raw[44:])
print("PASS: Solaris 1 kHz waveform, 8192 exact stereo frames")
