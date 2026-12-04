# Isolated Zero 2 W target

Build with `tools/build_zero2.sh`. It uses a private Circle copy at
`../.build-tmp/circle-zero2-src`, configures that copy for `RASPPI=3`, 32-bit
ARM, and multicore, and produces `kernel8-32.img`. The Pi Zero W build keeps its
own source, configuration, archives, and `kernel.img` output.

## Experimental video worker

Only this target defines `AMIGA_ZERO2_MULTICORE_VIDEO`. Core 0 owns emulation,
frame capture, HDMI, audio, Circle scheduling, network callbacks, and all socket
I/O. Core 1 consumes immutable indexed-frame snapshots for optional stream
encoding and scales copied RGB565 snapshots into 1440x1080 surfaces. The worker
makes no Circle calls and does not read guest or live framebuffer memory. Core
0 alone submits completed surfaces to HDMI using Circle framebuffer, DMA, and
VSYNC calls. Network calls remain on core 0 because Circle does not document
them as multicore-safe.

Ownership uses two frame snapshot slots and two scale slots. A scale slot moves
through FREE, WRITING, READY, SCALING, SCALED, and DISPLAY_READING states. Core 0
may replace stale READY or SCALED data, but never a slot being scaled or read.
The display path does not wait for the worker: if no completed surface is ready,
it keeps the previous HDMI frame. Scaling runs before packet encoding, so a busy
stream cannot hold up display work. The output packet slot remains owned by core
0 until its socket send completes.

Memory bound for 320x512 pixels and 256-entry AGA row palettes:

- Two indexed snapshots: 1,381,440 bytes.
- Previous-frame encoder state: 690,688 bytes.
- Maximum encoded packet: 824,866 bytes.
- Two RGB565 inputs plus 1440x1080 outputs: 3,765,760 bytes.
- Total: 6,662,754 bytes (about 6.35 MiB), plus bookkeeping and allocator
  overhead.

The isolated Zero 2 target builds successfully. An offline mapping comparison
checked five active-raster ranges against the existing HDMI nearest-neighbor
coordinate mapping and found identical output pixels. This has not been run on
a Zero 2 W; buffer handoff, core scheduling, and displayed frame rate still need
hardware verification. Network send latency remains on core 0 by design.
