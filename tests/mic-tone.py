#!/usr/bin/env python3
"""mic-tone.py FIFO - keeps QEMU's line in hearing a 1 kHz tone.

tests/run-tests.sh points QEMU's ALSA capture at ALSA's "file" plugin,
whose infile is FIFO; this writes a 1 kHz sine (amplitude 8000, 48 kHz,
16-bit stereo, little-endian - the format the guest's HD Audio input
asks for) into it for as long as QEMU reads. It ends when the reader
goes away (a broken pipe) or when the test script kills it; the script
also runs it under `timeout`, so it never outlives the test run even if
QEMU never opens the FIFO.
"""
import math
import signal
import struct
import sys

def main():
    if len(sys.argv) != 2:
        print("usage: mic-tone.py FIFO", file=sys.stderr)
        return 2
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)   # no reader: just end
    cycle = bytearray()
    for i in range(48):                             # one cycle at 48 kHz
        v = int(round(8000 * math.sin(2 * math.pi * i / 48)))
        cycle += struct.pack('<hh', v, v)
    second = bytes(cycle) * 1000
    try:
        with open(sys.argv[1], 'wb', buffering=0) as f:
            while True:
                f.write(second)
    except (BrokenPipeError, KeyboardInterrupt):
        return 0

if __name__ == '__main__':
    sys.exit(main())
