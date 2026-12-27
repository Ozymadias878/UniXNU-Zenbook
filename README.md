# UniXNU for the ASUS Zenbook A14 (UX3407QA)
[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/E1E6FDTLM)

This device repository starts **macOS 27.3 (`26C5035r`)** on the Snapdragon X Plus model of the Zenbook A14, from an external USB
drive and without a hypervisor. It uses [UniXNU](https://github.com/UniXNU/UniXNU) and is derived from
[ccmd16/UniXNU-yoga-slim7x](https://github.com/ccmd16/UniXNU-yoga-slim7x).

The port is experimental. One laptop has run it. Do not keep the only copy of a file on the USB drive.

## Scope

| Item | Value |
| --- | --- |
| Model | UX3407QA, UEFI version 315 |
| SoC | X1P42100 (Purwa), 8 cores in 2 clusters |
| Memory | 16 GB |
| GPU | Adreno X1-45 |
| Panel | 14.0 inch OLED, 1920x1200 |
| Wi-Fi | WCN6855 |
| Boot medium | External USB drive on a USB-C port, 32 GB or more |
| OS profile | `macos-27.3-26C5035r`, 4 KiB pages |

Other Zenbook A14 models have a different SoC, touchpad or Wi-Fi chip and are not tested.

## Status

Results of the images `a14-usb-38` to `a14-usb-49` from 2026-12-26 and 2026-12-27:

| Function | State |
| --- | --- |
| Desktop on the GPU, all text sizes, brightness | Works |
| Keyboard, volume and brightness keys, touchpad | Works |
| Keyboard backlight | Works with F4 and the slider of macOS, in three levels. The keyboard has no finer ones |
| Wi-Fi, Safari, App Store, 1080p60 video | Works. After a long sleep Wi-Fi needs about a minute to come back |
| Speakers, headphones, built-in microphones | Works |
| Files and settings after a restart | Works |
| Sleep from the menu, by the lid and by the idle timer | Works in most tests. In `a14-usb-44` the laptop stayed awake. A sleep uses about 6 W, measured once |
| Shut Down | Works |
| USB-A | A wireless mouse works and wakes the laptop. Other devices are not tested |
| Second USB-C port | A mouse behind a hub works, at USB 2 speed |
| HDMI | Works with a 2560x1440 screen at 60 Hz. Smaller sizes are offered but not tested. No sound |
| Internal NVMe, read-only | Disk Utility lists the drive. Reading files is not tested |
| Bluetooth | A keyboard works and connects again after a restart. A mouse and sound are not tested |
| Battery level | Works |
| Charging | Not reliable. One charger is accepted only some of the times it is plugged in. Another one with 67 W works each time |
| Fan control by the measured temperature | Works |
| Processor speed by load, deep rest of the cores | Works. The effect on battery life is not measured |
| Speed against Windows on the same laptop | One core 90 to 96 percent, all cores and the 3D scene of the test at least 100 percent. Transparent layers 42 percent, waking a waiting thread 16 percent |
| Camera | Not usable yet. A test at each start writes four raw pictures to memory and wipes them. macOS has no camera |
| Hardware video decoding | Not implemented. The secure firmware of the laptop accepts the file with the decoder's firmware |
| Touch ID and other functions of the Secure Enclave | Not available |

[porting.toml](porting.toml) is the device record, with inputs, procedures, findings, limits and evidence for each area.
[docs/results.md](docs/results.md) lists the result of each build, and
[docs/logs/](docs/logs) has the log lines behind the table above.

## Prerequisites

- A Zenbook A14 UX3407QA with Windows and an administrator account. Windows supplies two firmware packages (see
  [proprietary-files.txt](proprietary-files.txt)).
- An external USB drive that can be erased.
- For the build: an Apple silicon Mac with macOS 26.2 or later and Xcode 26.6, or x86-64 Ubuntu.
- For a build on Ubuntu: one run of a script on any Mac, for two small disk images.

## Build and start

1. Check the configuration. Clone [UniXNU](https://github.com/ccmd16/UniXNU) at `6f346bb4616a5e04e97f7d8fbc5d6a301fb2e7f4` next to
   this repository, as `../UniXNU`, and run in this repository:

   ```sh
   scripts/package.sh --check
   ```

   Expected: `check done: 185 patches`.
2. Build the image. On a Mac:

   ```sh
   tools/build-on-mac.sh check
   tools/build-on-mac.sh esp
   ```

   On Ubuntu, follow [docs/linux-build.md](docs/linux-build.md). Expected: `zenbook-a14-usb-root-esp.zip`.
3. Write the USB drive and start from it with [docs/first-boot.md](docs/first-boot.md). Expected: the macOS desktop.

The workflow `package.yml` runs the Mac build on a `macos-26` runner.

## Restrictions

- This repository contains no macOS files, no firmware and no built images. The tools download macOS from Apple.
- A built image contains Apple's kernel extensions next to GPL-2.0 code. Build it for your own laptop and do not distribute it.
- Do not commit full logs. They can contain network names, addresses and account names.
- Nothing in this repository writes to the internal NVMe or to the Windows boot entries. Keep it that way. The driver of the internal
  drive (`package/a14-nvme`) has no command that writes, erases or changes settings.

## Documentation

| Page | Subject |
| --- | --- |
| [Port a device](https://unixnu.com/porting/) | Common porting procedure |
| [Device repository](https://unixnu.com/porting/device-repository) | Layout and configuration of this repository |
| [Porting records](https://unixnu.com/porting/records) | Format of `porting.toml` |
| [docs/linux-build.md](docs/linux-build.md) | Build on Linux, tests in QEMU, runtime addon |
| [docs/first-boot.md](docs/first-boot.md) | USB drive, first start, log, removal |
| [AGENTS.md](AGENTS.md) | Rules for changes |

## Credits and license

[NOTICE.md](NOTICE.md) lists the projects this port uses and the license of each part. Files written for this port are under
[BSD-2-Clause-Patent](LICENSE).

This project is not affiliated with or endorsed by Apple, ASUS or Qualcomm. macOS is a trademark of Apple Inc.
