#!/usr/bin/env python3
"""Check SS20 ROM selection without starting a VM or opening guest disks."""
from pathlib import Path
import sys
import tempfile
from unittest.mock import patch

import ss20


def check(rom):
    original = rom.read_bytes()
    with tempfile.TemporaryDirectory() as directory:
        disks = Path(directory)
        for name in ('root', 'usr', 'export'):
            (disks / (name + '.qcow2')).touch()
        with patch.object(ss20.subprocess, 'call') as launch:
            for display in ('none', 'cocoa'):
                with patch.object(sys, 'argv', ['ss20.py', str(rom), str(disks),
                                               '--display', display]):
                    ss20.main()
                args = launch.call_args.args[0]
                assert args.count('-bios') == 1
                assert args[args.index('-bios') + 1] == str(rom.resolve())
            launch.reset_mock()
            invalid = disks / 'invalid.bin'
            invalid.write_bytes(bytes(len(original)))
            with patch.object(sys, 'argv', ['ss20.py', str(invalid), str(disks)]):
                try:
                    ss20.main()
                except ValueError as error:
                    assert 'OpenBoot' in str(error)
                else:
                    raise AssertionError('Unexpected ROM accepted')
            launch.assert_not_called()
    assert rom.read_bytes() == original


if __name__ == '__main__':
    check(Path(sys.argv[1]))
    print('Verified direct stock ROM selection and rejection of invalid firmware')
