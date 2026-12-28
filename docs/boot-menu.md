# Boot menu for Windows and macOS

A menu that starts when the laptop is turned on. It offers macOS from the internal drive, Windows, and macOS from the USB drive.

> **Warning: this can destroy Windows and every file on the laptop.** It makes the partition of Windows smaller, adds two partitions to the
> internal drive and changes the boot order. **One laptop has done it, once, on 2026-12-28.** It is not a recommended installation. Use the
> [external USB drive](first-boot.md).

## State

| Part | Where it has run |
| --- | --- |
| Making C: smaller, the two partitions, copying macOS, the menu | One laptop, once |
| Windows, chosen in the menu | The same laptop |
| macOS from the internal drive | The same laptop: one trial start and two starts that save files, without an error of the drive and without a panic |
| `-Do Update`, a newer version | Virtual drives and QEMU only |
| `-Undo`, taking an installation back | Virtual drives and QEMU only |
| A power cut while NTFS's table moves, C: gets smaller or the partitions change | Not tested |
| Another laptop, another firmware version, another drive | Not tested |

The kernel in this repository only reads the internal drive. The kernel that ran on the laptop has more patches, which are not in this repository.
**The installer is locked on real drives.** `Assert-Allowed` in the script is the lock: in Windows the script checks, plans and stops. So this page
describes how the installation works. It is not a procedure to follow.

Known faults of macOS on the internal drive (`03dc640`):

- A restart or shutdown stays black for 17 to 20 s longer than from the USB drive.
- The sign-in takes 9 to 19 s longer.
- The USB-C port nearest the hinge does not work.
- The size of macOS's disk goes up and down by 2 GB at each start.

macOS on the USB drive and macOS on the internal drive have separate files. A file saved in one does not appear in the other.

## What the menu does

| Choice | What happens |
| --- | --- |
| macOS | Starts the kernel from the partition "A14 boot" |
| Windows | Tells the firmware to start its own Windows entry once, and restarts. This takes one more restart |
| macOS from the USB drive | Starts the drive's own loader, with the drive's own files. The drive can be plugged in while the menu shows |
| Shut down | Turns the laptop off |

The last system chosen starts after 5 seconds. Windows updates restart several times, and each restart then goes back to Windows.

If "A14 boot" is damaged, the firmware goes on to its next entry, which is Windows. If the menu itself hangs, turn the laptop off and
choose Windows or the USB drive in the firmware's own boot menu.

## BitLocker

Look first, in an administrator terminal. This changes nothing:

    manage-bde -status C:

| It says | Meaning |
| --- | --- |
| Protection Off, Key Protectors: None Found | C: is encrypted, but its key is stored on the drive without protection. There is no recovery key, and Windows does not ask for one |
| Protection On | A recovery key exists, and the rest of this section applies |

Windows leaves protection off while it has only local accounts. It switches protection on by itself when an administrator signs in with a
Microsoft account, and saves the recovery key in that account
([Microsoft](https://learn.microsoft.com/en-us/windows/security/operating-system-security/data-protection/bitlocker/)). So look again before
each step of the move, and after such a sign-in. If protection is on, get the key from <https://account.microsoft.com/devices/recoverykey>
and keep it somewhere other than the laptop. The menu needs no change: it starts Windows in the way that suits both cases.

### With protection on

BitLocker's key is released only when the TPM has measured the expected start. With Secure Boot off, the usual registers are 0, 2, 4 and 11;
with it on, 7 and 11 ([Microsoft](https://learn.microsoft.com/en-us/windows-hardware/design/device-experiences/oem-bitlocker)). Register 4 holds
the programs that were started. A menu that starts Windows itself is in it, and
[Windows then asks for the recovery key](https://bugzilla.redhat.com/show_bug.cgi?id=2049849). This menu restarts instead, so that Windows starts
without it.

Measured in QEMU with a software TPM and a stand-in for Windows' boot manager:

| Start | Registers 0, 2, 4, 7, 11 |
| --- | --- |
| Windows from the firmware | reference |
| Windows from this menu | the same |
| Windows' file started directly by a menu | register 4 differs |

| Change | Will Windows ask for the recovery key? |
| --- | --- |
| Choosing Windows in this menu | Not expected |
| New partitions, a new boot entry, another boot order | Not expected: they are measured into registers 1 and 5, which are not in the usual sets |
| Turning Secure Boot on or off | Can happen. The menu and the USB drive both need it off |
| A firmware (BIOS) update | Can happen, with or without this menu |

The laptop's firmware can measure other things than QEMU's, and its registers have not been read. Have the recovery key
at hand.

This shows which registers BitLocker uses, once protection is on. It does not print the recovery key:

    manage-bde -protectors -get C: -Type TPM

## Partitions

The existing partitions keep their places. Only C: becomes smaller, from Windows.

| Partition | Type | Size | Written by |
| --- | --- | --- | --- |
| Everything before C: | unchanged | | |
| C: | unchanged | smaller | Windows |
| A14 boot, FAT32 | EFI system, `C12A7328-F81F-11D2-BA4B-00A0C93EC93B` | 1 GB | The installer, and the loader's log `yoga-boot.log` at each start. Never the macOS kernel |
| A14 macOS | `41313443-4D41-434F-8053-556E69584E55` | 235 GB unless asked otherwise (`-MacGB`), in whole MiB | macOS |
| Recovery and the last FAT partition | unchanged | | |

Windows' own EFI partition has 260 MB, and the boot files take more than 300 MB, so they get a partition of their own.

"A14 boot" holds the menu as `\EFI\UniXNU\menu.efi`, `\EFI\UniXNU\unixnu.toml`, made from [tools/boot-menu.toml](../tools/boot-menu.toml), and a folder in
`Payloads` for each installed version: the current one and the one before. The kernel finds its partition with `a14-internal=` and the partition's unique ID.

## Moving macOS to the internal drive

[tools/install-internal.ps1](../tools/install-internal.ps1) does this in steps. Most of them can be taken back with `-Undo`, which has
not run on a real drive after macOS was installed. **The steps are locked.** The lock lets a step through only on a virtual drive, with files in place of
the firmware's variables.

### Check

This changes nothing. It opens the internal drive for reading only, to compare its partition table with what Windows says. In an administrator
PowerShell:

    .\install-internal.ps1

| It says NO when | |
| --- | --- |
| The laptop | is another model, runs on its battery, or its internal drive is not a healthy NVMe drive with GPT |
| C: | is not NTFS, or would have less than 40 GB free (`-KeepFreeGB`). It says how much to clear |
| C: | cannot get small enough because of one file. It names the file and what to do about it |
| BitLocker | is encrypting or decrypting C: right now. With protection on, it reminds of the recovery key |
| Secure Boot | is on |
| The partition table | is damaged, or Windows and the drive disagree about it |
| The firmware | has no entry for Windows, which the menu needs |
| The USB drive's files (`-Media`) or the bundle (`-Bundle`) | are damaged, or macOS in the bundle only reads from the internal drive. That is every bundle built from this repository |

### First on the laptop

`python3 tools/make-laptop-scripts.py FOLDER` makes the small scripts for a real laptop. They ran on one laptop. The ones that change
something are locked. The order, from what only reads to what changes the drive:

| | Changes | Taken back | What can go wrong |
| --- | --- | --- | --- |
| 1. `check-internal.ps1` in an administrator PowerShell | Nothing. Windows adds a line to its event log and a helper to the temporary files | Nothing to take back | An answer is missing or wrong |
| 2. The menu on the real screen with the real keyboard: start from the USB drive and press Down within its 3 seconds, then Up, then choose Restart | Nothing. This is what each start from the USB drive shows | Nothing to take back | No key works. After 3 seconds macOS starts from the USB drive |
| 3. `once-windows.ps1 -Do`, a restart, then the script without `-Do`. **Locked** | One value in the firmware's memory (`BootNext`), which the firmware deletes at the next start. It is what the menu writes for Windows | `-Undo` before the restart | The firmware ignores it: then Windows starts as always, and the value stays until `-Undo` |
| 4. `shrink-c.ps1`, with `move-table.ps1` next to it: the steps up to `Shrink` below and nothing after them. **Locked** | C: and Windows' settings for it | `-Undo Shrink`, `-Undo PageFile`. Deleted restore points do not come back | A power cut in the middle is not tested |
| 5. The installer's other steps, from `-Do Partitions` | The internal drive | `-Undo`, see below | See below |

Step 2 is about the screen and the keyboard only: the USB drive's menu has no choice for Windows. Step 3 shows that the script can write to the firmware and
that the firmware clears the value. The next start is Windows in any case, so it does not show which of the two the firmware followed.

### Steps

Required before the first step: a full copy of Windows and of all files on another drive, a Windows installer stick that starts on the laptop, and the
free space on C:. `-WindowsCanBeReplaced` confirms this. Keep the USB drive as it is, so that macOS can still start from it.

| Step | What it does | `-Undo` with the same name |
| --- | --- | --- |
| `-Do Journal` | Only when this file is in the way: deletes Windows' list of changed files | Not needed. Windows makes a new one |
| `-Do Hibernation` | Only when its file is in the way: turns hibernation off | Turns it on |
| `-Do RestorePoints` | Deletes C:'s restore points | Not possible |
| `-Do PageFile`, then restart Windows | Writes down the settings of the page file, then turns it off. Turn it on again after `-Do Shrink` | Gives the page file its settings back, from the next start on |
| `-Do Table` | Moves the end of NTFS's table of files to the front part of C:, with the function that Windows has for it. Needs `move-table.ps1` next to the script | Not needed |
| `-Do Shrink` | Copies the partition table and the boot order to `C:\ProgramData\A14 macOS`, then makes C: smaller | Gives C: its size back |
| `-Do Partitions` | Makes "A14 boot" and "A14 macOS" in the free space | Removes these two, and no other |
| `-Do Files` | Formats "A14 boot", copies the menu and the kernel, then macOS, and reads all of it back. `-KeepMacFiles` brings the files along that macOS saved on the USB drive | Clears macOS's header, so that it does not start |
| `-Do TryMenu` | Adds the menu to the firmware's list, last, and starts it **once**. The start after that is Windows, whatever happens | Removes the entry |
| `-Do SaveFiles` | Ends the trial (see below). Run `-Do TryMenu` again after it, which starts the menu once more | macOS starts as a trial again |
| `-Do MenuFirst` | Puts the menu first | Puts Windows first |

`-Undo All` takes back everything from the menu to C:'s size. Taking back macOS loses its files on the internal drive, so that also needs
`-EraseMacData`.

`-Do Files` needs `-Media D:\UniXNU\macos-27.3-26C5035r -Bundle FOLDER -Menu menu.efi`. After it, do not start macOS from the USB drive before the first start
from the internal drive: what macOS saves there in between does not come along.

The first starts are a **trial**: the menu says "macOS, trial (saves nothing)" and gives the kernel `,trial` after the partition's ID. macOS then looks new,
shows none of the saved files, keeps its changes in memory, and writes only its log to the drive. USB ports, HDMI,
camera, Bluetooth and the processor's speed control stay off in a trial, because their drivers may not write their marks. Run `-Do SaveFiles` when
the trial went well. From the first start after it, new files are on the internal drive only. The USB drive keeps the ones from before.

After a start, `tools/read-internal-log.ps1` brings macOS's log and the loader's log from the internal drive into two files. It only reads the drive.

After `-Do TryMenu`, restart and choose Windows in the menu. Expected: Windows starts and does not ask for a key. A large Windows update can put
Windows first again. `-Do MenuFirst` brings the menu back.

If a step breaks off, run it again, or take it back. For `Shrink`, take it back first. The script writes down what it is about to do before each
change and looks at the drive again after it. It stops if any other partition changed.

A file under `\$Extend\$Deleted` in the way is one that was deleted while a program still has it open. Restart Windows, close the other programs and
look again.

Windows names only the last file in the way. Without a step, the script says which of the steps for restore points, page file and table are left.

### A new version

A new version comes as a bundle, as for the USB drive. It has to be built with the kernel that writes to the internal drive. Bundles for the USB drive do
not fit. This has run on virtual drives only. In Windows:

    .\install-internal.ps1 -Do Update -Bundle FOLDER [-Menu menu.efi]

| | |
| --- | --- |
| Replaced | The kernel and the port's other files on "A14 boot", about 305 MB. The menu itself only with `-Menu` |
| Kept | macOS's files, apps and settings, the macOS system, Windows, the partitions |
| Also changed | The drivers' marks of a start that did not come back, so that they try again |

The version before stays on the drive. If the new one does not start, choose "macOS, the version before" in the menu. That needs no Windows and stays
the default until something else is chosen. `-Undo Update` makes it the only version again. macOS's files stay as they are in both directions: going
back does not bring back a file that was changed or deleted since.

If an update breaks off, the menu still names the version from before. Run the same command again. The test stops the script at different moments; it
does not cut the power. FAT32 has no protection against that. If "A14 boot" is damaged, the laptop starts Windows, and macOS's files are not affected.

What this cannot do:

- **Going back over a change of how files are saved.** An older kernel would not open them and would start with an empty disk. Kernels say which
  format they use (`A14-STORE-FORMAT-` and a number). If a new version raises it, the script stops, and goes on only with `-NoWayBack`. It then keeps
  no older version. The USB drive's files have format 0, and those on the internal drive format 1.
- **Another macOS system**, such as 27.4. The kernel does not let macOS write to its system area, so Apple's own updater cannot install one.
  macOS also changes its files for a new system, so there would be no simple way back. The script refuses such a version.
- **An update from macOS.** macOS never writes to "A14 boot", so each update needs a start of Windows.
- **More than one version back.** "A14 boot" has room for two and the next one.

If Windows does not start any more, start from a Windows installer stick or the USB drive. The copies of the partition table are of no use on C: then,
so put the folder `C:\ProgramData\A14 macOS` on another drive after the first step.

## Build and test

The menu is UniXNU's own boot manager with [a patch](../patches/boot-menu/unixnu-boot-menu.patch) that adds `boot-next`, `remember`, `volume = "usb"`,
drivers per entry and `details`. It is not in `patches/unixnu`, so the USB drive's loader is built without it. In a UniXNU checkout at `6f346bb`:

    git apply ../UniXNU-zenbook-a14/patches/boot-menu/unixnu-boot-menu.patch
    UNIXNU_EDK2=MU_BASECORE package/build.sh -b RELEASE

Then, with `qemu-system-arm`, `qemu-efi-aarch64`, `swtpm`, `mtools`, `dosfstools`, `clang` and `lld`:

    python3 tests/emulator/boot-menu/run.py --menu UniXNU.efi --loader XnuTest.efi --old-menu BOOTAA64.EFI --work /tmp/boot-menu

`--old-menu` is the loader of an existing USB drive. Expected: `boot menu: PASS, 7 cases`, in about two minutes.

`python3 tests/emulator/boot-menu/install.py` with the options below and `--pack FOLDER` makes a folder for a test in Windows. `test-install.ps1` in it runs
every step on a virtual drive with small test files, looks at the drive after each, and takes everything back. It does not change a real drive or the
firmware. It passed in Windows 11 on December 28, 2026. Earlier runs showed that Windows' command
`Set-Partition` gives a partition the ID of another one when partition numbers do not follow the places on the drive, so the installer does not use it.

The script's test also needs `pwsh`, `sgdisk` and the internal drive's format (`package/a14-nvme/A14Partition.h`, `tests/emulator/internal-image.py`)
in `FOLDER`. These two files belong to the kernel that writes to the internal drive
and are not in this repository:

    python3 tests/emulator/boot-menu/install.py --menu UniXNU.efi --loader XnuTest.efi --format FOLDER --work /tmp/install

Expected: `install: PASS, 8 cases`, in about three minutes. Stand-ins for Windows' commands ([fake-windows.ps1](../tests/emulator/boot-menu/fake-windows.ps1))
work on an image with the A14's partition table. The test

- runs every step and takes everything back: the partition table, the firmware's entries and every other partition are as before,
- lets each command that changes a partition break off, before and after its work, and then finishes the installation, and takes it back,
- has the kernel's own code read macOS's partition, and compares its parts with those from `internal-image.py`,
- starts the result in QEMU: the menu once, then Windows' stand-in, then the menu first, then Windows' stand-in by key,
- updates to a new version, starts both versions from the menu, goes back, and cuts updates off at different moments,
- checks that no step runs without the lock's consent.

Not covered by the tests on Linux: Windows itself, whose commands may behave differently from their stand-ins. `test-install.ps1` ran all steps in
Windows PowerShell 5.1 on a virtual drive. On December 28, 2026 the steps of an installation ran on one laptop. macOS opened the files of the USB
drive, its disk grew to the size of the partition, and the second start had everything that the first one saved. `-Do Update` and taking an installation
back have not run on a real drive.
