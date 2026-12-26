# UniXNU for the ASUS Zenbook A14 (UX3407QA)

Bare-metal **macOS 27.3 (`26C5035r`)** bring-up for the Snapdragon X Plus Zenbook A14, built on
[UniXNU](https://github.com/UniXNU/UniXNU) and derived from
[ccmd16/UniXNU-yoga-slim7x](https://github.com/ccmd16/UniXNU-yoga-slim7x).

**Status (2026-12-26): macOS 27.3 starts from a USB drive to its desktop on the one A14 it has been tried on, and can be used
for browsing, video and music.** It is experimental, and the drive should not hold the only copy of anything.

| Works | Does not work yet, or has not been tried |
| --- | --- |
| Desktop on the GPU, 1080p60 video | Headphone jack and microphones: silent in the last version tried, a fix is written |
| Keyboard, top row, touchpad | USB-A and the second USB-C port: written, not tried on the laptop |
| Wi-Fi, Safari, App Store | HDMI: in development |
| Speakers, volume, screen brightness | Volume and brightness display goes away after a while; a fix is written |
| Files and settings are kept between starts | Chess has no icon in the Dock |
| Sleep from the menu and with the lid | Touch ID and anything else that needs Apple's Secure Enclave |

[docs/results.md](docs/results.md) lists what each version did on the laptop. [porting.toml](porting.toml) has the details per area.

| | Zenbook A14 UX3407QA | Yoga Slim 7x (baseline) |
| --- | --- | --- |
| SoC | X1P42100 "Purwa", 8 cores in 2 clusters | X1E-78-100 "Hamoa", 12 cores in 3 clusters |
| Memory | 16 GB, high bank ends at `0xC00000000` | 32 GB |
| GPU | Adreno X1-45, `gen71500` (runs WindowServer) | Adreno X1-85, `gen70500` |
| Panel | 1920x1200 OLED through UEFI GOP | 2944x1840 OLED through UEFI GOP |
| Boot port | either USB-C port (`a14-usb-port=0` or `1`) | right USB-C port |
| Wi-Fi | WCN6855 (ath11k) | WCN7850 (ath12k) |

## Stages

1. Kernel text on the panel, 8 cores, macOS volumes mounted from USB, launchd running. Reached on 2026-12-24.
2. Adreno X1-45 bring-up and a visible desktop. Reached on 2026-12-25.
3. Keyboard and touchpad (HID over I2C, working since 2026-12-25), Wi-Fi, sound and sleep (working since 2026-12-26), then the remaining ports.

## What is not in this repository

No macOS, no firmware and no ready-made boot files. The tools download macOS from Apple. A finished boot bundle contains Apple's
kernel extensions, so build your own and do not pass it on.

## Rules

- Boot only from an external USB drive. Nothing here may write to the internal NVMe or to Windows boot entries.
- Do not commit Apple images, Qualcomm firmware, or raw logs with device identifiers.

## Build

Build with Xcode (`tools/build-on-mac.sh check` on an Apple silicon Mac) or [on Linux](docs/linux-build.md), then follow
[docs/first-boot.md](docs/first-boot.md) to the first boot. [docs/results.md](docs/results.md) lists what has run on the laptop. The `stage1-kernel.yml` workflow runs the same build on a `macos-26` runner.

## Credits and license

The port stands on [UniXNU](https://github.com/UniXNU/UniXNU), [ccmd16's Yoga Slim 7x port](https://github.com/ccmd16/UniXNU-yoga-slim7x),
the Linux kernel's work on these chips, and others. [NOTICE.md](NOTICE.md) names them and says which license covers what.

Not affiliated with or endorsed by Apple, ASUS or Qualcomm. macOS is a trademark of Apple Inc.
