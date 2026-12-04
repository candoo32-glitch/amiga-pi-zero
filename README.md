# Amiga Pi Zero Emulator

Bare-metal Amiga emulator and recovery firmware for Raspberry Pi Zero W, with an experimental Raspberry Pi Zero 2 W target. The emulator models a Motorola 68000-class CPU, Amiga chipset and ADF floppy images, and includes an ARM JIT for the Pi Zero target. The browser interface provides controls, display streaming, disk selection and A/B firmware updates.

The recovery loader and emulator use separate A/B update paths. Updates are written to an inactive slot, read back and verified before a one-shot trial boot. A candidate confirms itself only after core initialization and SD mounting. The Zero 2 W build is isolated from the Zero W Circle configuration and includes an experimental multicore video worker.

## Source layout

- `bootloader/` — SD recovery loader and slot-confirmation support.
- `emulator/` — shared Amiga core, Pi Zero W and Zero 2 W targets, web interface and host-side regression tests.
- `tools/` — SD image creation, upload, recovery and Zero 2 build helpers.
- `amiga-asset-server/` — optional LAN-only HTTP server for standard ADF files.
- `boot-assets/` — Raspberry Pi boot configuration and a Wi-Fi configuration template.

## Build requirements

- Circle 51.1.1, available separately from this repository. The default Makefiles expect it at `../circle-upstream`; set `CIRCLEHOME` or `CIRCLE_SOURCE` to use another location.
- `arm-none-eabi` GCC toolchain and GNU Make.
- For image creation: Linux `sfdisk`, `mkfs.vfat`, `losetup`, `mount`, and `sudo`.
- For the experimental Zero 2 W target: the same toolchain plus `tools/build_zero2.sh`.

Build the shared core for the original Zero W:

```sh
make -C emulator AMIGA_TARGET=zero
make -C emulator/pi CIRCLEHOME=../../../circle-upstream
```

Build the experimental Zero 2 W target:

```sh
CIRCLE_SOURCE=../circle-upstream tools/build_zero2.sh
```

The image helper accepts optional inputs through `INITIAL_APP_IMAGE`, `KICKSTART_ROM`, and `WPA_CONFIG`. Supply your own legally obtained Kickstart ROM and Amiga disk images; they are intentionally not included here. Raspberry Pi firmware and WLAN blobs are also not bundled.

## Network and safety notes

The emulator web updater is an unauthenticated HTTP service intended for a trusted development LAN. The optional ADF asset server only accepts private or loopback network clients and serves standard 901,120-byte ADF images. Do not expose either service to the public Internet. Configure `AMIGA_ASSET_ROOT` and `AMIGA_ASSET_LISTEN` for the asset server; it defaults to `./media` on port `8082`. The example Wi-Fi file contains placeholders and must be edited locally.

## Project status

The Pi Zero W has been tested on hardware. The Zero 2 W multicore/video path remains experimental and needs hardware verification. Build outputs, local logs, ROMs, disk images, and host-specific files are excluded from this repository. No license has been assigned to this project; third-party components and media retain their own terms.
