#!/usr/bin/env python3
"""Throughput bounds from the live Pi Zero W stage profile; estimates, not proof."""

from argparse import ArgumentParser

# Milliseconds of CPU/blocked time per guest NTSC frame, measured on Pi Zero W.
STAGES_MS = {
    "68k + chipset run": 27.0,
    "chipset frame capture": 29.4,
    "RGB565 scale": 12.9,
    "framebuffer DMA / SetArea": 13.2,
    "mailbox VSync + flip": 14.9,
}
TARGET_HZ = 60.0


def report(speedup: float) -> None:
    deadline = 1000.0 / TARGET_HZ
    print(f"Pi Zero W baseline stage costs scaled by {speedup:g}x per-core speedup")
    print(f"60 Hz frame deadline: {deadline:.2f} ms\n")
    for name, ms in STAGES_MS.items():
        scaled = ms / speedup
        print(f"{name:30s} {scaled:6.2f} ms  {'OK' if scaled <= deadline else 'OVER'}")

    # Smallest safe theoretical four-core partition. The capture partition is
    # only valid after an immutable chipset/frame snapshot handoff is designed.
    groups = {
        "core 0: emulation": ["68k + chipset run"],
        "core 1: capture": ["chipset frame capture"],
        "core 2: scale": ["RGB565 scale"],
        # Keep Circle framebuffer, DMA channel and property mailbox under one owner.
        "core 3: HDMI present": ["framebuffer DMA / SetArea", "mailbox VSync + flip"],
    }
    print("\nIdeal pipelined stage groups (ignores copy/queue overhead):")
    critical = 0.0
    for core, names in groups.items():
        cost = sum(STAGES_MS[name] for name in names) / speedup
        critical = max(critical, cost)
        print(f"{core:30s} {cost:6.2f} ms  {'OK' if cost <= deadline else 'OVER'}")
    print(f"Ideal pipeline throughput bound: {1000.0 / critical:.1f} frames/s")
    print(f"Per-core speedup needed for all listed groups <= 60 Hz: "
          f"{max(sum(STAGES_MS[n] for n in names) for names in groups.values()) / deadline:.2f}x")
    print("Caveats: this assumes capture is safely moved off core 0; current capture reads live mutable chipset/bus state. Stream encoding has no measured cost and is not included; the model also excludes stream copies, audio, task scheduling, memory contention, and thermal limits. Core 3 must be the sole owner of Circle's shared property mailbox and framebuffer/DMA path.")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--speedup", type=float, default=2.0,
                        help="assumed per-core speedup over the measured Zero W (default: 2.0)")
    args = parser.parse_args()
    if args.speedup <= 0:
        parser.error("--speedup must be positive")
    report(args.speedup)
