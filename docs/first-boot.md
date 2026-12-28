# Start macOS on the Zenbook A14

This procedure writes an image to a USB drive, starts it on a UX3407QA and reads its log. The [device record](../porting.toml) has the
current status of each function.

## Prerequisites

- `zenbook-a14-usb-root-esp.zip` from [linux-build.md](linux-build.md) or `tools/build-on-mac.sh esp`.
- A USB drive of at least 32 GB. A USB SSD is preferable. Step 2 erases it.
- The BitLocker recovery key, stored outside this laptop. A change of Secure Boot can make Windows ask for it. In an administrator
  terminal, `manage-bde -status C:` shows whether the drive is encrypted and `manage-bde -protectors -get C:` prints the key.
- About 14 GB of downloads. macOS takes 17.5 GB on the drive.

Do not select the internal NVMe in any step. The scripts refuse disks that are not USB and disks that Windows starts from.

This page is about the USB drive only. macOS on the internal drive is experimental and can destroy Windows, see [boot-menu.md](boot-menu.md).

## Write the USB drive

1. Unpack the archive in Windows on the laptop.
2. Open PowerShell as administrator in the unpacked folder and list the USB disks:

   ```powershell
   Set-ExecutionPolicy -Scope Process Bypass
   Get-ChildItem -Recurse | Unblock-File
   .\make-usb.ps1
   ```

   Expected: a list of USB disks with their numbers. Nothing is changed.
3. Write the drive. Replace `N` with its number:

   ```powershell
   .\make-usb.ps1 -DiskNumber N
   ```

   The script shows the contents of the drive and waits for `ERASE N`. It creates an EFI partition and an exFAT partition, downloads
   macOS from Apple to the drive, checks it and installs the image. Expected: the first 12 digits of the manifest hash.

Options:

| Option | Effect |
| --- | --- |
| `-Update` | Resumes a download, or installs a newer image. Keeps macOS and the saved data |
| `-UsbPort 1` | Starts from the USB-C port nearest the user. The default 0 is the port nearest the hinge |
| `-EraseMacData` | With `-Update`: deletes the saved data and starts with a new Data volume |

## Start

1. In Windows, open Settings > System > Recovery > Advanced startup, go to the UEFI settings and turn Secure Boot off.
2. Disconnect other USB devices and docks. Connect the drive directly to the USB-C port selected above. The USB-A port cannot start macOS.
3. Select the USB drive in the one-time boot menu. Do not change the Windows boot entry or the boot order.
4. Expected: loader text, a progress bar, then the desktop. The first start with a new drive takes longer than the next ones, because
   `a14-reads.bin` does not have the list of files to read ahead yet.
5. To stop, choose Shut Down in the Apple menu. When that has no effect, hold the power button until the laptop turns off. The last
   seconds of changes are then lost.
6. Disconnect the drive and start Windows.

When the pointer does not follow the touchpad, press Ctrl+Alt+T. The touchpad then works as a mouse: one finger moves, two fingers
scroll, and a press with two fingers is a right click. The same keys return to trackpad mode.

A short press of the power button sends the laptop to sleep, and another one wakes it. A hold of more than two seconds is left to the
firmware, which turns the laptop off.

After the start, other devices can be connected:

| Port | Expected |
| --- | --- |
| USB-A | Mouse, USB 3 storage, webcam, USB microphone |
| The other USB-C port | USB devices at USB 2 speed. A dock with a screen shows a picture after about 8 s |
| HDMI | A picture. Choose the refresh rate in Settings > Displays |

When the battery does not charge, unplug the charger and connect it again, or use another charger. Some chargers are accepted only some of the times.

## Read the log

1. In Windows, connect the drive.
2. In the folder of this repository, replace `E` with the letter of the drive and run:

   ```powershell
   python tools\read-yoga-boot-log.py E:\UniXNU\macos-27.3-26C5035r\kernel-boot-log.bin > boot.txt
   ```

   Expected: the kernel log of the last run. When the tool reports no committed logs, the kernel stopped before USB storage started.
3. Compare the log with this table:

| Observation | Next check |
| --- | --- |
| The drive is missing in the boot menu | Secure Boot, and the type of the EFI partition |
| Loader text, then a reset or a black screen | The loader's memory map and `dts/zenbook_a14.dts` |
| `up=` is not `0xff` | `patches/armcpu/purwa-8-cpu.patch` |
| The log stops at `A14 USB: root on USB-C port` | The port in use, and `a14-usb-port` in `unixnu.toml` |
| A kernel panic on the screen | Photograph it, hold the power button, then read the log |

To show kernel text on the panel, add `vc-text=1` to `args` in `unixnu.toml` on the EFI partition. Each line takes about 10 ms.

A full log can contain network names, addresses and account names. Do not publish it.

## Saved data

| File in `UniXNU\macos-27.3-26C5035r` | Content |
| --- | --- |
| `mac-data.bin` | Files and settings of macOS. Do not copy, move or defragment it. The kernel uses its position on the drive |
| `a14-reads.bin` | Files that macOS read at the last starts. Delete it before `-Update` to create a new list |
| `kernel-boot-log.bin` | The kernel log. Its date does not change |

To check the saved data, run `check-mac-data.ps1` in an administrator PowerShell. It only reads the drive, and writes its
report to `a14-parts` next to the image.

### Backups

The files in macOS are on one USB drive, so keep a copy. Shut macOS down, plug the drive into Windows and run in an administrator PowerShell:

| Command | What it does |
| --- | --- |
| `backup-mac-data.ps1 -Folder C:\MacBackup -Keep 10 -Remember` | Makes a copy, keeps the newest 10, and remembers both choices |
| `backup-mac-data.ps1` | The next copy. Only what changed takes space |
| `backup-mac-data.ps1 -List`, `-Check` | Lists the copies, reads all of them again |
| `backup-mac-data.ps1 -Restore 3` | Puts copy 3 back on the drive, after a copy of what is there now. `0` is the newest |
| `backup-mac-data.ps1 -Image D:\mac.dmg -Seed ...\scratch-data.img` | Makes a disk image that another Mac opens, to get single files |

Without `-Keep` or `-MaxGB` nothing is ever removed. A copy that would leave less than 20 GB free is refused (`-KeepFreeGB`).
The copies are not encrypted. A restore needs the same first disk as the copy (`scratch-data.img`), and says so when it is another one.

Time Machine is not tested, neither with a network drive nor with a USB drive in one of the other ports.

### When the power goes or the drive is pulled

After a panic, a power cut or a held power button macOS goes on from its last save. It saves at least every 5 seconds while something
changes, and whenever a program asks for its files to be safe. What was written after the last save is lost. Do not pull the drive while
macOS runs: until it is back, changes wait in memory, and at 512 MB writing fails.

### Free space

macOS shows a disk of 64 GB, also when `mac-data.bin` is smaller. When the file is full, writing fails although macOS shows free space.
`sysctl kern.a14_space=1` in Terminal makes macOS count only the space that the file has, from the next start on. 0 turns it off again.

macOS sees `mac-data.bin` as permanent storage. When login fails, add `a14-ephemeral=1` to `args` in `unixnu.toml`.

## Remove

Turn Secure Boot on and disconnect the drive. The internal drive has not been changed.

## Next steps

- Record the result in [results.md](results.md) and [porting.toml](../porting.toml).
- [Bring-up order](https://unixnu.com/porting/bring-up)
- [Log capture](https://unixnu.com/porting/log-capture)
