# From build to first boot on the Zenbook A14

This has been run on one A14 (UX3407QA, BIOS 315): macOS 27.3 starts from the USB drive on all 8 cores and reaches its desktop,
and the keyboard and touchpad work. Wi-Fi is built in but does not work yet. There is no sound. Files and settings are kept in a file on the USB drive.
That part has only been tested in an emulator so far, so do not keep the only copy of anything there.

## Before you start

- **Save the BitLocker recovery key.** Changing Secure Boot can make Windows ask for it at the next start. In an
  administrator terminal, `manage-bde -status C:` shows whether the drive is encrypted, and
  `manage-bde -protectors -get C:` prints the recovery password. Keep it somewhere other than this laptop.
- **Use an external USB drive you can erase**, preferably a USB SSD. 32 GB is the least that works. Step 2 wipes it.
- Never select the internal NVMe in any step. The scripts refuse disks that are not USB, or that Windows boots from.

## 1. Get the boot bundle

`zenbook-a14-usb-root-esp.zip` holds the boot files and the scripts that write the drive. [linux-build.md](linux-build.md)
describes how it is made. `tools/build-on-mac.sh` makes one on a Mac with macOS 26.2 or later and Xcode 26.6.
Unpack it on the A14.

## 2. Write the USB drive

This erases the drive. In an administrator PowerShell, from the unpacked folder:

    Set-ExecutionPolicy -Scope Process Bypass
    Get-ChildItem -Recurse | Unblock-File
    .\make-usb.ps1

That lists the USB disks and changes nothing. Find your drive's number, then:

    .\make-usb.ps1 -DiskNumber N

The script refuses disks that are not USB or that Windows runs from, shows what is on the drive, and waits for you to
type `ERASE N`. It then makes a small boot partition and an exFAT data partition, downloads macOS from Apple straight
onto the drive (about 14 GB of downloads, 17.5 GB on the drive), checks it, and installs the boot files. Nothing large is
stored on the internal drive.

- If the download stops, run `.\make-usb.ps1 -DiskNumber N -Update` to resume it.
- For a newer bundle, run the same `-Update` command from the new folder. macOS is not downloaded again.
- What macOS saves is in `UniXNU\macos-27.3-26C5035r\mac-data.bin` on the drive, which takes the drive's free space. `-Update`
  keeps it. Add `-EraseMacData` to start over with a fresh macOS. Do not copy, move or defragment the file: the kernel finds it by
  its place on the drive, and Windows shows only its first blocks.
- `a14-reads.bin` in the same folder is the driver's list of what macOS read at the last starts. It reads that ahead at the next one, so
  the first start with a new drive is slower than the second. Delete it before `-Update` to begin a new list.
- With `mac-data.bin`, macOS hears that its storage is permanent, as on a Mac. If signing in fails or takes longer since then, add
  `a14-ephemeral=1` to `args` in the drive's `unixnu.toml`.
- `check-mac-data.ps1` (from an administrator PowerShell) checks that file and copies what is in it to `a14-parts` next to the
  bundle. It only reads the drive.
- Add `-UsbPort 1` to boot from the USB-C port nearest you. The default, 0, is the one nearest the hinge.

## 3. Boot

1. In Windows, use Settings > System > Recovery > Advanced startup to reach the UEFI settings. Turn Secure Boot off.
2. Unplug other USB devices. Plug the drive straight into the USB-C port chosen in step 2. The USB-A port cannot work:
   it is on a controller this port does not drive.
3. Choose the USB drive from the one-time boot menu. Leave the Windows boot entry and the boot order alone.
4. Film the screen from the moment the loader appears. The last line on the panel is the most useful evidence.
5. To stop, choose Shut Down from the Apple menu. If that does nothing, hold the power button until the laptop turns off.
   That loses the last seconds of changes, not more. Unplug the drive and start Windows as usual.

The touchpad acts as a MacBook's trackpad. If the pointer does not follow, or clicks do not register, press Ctrl+Alt+T: the
touchpad then acts as a plain mouse (one finger moves, two scroll, a press with two fingers is a right click). The same keys
switch back.

A kernel panic stays on the screen and is written to the USB drive. Photograph it, hold the power button, and read the log.

## 4. Read the log

Back in Windows, with the drive attached:

    python tools\read-yoga-boot-log.py <letter>:\UniXNU\macos-27.3-26C5035r\kernel-boot-log.bin > boot.txt

If it reports no committed logs, the kernel stopped before USB storage started, and the screen is the only evidence. macOS starts
with a black screen and a progress bar, because drawing each line of text held up the whole start by about 10 ms. To see the
kernel's text, add `vc-text=1` to `kernel_args` in `board.toml`, or to `args` in the drive's `unixnu.toml`.

| What you see | Where to look |
| --- | --- |
| Drive missing from the boot menu | Secure Boot, or the EFI partition's type |
| Loader text, then a reset or black screen | Loader memory map and `dts/zenbook_a14.dts` |
| Fewer than 8 cores in `up=` | `patches/armcpu/purwa-8-cpu.patch` |
| Stops at `A14 USB: root on USB-C port` | Wrong port, or `a14-usb-port` in `unixnu.toml` |

Logs can contain device identifiers. Do not commit them.

## Undo

Turn Secure Boot back on and unplug the drive. No step above changes the internal drive.
