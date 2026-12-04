#!/usr/bin/env python3
"""Read the recovery loader's latest startup report over USB CDC."""

import argparse
import struct
import sys
import time

try:
    import serial
except ImportError:
    raise SystemExit("pyserial is required: python3 -m pip install pyserial")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="USB CDC serial port, e.g. /dev/ttyACM0")
    args = parser.parse_args()

    with serial.Serial(args.port, baudrate=115200, timeout=5, write_timeout=5) as port:
        time.sleep(0.25)
        port.reset_input_buffer()
        port.write(struct.pack("<8sII", b"AMIGAST1", 0, 0))
        port.flush()
        first = port.readline().decode("ascii", errors="replace").strip()
        if first != "STATUS":
            raise RuntimeError(f"unexpected USB status response: {first!r}")
        while True:
            line = port.readline()
            if not line:
                raise RuntimeError("timed out waiting for status terminator")
            decoded = line.decode("ascii", errors="replace")
            if decoded.strip() == "END":
                break
            sys.stdout.write(decoded)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError) as error:
        print(f"status read failed: {error}", file=sys.stderr)
        raise SystemExit(1)
