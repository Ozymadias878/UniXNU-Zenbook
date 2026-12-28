# UniXNU for the ASUS Zenbook A14 (UX3407QA)
[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/E1E6FDTLM)

This device repository starts **macOS 27.3 (`26C5035r`)** on the Snapdragon X Plus model of the Zenbook A14, from an external USB
drive and without a hypervisor. It uses [UniXNU](https://github.com/UniXNU/UniXNU) and is derived from
[ccmd16/UniXNU-yoga-slim7x](https://github.com/ccmd16/UniXNU-yoga-slim7x).

The port is experimental. One laptop has run it. Do not keep the only copy of a file in this macOS ([backups](docs/first-boot.md#backups)).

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

Results of the images `a14-usb-38` to `a14-usb-74` from 2026-12-26 to 2026-12-28, on one laptop:

| Function | State |
| --- | --- |
| Desktop on the GPU, all text sizes, brightness | Works |
| Keyboard, volume and brightness keys | Works |
| Touchpad | Works, with tap to click, dragging with three fingers, and the gestures for Mission Control, desktops, App Exposé, Apps, back and forward |
| Keyboard backlight | Works with F4 and the slider of macOS, in three levels. The keyboard has no finer ones |
| Wi-Fi | Works. macOS joins a saved network by itself, about 45 s after a start and 1 to 3 s after a sleep |
| Safari, 1080p60 video | Works |
| Speakers, headphones, built-in microphones | Works. A headset microphone is not tested |
| Files and settings after a restart | Works. The last seconds before a power cut are lost |
| Sleep from the menu, by the lid, the idle timer and the power button | Works, up to 38 minutes with the lid closed. The laptop uses 5.1 to 5.4 W asleep |
| Restart, Shut Down | Works |
| USB-A | A mouse, a USB 3 stick at 5 Gbit/s, a webcam and a USB microphone work. A mouse wakes the laptop |
| Second USB-C port | USB devices work at USB 2 speed. A dock with a screen works, see below |
| Screen through a USB-C dock | Works with one dock (Anker A8346), 8 s after it is plugged in, both ways up. 2560x1440 at 60 Hz or 1920x1080 at 120 Hz at most, as in Windows. No other dock is tested |
| HDMI | Works with a 2560x1440 screen at 60, 120 and 144 Hz. 3840x2160 ran for 3 s in one test. No sound was heard |
| Camera | Works in Photo Booth and in a browser, photos and video, also after a sleep. Faces are dark or pink in warm light |
| Bluetooth | A keyboard works and connects again after a restart. A mouse and sound are not tested |
| Battery level | Works |
| Charging | Depends on the charger. A 67 W one works each time. A 60 W one and the main socket of a 100 W one are accepted only some of the times. Charging through the dock works |
| Fan control by the measured temperature | Works |
| Processor speed by load, deep rest of the cores | Works |
| Speed against Windows on the same laptop | One core 90 to 96 percent. All cores and the 3D scene of the test at least 100 percent (`a14-usb-49`). Transparent layers faster than Windows (`a14-usb-50`). New memory 39 percent, waking a waiting thread 23 percent (`a14-usb-74`) |
| Network drives (SMB), disc images (.iso), USB network adapters, game controllers | macOS's drivers for them are built in. Not tested on the laptop |
| macOS on the internal drive, next to Windows | **Experimental and risky.** Ran on one laptop, for the first time on 2026-12-28. The kernel for it is not in this repository. See [Internal drive](#internal-drive) |
| Hardware video decoding | Not implemented. The decoder's firmware starts and answers with an error. No video is decoded |
| App Store sign-in, iCloud sync, iMessage, FaceTime | Not available. App Store sign-in ends with an error, and Apple gives this laptop no certificate for push messages |
| AirDrop, apps for Intel Macs (Rosetta), virtual machines | Not available |
| Touch ID, protected video in Safari and other functions of the Secure Enclave | Not available |

Do not use the revisions that [docs/results.md](docs/results.md) marks with a panic.

[porting.toml](porting.toml) is the device record, with inputs, procedures, findings, limits and evidence for each area.
[docs/results.md](docs/results.md) lists the result of each build, and
[docs/logs/](docs/logs) has the log lines behind the table above.

### Internal drive

On 2026-12-28 macOS started for the first time from a partition of its own on the internal drive, next to Windows. A
[boot menu](docs/boot-menu.md) offers both at each start.

**This can destroy Windows and every file on the laptop.** It makes the partition of Windows smaller, adds two partitions and changes the
boot order. One laptop has done this, once. It has had one trial start and two starts that save files. Updating macOS there and removing it again have
run on virtual drives only. A power cut while the partitions change is not tested.

The kernel in this repository only reads the internal drive, and the installer stops before its first change on a real laptop. Use the
external USB drive.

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

   Expected: `check done: 190 patches`.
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
- The images for the USB drive do not write to the internal NVMe or to the Windows boot entries. Keep it that way. The driver of the
  internal drive (`package/a14-nvme`) has no command that writes, erases or changes settings.
- `tools/install-internal.ps1`, `tools/move-table.ps1` and the scripts that `tools/make-laptop-scripts.py` makes can change the internal
  drive and the boot order. They are locked for real drives. `make-laptop-scripts.py` has options that make copies
  without the lock. Do not publish or share these copies.

## Documentation

| Page | Subject |
| --- | --- |
| [Port a device](https://unixnu.com/porting/) | Common porting procedure |
| [Device repository](https://unixnu.com/porting/device-repository) | Layout and configuration of this repository |
| [Porting records](https://unixnu.com/porting/records) | Format of `porting.toml` |
| [docs/linux-build.md](docs/linux-build.md) | Build on Linux, tests in QEMU, runtime addon |
| [docs/first-boot.md](docs/first-boot.md) | USB drive, first start, log, backups, removal |
| [docs/boot-menu.md](docs/boot-menu.md) | Boot menu and macOS on the internal drive. Experimental and risky |
| [AGENTS.md](AGENTS.md) | Rules for changes |

## Credits and license

[NOTICE.md](NOTICE.md) lists the projects this port uses and the license of each part. Files written for this port are under
[BSD-2-Clause-Patent](LICENSE).

This project is not affiliated with or endorsed by Apple, ASUS or Qualcomm. macOS is a trademark of Apple Inc.
