# WQN Ink Motion navigation icons

Each of the seven navigation items has a static SVG and a motion SVG from
WQN Ink Motion v0.1. Both are 24×24. The generator packs alpha coverage into
MSB-first 1bpp masks. A set bit takes the caller's ink color. All 14 masks
occupy 1008 bytes before descriptors and alignment. The static build uses only
the rest masks.

From the firmware project root, use a Python environment with Cairo installed.

```sh
python3 -m pip install CairoSVG==2.8.2 Pillow==11.3.0
python3 tools/ui/generate_navigation_icons.py --check
python3 scripts/test_ui_navigation.py
python3 scripts/test_epd_refresh_windows.py
python3 scripts/test_epd_idle_scheduler.py
```

Omit `--check` after editing the SVGs to regenerate the committed header.
The firmware build uses the header directly.

## Device validation

The 36×36 focus background inverts the icon. Labels use black and the dot
indicates the current page. Set `CONFIG_WQN_INK_MOTION_ENABLE=y` in a local
sdkconfig to exercise motion on a device. It is off by default. Opening the
menu uses a static frame. After a changed focus is presented, the owner waits
at least 420 ms. It skips motion when foreground refreshes, input, sleep
preparation, an untrusted mono framebuffer, or panel conditions prevent a
small-window refresh. A presented motion frame holds for at least 180 ms.
The configured local-partial cooldown also applies to both deadlines
(450 ms by default). A successful normal frame restores the static icon.

The experimental window uses the existing monochrome waveform and may follow
a full-frame partial. A declined animation never escalates to a full refresh.
A driver fault goes through normal UI recovery. Gray16 content stays static.

On-device validation should compare the static and enabled builds during rapid
focus changes, idle focus, confirmation, closing, and sleep/wake. Capture the
`ink motion window` and `ink motion` logs with GPIO BUSY timing and look for
ghosting, unintended full refreshes, skipped attempts and delayed key feedback.
Host tests exercise source scheduling and SPI data only.
