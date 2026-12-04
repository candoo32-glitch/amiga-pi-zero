#!/usr/bin/env python3
"""Send a staged Amiga Zero firmware image over USB CDC serial."""

import argparse
import pathlib
import struct
import sys
import time
import zlib

try:
    import serial
except ImportError:
    raise SystemExit("pyserial is required: python3 -m pip install pyserial")

MAX_IMAGE = 16 * 1024 * 1024
USB_CHUNK = 16
USB_INTERCHUNK_DELAY = 0.004
FRAME_CHUNK = 4096
APP_MAGIC = b"AMIGAUP2"
LOADER_MAGIC = b"AMIGALD2"
STATUS_MAGIC = b"AMIGAST1"
LEGACY_APP_MAGIC = b"AMIGAUP1"
LEGACY_LOADER_MAGIC = b"AMIGALD1"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="USB CDC serial port, e.g. /dev/ttyACM0 or COM5")
    parser.add_argument("image", type=pathlib.Path, help="firmware image to stage")
    parser.add_argument(
        "--loader", action="store_true",
        help="install a recovery bootloader kernel (one-shot tryboot); default installs emulator firmware",
    )
    parser.add_argument(
        "--allow-legacy", action="store_true",
        help="allow USB update without a recovery-loader identity response and enable v1 fallback",
    )
    args = parser.parse_args()

    payload = args.image.read_bytes()
    if not payload or len(payload) > MAX_IMAGE:
        parser.error(f"image must be between 1 byte and {MAX_IMAGE} bytes")

    crc = zlib.crc32(payload) & 0xFFFFFFFF
    magic = LOADER_MAGIC if args.loader else APP_MAGIC
    header = struct.pack("<8sII", magic, len(payload), crc)

    # Keep the CDC gadget's fixed 8 KiB receive ring from overrunning on hosts
    # that can queue bulk OUT packets faster than the bare-metal reader drains.
    # The longer write timeout also covers slow SD cards while the device is
    # committing and verifying the trial image.
    with serial.Serial(args.port, baudrate=115200, timeout=10, write_timeout=90) as port:
        time.sleep(0.25)
        port.reset_input_buffer()

        # Confirm that this CDC port belongs to the recovery loader before
        # sending any firmware bytes. A running emulator or unrelated serial
        # gadget must never be mistaken for the updater.
        port.write(struct.pack("<8sII", STATUS_MAGIC, 0, 0))
        port.flush()
        status_header = port.readline().decode("ascii", errors="replace").strip()
        status_lines = []
        if status_header == "STATUS":
            while True:
                line = port.readline()
                if not line:
                    raise RuntimeError("loader status response timed out before END; no firmware was sent")
                decoded = line.decode("ascii", errors="replace").strip()
                if decoded == "END":
                    break
                status_lines.append(decoded)
            status_text = " ".join(status_lines).lower()
            if "recovery" not in status_text and "wlan" not in status_text:
                raise RuntimeError("loader status was empty or unrecognized; no firmware was sent")
        elif not args.allow_legacy:
            raise RuntimeError(
                f"device did not identify as the recovery loader ({status_header!r}); "
                "no firmware was sent; use --allow-legacy only for a verified older loader"
            )

        port.write(header)
        port.flush()
        response = port.readline().decode("ascii", errors="replace").strip()
        framed = response == "READY"
        if response == "ERR header" or not response:
            if not args.allow_legacy:
                raise RuntimeError(
                    f"device rejected the framed update ({response!r}); no legacy data was sent; "
                    "use --allow-legacy only for a verified older loader"
                )
            # Older verified recovery images may only understand protocol 1.
            legacy_magic = LEGACY_LOADER_MAGIC if args.loader else LEGACY_APP_MAGIC
            port.write(struct.pack("<8sII", legacy_magic, len(payload), crc))
            port.flush()
            response = port.readline().decode("ascii", errors="replace").strip()
        if response != "READY":
            raise RuntimeError(f"device did not accept update header: {response!r}")
        port.timeout = 90

        if framed:
            for offset in range(0, len(payload), FRAME_CHUNK):
                chunk = payload[offset : offset + FRAME_CHUNK]
                frame = struct.pack(
                    "<IHI", offset, len(chunk), zlib.crc32(chunk) & 0xFFFFFFFF
                ) + chunk
                if port.write(frame) != len(frame):
                    raise RuntimeError(f"short USB frame write at byte {offset}")
                port.flush()
                response = port.readline().decode("ascii", errors="replace").strip()
                expected_ack = f"ACK {offset + len(chunk)}"
                if response != expected_ack:
                    raise RuntimeError(
                        f"device stopped at byte {offset}: expected {expected_ack!r}, "
                        f"received {response!r}"
                    )
                if (offset + len(chunk)) % 65536 == 0:
                    print(f"Acknowledged {offset + len(chunk)}/{len(payload)} bytes", flush=True)
            response = port.readline().decode("ascii", errors="replace").strip()
            if response != "OK":
                raise RuntimeError(f"device rejected or did not finish the update: {response!r}")
        else:
            view = memoryview(payload)
            for offset in range(0, len(payload), USB_CHUNK):
                chunk = view[offset : offset + USB_CHUNK]
                if port.write(chunk) != len(chunk):
                    raise RuntimeError(f"short USB write at byte {offset}")
                time.sleep(USB_INTERCHUNK_DELAY)
                if (offset + USB_CHUNK) % 4096 == 0:
                    port.flush()
                if (offset + USB_CHUNK) % 65536 == 0:
                    print(f"Sent {min(offset + USB_CHUNK, len(payload))}/{len(payload)} bytes", flush=True)
            port.flush()
            response = port.readline().decode("ascii", errors="replace").strip()
            if response != "OK":
                raise RuntimeError(f"device rejected or did not finish the update: {response!r}")

    target = "recovery bootloader" if args.loader else "emulator firmware"
    print(f"Installed {len(payload)} bytes as a {target} trial; CRC32 {crc:08X}")
    if args.loader:
        print("The Pi firmware tryboot flag selects it once; config remains on the previous loader until promotion.")
    else:
        print("The device will reboot into the trial slot and roll back if it is not confirmed.")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError) as error:
        print(f"upload failed: {error}", file=sys.stderr)
        raise SystemExit(1)
