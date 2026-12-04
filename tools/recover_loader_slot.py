#!/usr/bin/env python3
"""Restore the last saved Pi loader config without touching emulator slots."""

import argparse
import os
import shutil
import struct
import zlib
from pathlib import Path


def valid_state(path: Path):
    data = path.read_bytes()
    if len(data) != 32:
        return None
    fields = struct.unpack("<8I", data)
    if (fields[0] != 0x31425341
            or fields[2] > 1
            or fields[3] not in (0, 1, 0xFFFFFFFF)
            or fields[4] > 1
            or zlib.crc32(data[:28]) & 0xFFFFFFFF != fields[7]):
        return None
    return fields


def newer_state(left, right):
    """Choose the newer record using the uint32 sequence-wrap rule."""
    delta = (left[1] - right[1]) & 0xFFFFFFFF
    if delta == 0 or delta == 0x80000000:
        raise ValueError("A/B records have ambiguous sequence numbers")
    return left if delta < 0x80000000 else right


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("boot_volume", type=Path, help="root of the mounted Pi FAT boot volume")
    root = parser.parse_args().boot_volume

    current = root / "config.txt"
    previous = root / "CONFIG.OLD"
    loader = root / "LOADER_B.IMG"
    if not all(p.is_file() for p in (current, previous, loader)):
        parser.error("need config.txt, CONFIG.OLD, and LOADER_B.IMG at the boot-volume root")
    if "kernel=LOADER_A.IMG" not in current.read_text(errors="replace"):
        parser.error("current config is not the expected failed LOADER_A selection")
    previous_text = previous.read_text(errors="replace")
    if "kernel=LOADER_B.IMG" not in previous_text:
        parser.error("CONFIG.OLD does not select LOADER_B.IMG; refusing recovery")
    previous_copy = root / "CONFIG.PREV"
    if previous_copy.exists() and previous_copy.read_bytes() != previous.read_bytes():
        parser.error("CONFIG.PREV conflicts with CONFIG.OLD; refusing recovery")
    if loader.stat().st_size < 128 * 1024:
        parser.error("LOADER_B.IMG is unexpectedly small")

    # Require a valid, non-trial boot record and matching confirmed application
    # image before altering boot selection.
    states = [valid_state(root / name) for name in ("BOOT0.DAT", "BOOT1.DAT")]
    states = [s for s in states if s is not None]
    if not states:
        parser.error("no valid A/B state record; refusing recovery")
    try:
        state = states[0]
        for candidate in states[1:]:
            state = newer_state(candidate, state)
    except ValueError as error:
        parser.error(str(error))
    if state[3] != 0xFFFFFFFF or state[4] != 0:
        parser.error("A/B state has a pending or attempted trial; refusing recovery")
    confirmed = state[2]
    app = root / ("SLOT_A.IMG" if confirmed == 0 else "SLOT_B.IMG")
    if not app.is_file() or zlib.crc32(app.read_bytes()) & 0xFFFFFFFF != state[5 + confirmed]:
        parser.error("confirmed emulator slot does not match its recorded CRC")

    # Preserve the exact currently selected config and one-shot trial config.
    failed_config = root / "CONFIG.FAIL"
    if failed_config.exists():
        parser.error("CONFIG.FAIL already exists; refusing to overwrite recovery evidence")
    shutil.copy2(current, failed_config)
    with failed_config.open("rb") as f:
        os.fsync(f.fileno())

    trial = root / "tryboot.txt"
    failed_trial = root / "TRYBOOT.FAIL"
    if trial.exists() and failed_trial.exists():
        parser.error("TRYBOOT.FAIL already exists; refusing to overwrite recovery evidence")

    temporary = root / "CONFIG.NEW"
    with temporary.open("wb") as f:
        f.write(previous.read_bytes())
        f.flush()
        os.fsync(f.fileno())
    os.replace(temporary, current)
    if trial.exists():
        os.replace(trial, failed_trial)

    if current.read_bytes() != previous.read_bytes():
        raise SystemExit("config read-back mismatch; leave card unbooted")
    print(f"Normal boot restored to LOADER_B.IMG ({loader.stat().st_size} bytes).")
    print(f"Confirmed slot {chr(65 + confirmed)} CRC verified; sequence {state[1]}.")
    print("Saved failed config as CONFIG.FAIL and trial config as TRYBOOT.FAIL.")
    print("No loader image, emulator image, or A/B state record was modified.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
