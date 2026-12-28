# Installs macOS next to Windows on the internal drive, in steps that can each be undone. Without -Do or -Undo it checks the laptop, plans
# the two partitions and stops there. See docs/boot-menu.md.
#
#   install-internal.ps1 [-MacGB 235] [-Media FOLDER] [-Bundle FOLDER -Menu FILE]       checks and plans; changes nothing
#   install-internal.ps1 -Do STEP -WindowsCanBeReplaced [...]                          LOCKED: see Assert-Allowed
#   install-internal.ps1 -Undo STEP
#
# The steps, in this order:
#   Journal      only when the check says so: deletes Windows' list of changed files, which can keep C: from getting smaller
#   Hibernation  only when the check says so: turns hibernation off, whose file can do the same
#   RestorePoints  only when there are any: deletes C:'s restore points. This one cannot be taken back
#   PageFile     turns Windows' page file off from the next start on, until -Undo PageFile
#   Table        moves the end of NTFS's table of files to the front part of C: (move-table.ps1, next to this script)
#   Shrink       makes C: smaller
#   Partitions   makes "A14 boot" and "A14 macOS" in the free space
#   Files        copies the menu, the kernel and macOS (-Media, -Bundle, -Menu; -KeepMacFiles brings the USB drive's saved files along)
#   TryMenu      adds the menu to the firmware's list, last, and starts it once. The start after that is Windows again
#   SaveFiles    ends the trial: until then macOS on the internal drive starts like new each time and saves nothing but its log. Then TryMenu again
#   MenuFirst    puts the menu first
# Later, for a new version (-Bundle, and -Menu if the menu changed):
#   Update       replaces the port's own files on "A14 boot" and keeps macOS's files. The version before stays in the menu; -Undo Update goes back
# -Undo takes them back in the opposite order; "All" takes back all of them.
[CmdletBinding()]
param(
    [ValidateSet('Journal', 'Hibernation', 'RestorePoints', 'PageFile', 'Table', 'Shrink', 'Partitions', 'Files', 'TryMenu', 'SaveFiles', 'MenuFirst', 'Update')][string]$Do,
    [ValidateSet('Update', 'MenuFirst', 'SaveFiles', 'TryMenu', 'Files', 'Partitions', 'Shrink', 'Table', 'PageFile', 'RestorePoints', 'Hibernation', 'Journal', 'All')][string]$Undo,
    # There is a full copy of Windows on another drive, or nothing on C: that could not be downloaded again and a Windows installer stick at hand.
    [switch]$WindowsCanBeReplaced,
    # BitLocker protects C:, and its recovery key is written down somewhere other than this laptop.
    [switch]$HaveRecoveryKey,
    # Size of the partition for macOS. About 17 GB of it are the system.
    [ValidateRange(40, 4096)][int]$MacGB = 235,
    # What Windows has to keep free on C: after that.
    [ValidateRange(20, 4096)][int]$KeepFreeGB = 40,
    # The folder on the USB drive with root-windows.img, a14-adsp.bin, a14-zap.bin and mac-data.bin (D:\UniXNU\macos-27.3-26C5035r).
    [string]$Media,
    # The folder of a bundle, and the boot menu (docs/boot-menu.md).
    [string]$Bundle,
    [string]$Menu,
    # Files: bring the files that macOS saved on the USB drive along. The USB drive keeps its own.
    [switch]$KeepMacFiles,
    # Files, and undoing them: a macOS on the internal drive and its files may be lost.
    [switch]$EraseMacData,
    # Update: take a version even if the one before it cannot open macOS's files afterwards.
    [switch]$NoWayBack,
    # Tests only: the file of an emulated drive and a folder with the firmware's variables, instead of the real ones.
    [string]$Image,
    [string]$Firmware
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$MiB = [int64]1MB
$Page = 4096
$MacType = '41313443-4d41-434f-8053-556e69584e55'
$EspType = 'c12a7328-f81f-11d2-ba4b-00a0c93ec93b'
$BasicType = 'ebd0a0a2-b9e5-4433-87c0-68b6b72699c7'
$BootBytes = [int64]1GB
$Global = '{8be4df61-93ca-11d2-aa0d-00e098032b8c}'
$StateFolder = Join-Path $env:ProgramData 'A14 macOS'
$StatePath = Join-Path $StateFolder 'install.json'
$PageFilePath = Join-Path $StateFolder 'page-file.json'
$Separator = [IO.Path]::DirectorySeparatorChar
$LogBlocks = 1027
$TrialTitle = 'macOS, trial (saves nothing)'
$ReadsBlocks = 64
$script:problems = @()
$script:blocker = ''   # what keeps C: from getting smaller
$script:wanted = 0     # how small C: would have to get, when Windows says that it cannot

function Add-Problem([string]$Text) { $script:problems += $Text; Write-Output "NO    $Text" }
function Add-Good([string]$Text) { Write-Output "ok    $Text" }
function Add-Note([string]$Text) { Write-Output "note  $Text" }
function Format-Size([int64]$Bytes) { [string][math]::Round($Bytes / 1GB, 1) + ' GB' }

if (-not ('ZenbookA14.Install' -as [type])) {
    Add-Type -TypeDefinition @'
namespace ZenbookA14 {
    using System;
    using System.Runtime.InteropServices;
    public static class Install {
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        public static extern Microsoft.Win32.SafeHandles.SafeFileHandle CreateFile(string name, uint access, uint sharing, IntPtr security, uint disposition,
            uint flags, IntPtr template);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        public static extern bool MoveFileEx(string source, string destination, uint flags);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern uint GetFirmwareEnvironmentVariableExW(string name, string guid, byte[] data, uint size, out uint attributes);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool SetFirmwareEnvironmentVariableExW(string name, string guid, byte[] data, uint size, uint attributes);
        [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
        [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
        [DllImport("advapi32.dll", SetLastError = true)] static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool LookupPrivilegeValueW(string system, string name, out long id);
        [StructLayout(LayoutKind.Sequential, Pack = 4)] struct Privilege { public uint Count; public long Id; public uint Attributes; }
        [DllImport("advapi32.dll", SetLastError = true)]
        static extern bool AdjustTokenPrivileges(IntPtr token, bool none, ref Privilege wanted, uint size, IntPtr old, IntPtr oldSize);

        // Windows lets an administrator read and write the firmware's variables, once the program asks for that right.
        static void AskForFirmware() {
            IntPtr token;
            Privilege wanted = new Privilege();
            wanted.Count = 1;
            wanted.Attributes = 2;
            if (!OpenProcessToken(GetCurrentProcess(), 0x28, out token)) throw new System.ComponentModel.Win32Exception();
            try {
                if (!LookupPrivilegeValueW(null, "SeSystemEnvironmentPrivilege", out wanted.Id) ||
                    !AdjustTokenPrivileges(token, false, ref wanted, 0, IntPtr.Zero, IntPtr.Zero) || Marshal.GetLastWin32Error() != 0)
                    throw new System.ComponentModel.Win32Exception();
            } finally { CloseHandle(token); }
        }
        // The variable without its attributes, or null when there is none.
        public static byte[] GetVariable(string name, string guid) {
            AskForFirmware();
            byte[] data = new byte[8192];
            uint attributes, size = GetFirmwareEnvironmentVariableExW(name, guid, data, (uint)data.Length, out attributes);
            int error = Marshal.GetLastWin32Error();
            if (size == 0 && error == 203) return null;
            if (size == 0) throw new System.ComponentModel.Win32Exception(error);
            Array.Resize(ref data, (int)size);
            return data;
        }
        // Kept over restarts, for the firmware and for systems. No data deletes the variable.
        public static void SetVariable(string name, string guid, byte[] data) {
            AskForFirmware();
            if (!SetFirmwareEnvironmentVariableExW(name, guid, data, (uint)data.Length, 7)) throw new System.ComponentModel.Win32Exception();
        }
        public static uint Crc32(byte[] data, int from, int count) {
            uint crc = 0xFFFFFFFFu;
            for (int i = from; i < from + count; i++) {
                crc ^= data[i];
                for (int k = 0; k < 8; k++) crc = (crc & 1) != 0 ? 0xEDB88320u ^ (crc >> 1) : crc >> 1;
            }
            return ~crc;
        }
        // How the kernel names the first disk (seedIdentity in UniXNU's SeedDisk.h) in what it saves: a sum over the disk's size and each page that
        // is not all zeros, with its number. The file has a list of stretches and then their content.
        public static string DiskSum(string path) {
            byte[] page = new byte[4096], mark = System.Text.Encoding.ASCII.GetBytes("SHNGSEED2");
            using (var data = new System.IO.BinaryReader(System.IO.File.OpenRead(path)))
            using (var sha = System.Security.Cryptography.SHA256.Create()) {
                string kind = System.Text.Encoding.ASCII.GetString(data.ReadBytes(8));
                data.ReadBytes(8);
                long size = data.ReadInt64(), count = data.ReadInt64();
                // The kernel names a disk of 2 GiB or less in another way. This system's has 64 GiB.
                if (kind != "DBRDISK1" || size <= 1L << 31 || count < 1 || count > 1 << 20) throw new System.IO.InvalidDataException(path + " is not a first disk.");
                long[] places = new long[2 * count];
                for (long i = 0; i < places.Length; i++) places[i] = data.ReadInt64();
                sha.TransformBlock(mark, 0, mark.Length, null, 0);
                sha.TransformBlock(BitConverter.GetBytes(size), 0, 8, null, 0);
                for (long i = 0; i < places.Length; i += 2) {
                    if (places[i] % 4096 != 0 || places[i + 1] % 4096 != 0) throw new System.IO.InvalidDataException(path + " is not a first disk.");
                    for (long at = 0; at < places[i + 1]; at += 4096) {
                        page = data.ReadBytes(4096);
                        if (page.Length != 4096) throw new System.IO.EndOfStreamException(path + " is too short.");
                        if (System.Array.TrueForAll(page, b => b == 0)) continue;
                        sha.TransformBlock(BitConverter.GetBytes((places[i] + at) / 4096), 0, 8, null, 0);
                        sha.TransformBlock(page, 0, page.Length, null, 0);
                    }
                }
                sha.TransformFinalBlock(page, 0, 0);
                return BitConverter.ToString(sha.Hash).Replace("-", "");
            }
        }
        // The number after A14-STORE-FORMAT- in the kernel, or 0. It grows when an older kernel cannot open what this one saved.
        public static int Format(string path) {
            string next = After(path, "A14-STORE-FORMAT-", 3);
            int number = 0;
            for (int i = 0; next != null && i < next.Length && next[i] >= '0' && next[i] <= '9'; i++) number = 10 * number + next[i] - '0';
            return number;
        }
        public static bool Contains(string path, string text) { return After(path, text, 0) != null; }
        // The first place where a file has this text: the bytes that follow it there, or null.
        static string After(string path, string text, int count) {
            byte[] want = System.Text.Encoding.ASCII.GetBytes(text), buffer = new byte[1 << 20];
            using (var file = System.IO.File.OpenRead(path)) {
                int kept = 0, got;
                while ((got = file.Read(buffer, kept, buffer.Length - kept)) > 0) {
                    int end = kept + got;
                    for (int at = 0; (at = System.Array.IndexOf(buffer, want[0], at, end - at)) >= 0 && at + want.Length + count <= end; at++) {
                        int n = 1;
                        while (n < want.Length && buffer[at + n] == want[n]) n++;
                        if (n == want.Length) return System.Text.Encoding.ASCII.GetString(buffer, at + n, count);
                    }
                    kept = System.Math.Min(want.Length + count - 1, end);
                    System.Array.Copy(buffer, end - kept, buffer, 0, kept);
                }
            }
            return null;
        }
    }
}
'@
}

function Read-Bytes([IO.Stream]$Stream, [int64]$At, [int]$Count) {
    $bytes = New-Object byte[] $Count
    $null = $Stream.Seek($At, [IO.SeekOrigin]::Begin)
    $done = 0
    while ($done -lt $Count) {
        $got = $Stream.Read($bytes, $done, $Count - $done)
        if ($got -le 0) { throw "Short read at $At." }
        $done += $got
    }
    , $bytes
}

function Get-Ascii([byte[]]$Bytes, [int]$At, [int]$Count) { [Text.Encoding]::ASCII.GetString($Bytes, $At, $Count).TrimEnd([char]0) }

# The partitions of an image, from the first copy of its partition table.
function Get-ImageTable([IO.Stream]$Stream) {
    foreach ($block in 512, 4096) {
        $head = Read-Bytes $Stream $block 512
        if ((Get-Ascii $head 0 8) -ceq 'EFI PART') { break }
    }
    if ((Get-Ascii $head 0 8) -cne 'EFI PART') { throw 'The image has no GPT partition table.' }
    $length = [BitConverter]::ToInt32($head, 12)
    $crc = [BitConverter]::ToUInt32($head, 16)
    [Array]::Clear($head, 16, 4)
    $count = [BitConverter]::ToInt32($head, 80)
    if ($length -lt 92 -or $length -gt 512 -or [ZenbookA14.Install]::Crc32($head, 0, $length) -ne $crc -or $count -lt 1 -or $count -gt 256 -or
        [BitConverter]::ToInt32($head, 84) -ne 128) { throw 'The partition table is damaged.' }
    $entries = Read-Bytes $Stream ([BitConverter]::ToInt64($head, 72) * $block) ($count * 128)
    if ([ZenbookA14.Install]::Crc32($entries, 0, $entries.Length) -ne [BitConverter]::ToUInt32($head, 88)) { throw 'The partition table is damaged.' }
    $parts = @()
    for ($i = 0; $i -lt $count; $i++) {
        $id = New-Object byte[] 16
        [Array]::Copy($entries, $i * 128, $id, 0, 16)
        $type = ([Guid]$id).ToString()
        if ($type -eq [Guid]::Empty.ToString()) { continue }
        $own = New-Object byte[] 16
        [Array]::Copy($entries, $i * 128 + 16, $own, 0, 16)
        $first = [BitConverter]::ToInt64($entries, $i * 128 + 32)
        $last = [BitConverter]::ToInt64($entries, $i * 128 + 40)
        $parts += [pscustomobject]@{
            Number = $i + 1; Type = $type; Id = ([Guid]$own).ToString(); Offset = $first * $block; Size = ($last - $first + 1) * $block
            Name = [Text.Encoding]::Unicode.GetString($entries, $i * 128 + 56, 72).TrimEnd([char]0); Windows = $false
        }
    }
    $largest = $parts | Where-Object Type -eq $BasicType | Sort-Object Size -Descending | Select-Object -First 1
    if ($largest) { $largest.Windows = $true }
    [pscustomobject]@{ Parts = @($parts | Sort-Object Offset); End = ([BitConverter]::ToInt64($head, 48) + 1) * $block }
}

# This computer's drive, as Windows describes it. Only commands that ask.
function Get-LaptopTable {
    $system = Get-CimInstance Win32_ComputerSystem
    if ($system.Model -match 'UX3407QA') { Add-Good "This is a $($system.Model)" } else { Add-Problem "This is a $($system.Model), not a Zenbook A14 UX3407QA." }

    $windows = Get-Partition -DriveLetter C
    $disk = Get-Disk -Number $windows.DiskNumber
    if ($disk.BusType -ne 'NVMe' -or $disk.PartitionStyle -ne 'GPT' -or -not $disk.IsBoot) {
        Add-Problem "C: is on a drive that this script does not know ($($disk.BusType), $($disk.PartitionStyle))."
    } elseif ($disk.HealthStatus -ne 'Healthy' -or $disk.IsReadOnly -or $disk.IsOffline) { Add-Problem 'Windows reports a problem with the internal drive.' }
    else { Add-Good "Internal drive: $($disk.FriendlyName), $(Format-Size $disk.Size)" }

    $volume = Get-Volume -DriveLetter C
    if ($volume.FileSystem -ne 'NTFS') { Add-Problem "C: is $($volume.FileSystem), not NTFS." }
    # What keeps Windows from making C: smaller.
    $limits = Get-PartitionSupportedSize -DriveLetter C
    $power = Get-CimInstance Win32_Battery | Select-Object -First 1
    if ($power -and $power.BatteryStatus -eq 1) { Add-Problem 'The laptop runs on its battery. Plug the charger in.' } else { Add-Good 'The laptop is on its charger' }

    $lock = Get-BitLockerVolume -MountPoint 'C:'
    if ("$($lock.VolumeStatus)" -match 'InProgress|Paused') {
        Add-Problem "BitLocker is still working on C: ($($lock.VolumeStatus)). Let it finish first."
    } elseif ("$($lock.ProtectionStatus)" -ne 'Off') {
        Add-Note 'BitLocker protects C:. Have the recovery key somewhere other than this laptop before anything changes.'
    } else { Add-Good 'BitLocker protection is off, so Windows cannot ask for a recovery key now' }

    $secure = $null
    try { $secure = Confirm-SecureBootUEFI } catch { Add-Note 'Windows does not say whether Secure Boot is on. It has to be off.' }
    if ($secure) { Add-Problem 'Secure Boot is on. The menu needs it off, as the USB drive does.' }
    elseif ($null -ne $secure) { Add-Good 'Secure Boot is off' }

    $parts = Get-Partition -DiskNumber $disk.Number | Sort-Object Offset | ForEach-Object {
        [pscustomobject]@{
            Number = $_.PartitionNumber; Type = "$($_.GptType)".Trim('{}').ToLowerInvariant(); Id = "$($_.Guid)".Trim('{}').ToLowerInvariant()
            Offset = [int64]$_.Offset; Size = [int64]$_.Size; Name = "$($_.Type)"; Windows = $_.Offset -eq $windows.Offset
        }
    }
    if ($disk.LogicalSectorSize -ne 512) { Add-Problem "The internal drive has blocks of $($disk.LogicalSectorSize) bytes, not 512." }
    [pscustomobject]@{ Disk = $disk.Number; Parts = @($parts); End = [int64]$disk.Size - $MiB; Protected = "$($lock.ProtectionStatus)" -ne 'Off'; Smallest = [int64]$limits.SizeMin; Used = [int64]($volume.Size - $volume.SizeRemaining) }
}

# Windows says in its event log which file stopped it from making C: smaller. It does that at each question about the smallest size.
function Get-Blocker {
    $event = Get-WinEvent -FilterHashtable @{ LogName = 'Application'; Id = 259 } -MaxEvents 1 -ErrorAction SilentlyContinue
    # The words around the name are in Windows' own language; the name is the one with a backslash in front.
    if ($event -and "$($event.Message)" -match '(?m):\s+(\\\S[^\r\n]*?)\s*$') { $Matches[1] }
}
function Get-Advice([string]$File) {
    switch -Regex ($File) {
        '\$UsnJrnl' { return 'Windows'' list of changed files is in the way: -Do Journal.' }
        'hiberfil\.sys' { return 'The hibernation file is in the way: -Do Hibernation.' }
        '(pagefile|swapfile)\.sys' { return 'The page file is in the way: -Do PageFile.' }
        'System Volume Information' { return 'A restore point is in the way: -Do RestorePoints.' }
        '\$Mft' { return 'Windows'' table of files is in the way: -Do Table.' }
        '.' { return "This file is in the way: $File" }
    }
    'Windows does not say which file is in the way. Restart Windows, then look again.'
}

# Where everything goes: C: keeps its start and gets smaller, then "A14 boot", then "A14 macOS" right before whatever follows C: now.
# Nothing else moves. Answers nothing when it does not fit.
function Get-Plan($Table) {
    $windows = @($Table.Parts | Where-Object Windows)
    if ($windows.Count -ne 1 -or $windows[0].Type -ne $BasicType) { Add-Problem 'Windows'' partition was not found.'; return }
    $c = $windows[0]
    $previous = $null
    foreach ($part in $Table.Parts) {
        if ($previous -and $part.Offset -lt $previous.Offset + $previous.Size) { Add-Problem "Partitions $($previous.Number) and $($part.Number) overlap."; return }
        $previous = $part
    }
    $next = @($Table.Parts | Where-Object { $_.Offset -gt $c.Offset }) | Select-Object -First 1
    $end = if ($next) { $next.Offset } else { $Table.End }
    $macBytes = [int64]$MacGB * 1GB
    $macStart = $end - $end % $MiB - $macBytes
    $bootStart = $macStart - $BootBytes
    $size = $bootStart - $c.Offset
    $size -= $size % $MiB
    if ($size -lt 64GB) { Add-Problem "C: has only $(Format-Size $c.Size). That is too small for both systems."; return }
    if ($Table.PSObject.Properties['Smallest']) {
        if ($size - $Table.Used -lt [int64]$KeepFreeGB * 1GB) {
            Add-Problem ("C: holds $(Format-Size $Table.Used) and would have to become $(Format-Size $size). To leave Windows $KeepFreeGB GB free, clear " +
                         "$([math]::Ceiling(($Table.Used + [int64]$KeepFreeGB * 1GB - $size) / 1GB)) GB, or choose a smaller -MacGB.")
            return
        }
        if ($size -lt $Table.Smallest) {
            $script:blocker = Get-Blocker
            $script:wanted = $size
            Add-Problem "C: would have to become $(Format-Size $size), but Windows can only make it $(Format-Size $Table.Smallest) now. $(Get-Advice $script:blocker)"
            return
        }
    }
    [pscustomobject]@{ Windows = $c; WindowsSize = $size; BootStart = $bootStart; MacStart = $macStart; MacSize = $macBytes; Next = $next }
}

# The system volume as tools/usb-root makes it: a header with a checksum, then volumes whose checksums are in the header.
function Get-RootInfo([string]$Path) {
    $length = (Get-Item -LiteralPath $Path).Length
    $file = [IO.File]::OpenRead($Path)
    try { $head = Read-Bytes $file 0 $Page } finally { $file.Dispose() }
    $sha = [Security.Cryptography.SHA256]::Create()
    try { $sum = [BitConverter]::ToString($sha.ComputeHash($head, 0, 4064)) } finally { $sha.Dispose() }
    if ((Get-Ascii $head 0 8) -cne 'SHNGROOT' -or [BitConverter]::ToInt64($head, 16) -ne $length -or $length % $Page -or
        [BitConverter]::ToString($head, 4064, 32) -ne $sum) { throw "$Path is damaged or not complete. Run make-usb.ps1 again." }
    $volumes = for ($i = 0; $i -lt [BitConverter]::ToInt32($head, 12); $i++) {
        $at = 24 + 128 * $i
        [pscustomobject]@{ Name = Get-Ascii $head $at 32; Offset = [BitConverter]::ToInt64($head, $at + 32); Size = [BitConverter]::ToInt64($head, $at + 40)
                           Sha256 = [BitConverter]::ToString($head, $at + 56, 32) }
    }
    [pscustomobject]@{ Path = $Path; Length = $length; Volumes = @($volumes) }
}

# Checks the bundle against its own manifest, and that its macOS can run from the internal drive.
function Get-BundleInfo([string]$Path, [bool]$Emulator) {
    $manifest = Get-Content -Raw -LiteralPath (Join-Path $Path 'manifest.json') | ConvertFrom-Json
    $payloads = Join-Path $Path 'esp/EFI/UniXNU/Payloads'
    $names = @($manifest.sha256.PSObject.Properties.Name | Where-Object { $_ -match '^esp/EFI/UniXNU/Payloads/[\w.-]+$' } | ForEach-Object { $_.Split('/')[-1] })
    foreach ($name in @('DarwinBoot.efi', 'kernel.macho', 'kernel.macho.adt', 'kernel.macho.trustcache', 'kernel.macho.crypto-hmac.json',
                        'kernel.macho.vroot', 'scratch-data.img')) {
        if ($names -cnotcontains $name) { throw "The bundle has no $name." }
    }
    foreach ($name in $names) {
        if ((Get-FileHash -LiteralPath (Join-Path $payloads $name)).Hash -ne $manifest.sha256.PSObject.Properties["esp/EFI/UniXNU/Payloads/$name"].Value) {
            throw "$name in the bundle is damaged."
        }
    }
    $kernel = Join-Path $payloads 'kernel.macho'
    # What the kernel says of itself (package/a14-nvme). The one for the laptop needs its owner's yes, and does not exist before that.
    $emulatorOnly = [ZenbookA14.Install]::Contains($kernel, 'A14-NVME-WRITE-EMULATOR-ONLY')
    $laptop = [ZenbookA14.Install]::Contains($kernel, 'A14-NVME-WRITE-LAPTOP')
    if ($emulatorOnly -and $laptop) { throw 'This kernel says that it is for the emulator and for the laptop. That cannot be right.' }
    if (-not $emulatorOnly -and -not $laptop) { throw 'macOS in this bundle cannot run from the internal drive: it only reads there.' }
    if ($emulatorOnly -and -not $Emulator) { throw 'This bundle is for the emulator only.' }
    $id = (Get-FileHash -LiteralPath (Join-Path $Path 'manifest.json')).Hash.Substring(0, 8).ToLowerInvariant()
    [pscustomobject]@{ Payloads = $payloads; Names = $names; Arguments = [string]$manifest.boot_args; Id = $id; Format = [ZenbookA14.Install]::Format($kernel) }
}

function Test-Menu([string]$Path) {
    $bytes = [IO.File]::ReadAllBytes($Path)
    $at = if ($bytes.Length -gt 1024) { [BitConverter]::ToInt32($bytes, 60) } else { 0 }
    if ($at -le 0 -or $at -gt $bytes.Length - 6 -or $bytes[$at] -ne 0x50 -or $bytes[$at + 1] -ne 0x45 -or [BitConverter]::ToUInt16($bytes, $at + 4) -ne 0xaa64 -or
        -not [ZenbookA14.Install]::Contains($Path, 'boot-next')) { throw "$Path is not the boot menu. The USB drive's own loader cannot start Windows." }
}

# The areas in macOS's partition. The format is in package/a14-nvme/A14Partition.h: whole MiB from 1 MiB on, "store" gets the rest.
function Get-Areas([int64]$PartitionBytes, $Root, [string]$Adsp, [string]$Zap) {
    $script:next = [int64]256
    $areas = @()
    function New-Area([string]$Name, [int64]$Count, [int64]$Used) {
        [pscustomobject]@{ Name = $Name; First = $script:next; Count = $Count; Used = $Used }
        $script:next += $Count + (256 - $Count % 256) % 256
    }
    $areas += New-Area 'root' ($Root.Length / $Page) $Root.Length
    $areas += New-Area 'log' $LogBlocks 0
    $areas += New-Area 'reads' $ReadsBlocks 0
    if ($Adsp) { $areas += New-Area 'adsp' ((Get-Item -LiteralPath $Adsp).Length / $Page) 0 }
    if ($Zap) { $areas += New-Area 'zap' 4 ([BitConverter]::ToUInt32([IO.File]::ReadAllBytes($Zap), 16380)) }
    $rest = $PartitionBytes / $Page - $script:next
    if ($rest * $Page -lt 8GB) { throw 'The partition for macOS is too small.' }
    $areas += New-Area 'store' $rest 0
    , $areas
}

function Get-Firmware([string]$Folder) {
    $adsp = Join-Path $Folder 'a14-adsp.bin'
    $zap = Join-Path $Folder 'a14-zap.bin'
    if (Test-Path -LiteralPath $adsp) {
        $bytes = [IO.File]::ReadAllBytes($adsp)
        if ($bytes.Length -lt 3 * $Page -or $bytes.Length % $Page -or (Get-Ascii $bytes 0 8) -cne 'A14ADSP1' -or
            [ZenbookA14.Install]::Crc32($bytes, $Page, $bytes.Length - $Page) -ne [BitConverter]::ToUInt32($bytes, 16)) { throw "$adsp is damaged." }
    } else { $adsp = '' }
    if (Test-Path -LiteralPath $zap) {
        $bytes = [IO.File]::ReadAllBytes($zap)
        $used = if ($bytes.Length -eq 16384) { [BitConverter]::ToUInt32($bytes, 16380) } else { 0 }
        if ($used -lt 52 -or $used -gt 16380 -or $bytes[0] -ne 0x7f -or (Get-Ascii $bytes 1 3) -cne 'ELF') { throw "$zap is damaged." }
    } else { $zap = '' }
    [pscustomobject]@{ Adsp = $adsp; Zap = $zap }
}

# From a file to the drive.
function Copy-Bytes([string]$From, [int64]$FromAt, [IO.Stream]$Stream, [int64]$At, [int64]$Count) {
    $file = [IO.File]::OpenRead($From)
    try {
        $buffer = New-Object byte[] (4MB)
        $null = $file.Seek($FromAt, [IO.SeekOrigin]::Begin)
        $null = $Stream.Seek($At, [IO.SeekOrigin]::Begin)
        while ($Count -gt 0) {
            $want = [int][math]::Min([int64]$buffer.Length, $Count)
            $got = 0
            while ($got -lt $want) {
                $more = $file.Read($buffer, $got, $want - $got)
                if ($more -le 0) { throw "$From became shorter." }
                $got += $more
            }
            $Stream.Write($buffer, 0, $got)
            $Count -= $got
        }
    } finally { $file.Dispose() }
}

# The files that macOS saved on the USB drive (package/yoga-usb/YogaDataStore.h). Blocks 1 and 2 are its two last saves; at least one has to be
# whole, and made from the first disk that this bundle has, or macOS would not open it.
function Get-Saved([string]$Path, [string]$Seed) {
    $length = (Get-Item -LiteralPath $Path).Length
    $file = [IO.File]::OpenRead($Path)
    try { $head = Read-Bytes $file 0 (3 * $Page) } finally { $file.Dispose() }
    $count = $length / $Page
    if ((Get-Ascii $head 0 8) -cne 'YOGASTR1' -or [BitConverter]::ToInt64($head, 16) -ne $count) { throw "$Path is damaged." }
    $first = [ZenbookA14.Install]::DiskSum($Seed)
    $whole = 0
    foreach ($at in $Page, (2 * $Page)) {
        if ((Get-Ascii $head $at 8) -cne 'YOGASUP1' -or [ZenbookA14.Install]::Crc32($head, $at, 4076) -ne [BitConverter]::ToUInt32($head, $at + 4076)) { continue }
        if ([BitConverter]::ToInt64($head, $at + 24) -ne $count) { throw "$Path is damaged." }
        if ([BitConverter]::ToString($head, $at + 32, 32).Replace('-', '') -ne $first) { throw 'The files on the USB drive belong to another version of macOS than this bundle.' }
        $whole++
    }
    if (-not $whole) { throw "$Path has no files that macOS saved." }
    [pscustomobject]@{ Path = $Path; Count = [int64]$count }
}

# They do not depend on their place on the drive. The kernel takes a file that has become longer, never a shorter one. The two saves go last.
function Copy-Saved([IO.Stream]$Stream, [int64]$At, [int64]$Count, $Saved) {
    if ($Saved.Count -gt $Count) { throw 'The partition for macOS is smaller than the USB drive''s file with its saved files.' }
    Copy-Bytes $Saved.Path (3 * $Page) $Stream ($At + 3 * $Page) (($Saved.Count - 3) * $Page)
    $Stream.Flush($true)
    Copy-Bytes $Saved.Path $Page $Stream ($At + $Page) (2 * $Page)
    # Read the copy back. A page that arrived damaged would only show when macOS opens the file in it.
    $sums = foreach ($side in 'from', 'to') {
        $source = if ($side -eq 'from') { [IO.File]::OpenRead($Saved.Path) } else { $Stream }
        try { Get-Sum $source $(if ($side -eq 'from') { $Page } else { $At + $Page }) (($Saved.Count - 1) * $Page) }
        finally { if ($side -eq 'from') { $source.Dispose() } }
    }
    if ($sums[0] -ne $sums[1]) { throw 'The files from the USB drive did not arrive as they should.' }
}

function Get-Sum([IO.Stream]$Stream, [int64]$At, [int64]$Count) {
    $null = $Stream.Seek($At, [IO.SeekOrigin]::Begin)
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        $buffer = New-Object byte[] (4MB)
        while ($Count -gt 0) {
            $got = $Stream.Read($buffer, 0, [int][math]::Min([int64]$buffer.Length, $Count))
            if ($got -le 0) { throw 'Short read.' }
            $null = $sha.TransformBlock($buffer, 0, $got, $null, 0)
            $Count -= $got
        }
        $null = $sha.TransformFinalBlock($buffer, 0, 0)
        [BitConverter]::ToString($sha.Hash)
    } finally { $sha.Dispose() }
}

# Fills macOS's partition. The header goes last, so an installation that broke off is not taken for a whole one.
function Write-MacPartition([IO.Stream]$Stream, $Part, $Root, $Files, $Saved) {
    $areas = Get-Areas $Part.Size $Root $Files.Adsp $Files.Zap
    $id = ([Guid]$Part.Id).ToByteArray()
    $header = New-Object byte[] $Page
    function Write-At([int64]$At, [byte[]]$Bytes) {
        if ($At -lt $Part.Offset -or $At + $Bytes.Length -gt $Part.Offset + $Part.Size) { throw 'A write outside macOS''s partition was stopped.' }
        $null = $Stream.Seek($At, [IO.SeekOrigin]::Begin)
        $Stream.Write($Bytes, 0, $Bytes.Length)
    }
    function New-First([string]$Magic, [int]$Blocks, [object[]]$Values) {
        $bytes = New-Object byte[] ($Blocks * $Page)
        [Text.Encoding]::ASCII.GetBytes($Magic).CopyTo($bytes, 0)
        $at = 8
        foreach ($value in $Values) {
            $raw = if ($value -is [byte[]]) { $value } else { [BitConverter]::GetBytes($value) }
            $raw.CopyTo($bytes, $at)
            $at += $raw.Length
        }
        , $bytes
    }

    Write-At $Part.Offset $header
    $Stream.Flush($true)
    foreach ($area in $areas) {
        $at = $Part.Offset + $area.First * $Page
        switch ($area.Name) {
            'root' {
                if ($at + $Root.Length -gt $Part.Offset + $Part.Size) { throw 'A write outside macOS''s partition was stopped.' }
                Copy-Bytes $Root.Path 0 $Stream $at $Root.Length
            }
            'log' { Write-At $at (New-First 'YOGALOG1' $LogBlocks @($id, [uint32]$LogBlocks)) }
            'reads' { Write-At $at (New-First 'A14READ1' $ReadsBlocks @([uint64]($at / 512), [uint32]$ReadsBlocks)) }
            'store' {
                Write-At $at (New-First 'YOGASTR1' 3 @([uint64]($at / 512), [uint64]$area.Count))
                if ($Saved) { Copy-Saved $Stream $at $area.Count $Saved }
            }
            'adsp' {
                $bytes = [IO.File]::ReadAllBytes($Files.Adsp)
                Clear-Marks $bytes
                [Array]::Clear($bytes, 36, 3)   # the settings kept for sleep: the first starts are without them
                [Array]::Clear($bytes, 64, 8)   # where the USB drive has the video decoder's file
                Write-At $at $bytes
            }
            'zap' { Write-At $at ([IO.File]::ReadAllBytes($Files.Zap)) }
        }
    }
    $Stream.Flush($true)

    foreach ($volume in $Root.Volumes) {
        if ((Get-Sum $Stream ($Part.Offset + 256 * $Page + $volume.Offset) $volume.Size) -ne $volume.Sha256) {
            throw "$($volume.Name) did not arrive as it should. macOS cannot start from this partition."
        }
    }

    [Text.Encoding]::ASCII.GetBytes('A14MACOS').CopyTo($header, 0)
    [BitConverter]::GetBytes([uint32]1).CopyTo($header, 8)
    $id.CopyTo($header, 16)
    [BitConverter]::GetBytes([uint64]$Part.Offset).CopyTo($header, 32)
    [BitConverter]::GetBytes([uint64]$Part.Size).CopyTo($header, 40)
    [BitConverter]::GetBytes([uint32]$areas.Count).CopyTo($header, 48)
    $at = 64
    foreach ($area in $areas) {
        [Text.Encoding]::ASCII.GetBytes($area.Name).CopyTo($header, $at)
        [BitConverter]::GetBytes([uint64]$area.First).CopyTo($header, $at + 8)
        [BitConverter]::GetBytes([uint64]$area.Count).CopyTo($header, $at + 16)
        [BitConverter]::GetBytes([uint64]$area.Used).CopyTo($header, $at + 24)
        $at += 32
    }
    [BitConverter]::GetBytes([ZenbookA14.Install]::Crc32($header, 0, $Page)).CopyTo($header, 12)
    Write-At $Part.Offset $header
    $Stream.Flush($true)
    if ([Convert]::ToBase64String((Read-Bytes $Stream $Part.Offset $Page)) -cne [Convert]::ToBase64String($header)) { throw 'The header did not arrive as it should.' }
}

# As deploy-usb-root.ps1 does for each new version: the marks of a start and of a question that did not come back (A14Adsp.h), so that it tries again.
function Clear-Marks([byte[]]$Header) { [Array]::Clear($Header, 20, 4); $Header[32] = 0 }

# The files on "A14 boot". Each version has a folder of its own in Payloads, named by the start of its manifest's checksum. The menu's settings
# say which ones count: its default is the current version, another macOS entry the one before. They change last and in one move, so an update
# that breaks off leaves the version before it in use.
# Windows takes a path of the form \\?\Volume{...}\ only with its own separators, and Join-Path does not take it at all.
function Copy-Checked([string]$From, [string]$To) {
    [IO.File]::Copy($From, $To, $true)
    # On the drive itself, before the menu's settings name it.
    $file = [IO.FileStream]::new($To, [IO.FileMode]::Open, [IO.FileAccess]::Write)
    try { $file.Flush($true) } finally { $file.Dispose() }
    $sums = foreach ($path in $From, $To) { $file = [IO.File]::OpenRead($path); try { Get-Sum $file 0 $file.Length } finally { $file.Dispose() } }
    if ($sums[0] -ne $sums[1]) { throw "$To did not arrive as it should." }
}
function Move-Over([string]$From, [string]$To) {
    if ([Environment]::OSVersion.Platform -eq 'Unix') { [IO.File]::Move($From, $To, $true); return }
    # MOVEFILE_REPLACE_EXISTING and MOVEFILE_WRITE_THROUGH
    if (-not [ZenbookA14.Install]::MoveFileEx($From, $To, 9)) { throw (New-Object ComponentModel.Win32Exception([Runtime.InteropServices.Marshal]::GetLastWin32Error())) }
}
function Get-VersionFolder([string]$Boot, [string]$Id) { $Boot + 'Payloads' + $Separator + $Id }

function Copy-Version([string]$Boot, $Files, [string]$MacId) {
    $arguments = "$($Files.Arguments) a14-internal=$($MacId.ToUpperInvariant())"
    if ($arguments.Length -gt 1022 - ',trial'.Length) { throw 'The boot arguments are too long.' }   # DarwinBoot refuses a longer line
    if ($arguments -match '["\\]') { throw 'The bundle has boot arguments that the menu cannot hold.' }
    $folder = Get-VersionFolder $Boot $Files.Id
    if ([IO.Directory]::Exists($folder)) { [IO.Directory]::Delete($folder, $true) }
    $null = [IO.Directory]::CreateDirectory($folder)
    foreach ($name in $Files.Names) { Copy-Checked (Join-Path $Files.Payloads $name) ($folder + $Separator + $name) }
    [IO.File]::WriteAllText($folder + $Separator + 'version.json', (@{ Arguments = $arguments; Format = $Files.Format } | ConvertTo-Json))
}
function Get-Version([string]$Boot, [string]$Id) {
    $path = (Get-VersionFolder $Boot $Id) + $Separator + 'version.json'
    if (-not [IO.File]::Exists($path)) { throw "Version $Id is not complete." }
    $said = [IO.File]::ReadAllText($path) | ConvertFrom-Json
    [pscustomobject]@{ Id = $Id; Arguments = [string]$said.Arguments; Format = [int]$said.Format }
}

# Everything in Payloads that is no version in use: the one before last, or an update that broke off.
function Remove-Versions([string]$Boot, [string[]]$Keep) {
    foreach ($folder in [IO.Directory]::GetDirectories($Boot + 'Payloads')) {
        $name = [IO.Path]::GetFileName($folder)
        if ($name -cmatch '^[0-9a-f]{8}$' -and $Keep -cnotcontains $name) { [IO.Directory]::Delete($folder, $true) }
    }
}

# In a trial the kernel gets ",trial" after the partition's ID. It then writes only its log to the drive.
function Write-MenuSettings([string]$Boot, $Current, $Previous, [bool]$Trial) {
    $configPath = Join-Path $PSScriptRoot 'boot-menu.toml'
    $template = [IO.File]::ReadAllText($configPath).Replace("`r`n", "`n")
    $match = [regex]::Match($template, '(?s)\n# macOS\n(.*?)\n# end\n')
    $rescue = "[[entry]]`nid = `"rescue`""
    if (-not $match.Success -or -not $template.Contains($rescue)) { throw "$configPath is not as expected." }
    $block = { param($Version) $match.Groups[1].Value.Replace('VERSION', $Version.Id).Replace('ARGUMENTS', $Version.Arguments + $(if ($Trial) { ',trial' })) }
    if ($Trial) { $template = $template.Replace("title = `"macOS`"", "title = `"$TrialTitle`""); $match = [regex]::Match($template, '(?s)\n# macOS\n(.*?)\n# end\n') }
    $text = $template.Substring(0, $match.Index).Replace('macos-VERSION', "macos-$($Current.Id)") + "`n" + (& $block $Current) + "`n" + $template.Substring($match.Index + $match.Length)
    # The menu starts what was chosen last, by its name. The version before gets another name than it had, so that an update starts the new one.
    if ($Previous) { $text = $text.Replace($rescue, (& $block $Previous).Replace('"macos-', '"before-').Replace('title = "macOS', 'title = "macOS, the version before') + "`n`n" + $rescue) }
    $path = $Boot + 'unixnu.toml'
    $bytes = (New-Object Text.UTF8Encoding($false)).GetBytes($text)
    $file = [IO.FileStream]::new("$path.new", [IO.FileMode]::Create, [IO.FileAccess]::Write)
    try { $file.Write($bytes, 0, $bytes.Length); $file.Flush($true) } finally { $file.Dispose() }
    if ([IO.File]::ReadAllText("$path.new") -cne $text) { throw 'The menu''s settings did not arrive as they should.' }
    Move-Over "$path.new" $path
}
function Read-MenuSettings([string]$Boot) {
    $path = $Boot + 'unixnu.toml'
    $text = if ([IO.File]::Exists($path)) { [IO.File]::ReadAllText($path) }
    $current = [regex]::Match("$text", '(?m)^default = "macos-([0-9a-f]{8})"').Groups[1].Value
    if (-not $current) { throw 'There is no version of macOS on "A14 boot". -Do Files comes first. Nothing was changed.' }
    $ids = @([regex]::Matches($text, '(?m)^id = "(?:macos|before)-([0-9a-f]{8})"') | ForEach-Object { $_.Groups[1].Value })
    [pscustomobject]@{ Current = $current; Previous = [string]@($ids | Where-Object { $_ -cne $current })[0]; Trial = $text.Contains(',trial"') }
}

# THE LOCK. The owner of the laptop has agreed to the emulator only (2026-12-28), so no step changes a real drive or the real firmware, whatever else is
# asked for. In Windows a step runs only on a virtual drive, whose content is a file, and with a folder in place of the firmware's variables
# (test-install.ps1). Windows is asked what the drive is with the full name of its command, which a test cannot take over. On Linux the tests have
# stand-ins for Windows' commands that work on the file of an emulated drive. Only the owner's yes takes this away.
function Assert-Allowed {
    if ([Environment]::OSVersion.Platform -eq 'Unix') {
        if (-not $Image -or -not $Firmware) { throw 'Tests need -Image and -Firmware. Nothing was changed.' }
        return
    }
    $disk = if ($Firmware) { Storage\Get-Disk -Number (Get-Partition -DriveLetter C).DiskNumber }
    if (-not $disk -or "$($disk.BusType)" -ne 'File Backed Virtual' -or $disk.IsBoot -or $disk.IsSystem) {
        throw 'This step is locked: it has only been agreed to for the emulator. Nothing was changed.'
    }
}

# The internal drive itself, for macOS's partition and to compare the partition table with what Windows says.
function Open-Drive($Table, [bool]$Write) {
    if ($Write) { Assert-Allowed }
    if ($Image) {
        # A file, and a big one: devices have other names (\\.\PhysicalDrive0, /dev/sda) or no length.
        $item = if ($Image -notmatch '^[\\/]{2}[.?]' -and $Image -notmatch '^/dev/') { Get-Item -LiteralPath $Image }
        if (-not $item -or $item -isnot [IO.FileInfo] -or $item.Length -lt 1GB -or ($item.Attributes -band ([IO.FileAttributes]::Device -bor [IO.FileAttributes]::ReparsePoint))) {
            throw '-Image takes the file of an emulated drive, and nothing else.'
        }
        $access = if ($Write) { [IO.FileAccess]::ReadWrite } else { [IO.FileAccess]::Read }
        return [IO.FileStream]::new($item.FullName, [IO.FileMode]::Open, $access, [IO.FileShare]::ReadWrite)
    }
    # GENERIC_READ and GENERIC_WRITE; others may read and write; OPEN_EXISTING; FILE_FLAG_WRITE_THROUGH. Windows itself refuses writes to
    # partitions with a file system it has mounted.
    $access = if ($Write) { [uint32]3221225472 } else { [uint32]2147483648 }
    $handle = [ZenbookA14.Install]::CreateFile("\\.\PhysicalDrive$($Table.Disk)", $access, 3, [IntPtr]::Zero, 3, [uint32]2147483648, [IntPtr]::Zero)
    if ($handle.IsInvalid) { throw 'Windows does not open the internal drive. Run this as administrator.' }
    [IO.FileStream]::new($handle, $(if ($Write) { [IO.FileAccess]::ReadWrite } else { [IO.FileAccess]::Read }), $Page, $false)
}

# The firmware's variables. In tests they are files.
function Get-FirmwareVariable([string]$Name) {
    if ($Firmware) { $path = Join-Path $Firmware $Name; $data = if (Test-Path -LiteralPath $path) { [IO.File]::ReadAllBytes($path) } }
    else { $data = [ZenbookA14.Install]::GetVariable($Name, $Global) }
    if ($null -ne $data) { , [byte[]]$data }
}
function Set-FirmwareVariable([string]$Name, [byte[]]$Data) {
    Assert-Allowed
    if (-not $Firmware) { [ZenbookA14.Install]::SetVariable($Name, $Global, $Data) }
    elseif ($Data.Length) { [IO.File]::WriteAllBytes((Join-Path $Firmware $Name), $Data) } else { [IO.File]::Delete((Join-Path $Firmware $Name)) }
    $now = Get-FirmwareVariable $Name
    if ([Convert]::ToBase64String([byte[]]@($now | Where-Object { $null -ne $_ })) -cne [Convert]::ToBase64String($Data)) { throw "The firmware did not keep $Name." }
}

function Get-BootOrder { $data = Get-FirmwareVariable 'BootOrder'; for ($i = 0; $data -and $i + 1 -lt $data.Length; $i += 2) { [int][BitConverter]::ToUInt16($data, $i) } }
function Set-BootOrder([int[]]$Order) { Set-FirmwareVariable 'BootOrder' ([byte[]]@($Order | ForEach-Object { [BitConverter]::GetBytes([uint16]$_) })) }

# A boot option as the UEFI specification has it: active, a title, the partition by its ID and place, the file, an end.
function New-BootOption([string]$Title, [int]$Number, $Part, [string]$File) {
    $name = [Text.Encoding]::Unicode.GetBytes($File + [char]0)
    $path = [byte[]]@(4, 1, 42, 0) + [BitConverter]::GetBytes([uint32]$Number) + [BitConverter]::GetBytes([uint64]($Part.Offset / 512)) +
            [BitConverter]::GetBytes([uint64]($Part.Size / 512)) + ([Guid]$Part.Id).ToByteArray() + [byte[]]@(2, 2) +
            [byte[]]@(4, 4) + [BitConverter]::GetBytes([uint16]($name.Length + 4)) + $name + [byte[]]@(0x7f, 0xff, 4, 0)
    , [byte[]]([BitConverter]::GetBytes([uint32]1) + [BitConverter]::GetBytes([uint16]$path.Length) + [Text.Encoding]::Unicode.GetBytes($Title + [char]0) + $path)
}

# Windows' own entry, which the menu starts Windows with. Active, for its boot manager.
function Test-WindowsOption([int[]]$Order) {
    foreach ($number in $Order) {
        $data = Get-FirmwareVariable ('Boot{0:X4}' -f $number)
        if ($data -and $data.Length -gt 8 -and ($data[0] -band 1) -and [Text.Encoding]::Unicode.GetString($data, 6, $data.Length - 6 - $data.Length % 2) -match
            'EFI\\Microsoft\\Boot\\bootmgfw\.efi') { return $true }
        # The device path need not begin at an even place.
        if ($data -and $data.Length -gt 8 -and ($data[0] -band 1) -and
            [BitConverter]::ToString($data).Contains([BitConverter]::ToString([Text.Encoding]::Unicode.GetBytes('\bootmgfw.efi')))) { return $true }
    }
    $false
}

# What was done so far, in a file on C:, written before each change. The drive itself is looked at each time as well.
function Get-State { if (Test-Path -LiteralPath $StatePath) { Get-Content -Raw -LiteralPath $StatePath | ConvertFrom-Json } }
# A file that is there whole or not at all.
function Write-Whole([string]$Path, [string]$Text) {
    $null = [IO.Directory]::CreateDirectory($StateFolder)
    $bytes = (New-Object Text.UTF8Encoding($false)).GetBytes($Text)
    $file = [IO.FileStream]::new("$Path.new", [IO.FileMode]::Create, [IO.FileAccess]::Write)
    try { $file.Write($bytes, 0, $bytes.Length); $file.Flush($true) } finally { $file.Dispose() }
    if (Test-Path -LiteralPath $Path) { [IO.File]::Replace("$Path.new", $Path, "$Path.old") } else { [IO.File]::Move("$Path.new", $Path) }
}
function Save-State($State) {
    Write-Whole $StatePath ($State | ConvertTo-Json)
}

# The drive's table right now, from Windows and from the drive. They have to agree on every partition.
function Get-Drive($Table) {
    $disk = $Table.Disk
    $said = @(Get-Partition -DiskNumber $disk | Sort-Object Offset | ForEach-Object {
        "$("$($_.Guid)".Trim('{}').ToLowerInvariant()) $("$($_.GptType)".Trim('{}').ToLowerInvariant()) $($_.Offset) $($_.Size)" })
    $stream = Open-Drive $Table $false
    try { $raw = Get-ImageTable $stream } finally { $stream.Dispose() }
    $read = @($raw.Parts | ForEach-Object { "$($_.Id) $($_.Type) $($_.Offset) $($_.Size)" })
    if (($said -join "`n") -cne ($read -join "`n")) { throw 'Windows and the drive disagree about its partitions. Restart Windows, then look again.' }
    if (@($raw.Parts | Group-Object Id | Where-Object Count -gt 1).Count) { throw 'Two partitions on the drive have the same ID.' }
    $raw.Parts
}

# Nothing but what a step is for may have changed.
function Assert-Others($Before, $After, [string[]]$Mine) {
    $line = { "$($_.Id) $($_.Type) $($_.Offset) $($_.Size)" }
    $one = @($Before | Where-Object { $Mine -notcontains $_.Id } | ForEach-Object $line) -join "`n"
    $two = @($After | Where-Object { $Mine -notcontains $_.Id } | ForEach-Object $line) -join "`n"
    if ($one -cne $two) {
        $lines = @(Compare-Object @($one -split "`n") @($two -split "`n") | ForEach-Object { "$(if ($_.SideIndicator -eq '<=') { 'before' } else { 'now' }) $($_.InputObject)" })
        throw "Another partition changed. Stop here, and compare with the copy of the partition table. ID, type, start and size: $($lines -join '; ')"
    }
}

# A partition of ours, found by its ID and only where it was made.
function Find-Ours($Parts, [string]$Id, [int64]$Offset, [int64]$Size) {
    if (-not $Id) { return }
    $part = @($Parts | Where-Object Id -eq $Id)
    if (-not $part) { return }
    if ($part[0].Offset -ne $Offset -or $part[0].Size -ne $Size) { throw 'A partition of this installation is not where it was made. Nothing was changed.' }
    $part[0]
}

# One that is exactly as this script makes it.
function Find-New($Parts, [int64]$Offset, [int64]$Size, [string]$Type) { $Parts | Where-Object { $_.Offset -eq $Offset -and $_.Size -eq $Size -and $_.Type -eq $Type } }

function Test-MacHeader($Table, $Part) {
    $stream = Open-Drive $Table $false
    try { (Get-Ascii (Read-Bytes $stream $Part.Offset $Page) 0 8) -ceq 'A14MACOS' } finally { $stream.Dispose() }
}

# Both copies of the partition table and the firmware's order, before the first change.
function Save-Table($Table) {
    $stream = Open-Drive $Table $false
    try {
        $front = Read-Bytes $stream 0 (34 * 512)
        $back = Read-Bytes $stream ([BitConverter]::ToInt64($front, 512 + 32) * 512 - 32 * 512) (33 * 512)
    } finally { $stream.Dispose() }
    $null = [IO.Directory]::CreateDirectory($StateFolder)
    [IO.File]::WriteAllBytes((Join-Path $StateFolder 'partition-table-first.bin'), $front)
    [IO.File]::WriteAllBytes((Join-Path $StateFolder 'partition-table-last.bin'), $back)
    [IO.File]::WriteAllBytes((Join-Path $StateFolder 'boot-order.bin'), [byte[]]@(Get-FirmwareVariable 'BootOrder' | ForEach-Object { $_ }))
}

function Step-Journal {
    fsutil.exe usn deletejournal /d C:
    if ($LASTEXITCODE) { throw "fsutil answered $LASTEXITCODE. Nothing else was changed." }
    Write-Output 'Windows deletes its list of changed files now and makes a new one when a program needs it. Run the check again in a minute, then -Do Shrink.'
}

function Step-Hibernation([string]$To) {
    powercfg.exe /hibernate $To
    if ($LASTEXITCODE) { throw "powercfg answered $LASTEXITCODE. Nothing else was changed." }
    Write-Output "Hibernation is $To now$(if ($To -eq 'off') { '. Run the check again, then -Do Shrink. -Undo Hibernation turns it on again' })."
}

# Windows names only the last file in the way. These are the steps for all that this script knows, in their order. It only asks.
function Show-Ways {
    $steps = @()
    $count = @(Get-RestorePoints).Count
    if ($count) { $steps += "-Do RestorePoints ($count of them)" }
    if (Test-Path -LiteralPath $PageFilePath) { if (@(Get-CimInstance Win32_PageFileUsage).Count) { $steps += 'a restart, which ends the use of the page file' } }
    elseif ((Get-CimInstance Win32_ComputerSystem).AutomaticManagedPagefile -or @(Get-CimInstance Win32_PageFileSetting).Count) {
        $steps += '-Do PageFile and a restart'
    }
    try { if (@(& (Join-Path $PSScriptRoot 'move-table.ps1') -Drive C -LimitGB ($script:wanted / 1GB - 1)) -match '^BEHIND') { $steps += '-Do Table' } }
    catch { Add-Note "Windows' table of files could not be looked at: $($_.Exception.Message)" }
    if ($steps) { Add-Note "To make C: small enough: $($steps -join ', then '), then -Do Shrink" }
}

# The restore points of C:. Windows takes them away for good.
function Get-RestorePoints { @(Get-CimInstance Win32_ShadowCopy | Where-Object { $_.VolumeName -eq (Get-Volume -DriveLetter C).UniqueId }) }
function Step-RestorePoints {
    $count = @(Get-RestorePoints).Count
    if (-not $count) { throw 'C: has no restore points. Nothing was changed.' }
    vssadmin.exe delete shadows /for=C: /all /quiet
    $left = @(Get-RestorePoints).Count
    if ($left) { throw "$left of $count restore points are still there." }
    Write-Output "$count restore points are deleted. Next: -Do PageFile."
}

# What was set before goes into a file first, so that -Undo PageFile can bring exactly that back.
function Step-PageFile {
    if (Test-Path -LiteralPath $PageFilePath) { throw 'The page file was turned off already. Restart Windows if that was just now. -Undo PageFile turns it on again.' }
    $settings = @(Get-CimInstance Win32_PageFileSetting | Select-Object Name, InitialSize, MaximumSize)
    $automatic = [bool](Get-CimInstance Win32_ComputerSystem).AutomaticManagedPagefile
    if (-not $automatic -and -not $settings.Count) { throw 'Windows has no page file. Nothing was changed.' }
    Write-Whole $PageFilePath ([pscustomobject]@{ Automatic = $automatic; Settings = $settings } | ConvertTo-Json -Depth 3)
    Get-CimInstance Win32_ComputerSystem | Set-CimInstance -Property @{ AutomaticManagedPagefile = $false }
    Get-CimInstance Win32_PageFileSetting | Remove-CimInstance
    if ((Get-CimInstance Win32_ComputerSystem).AutomaticManagedPagefile -or @(Get-CimInstance Win32_PageFileSetting).Count) { throw 'Windows kept a page file. -Undo PageFile takes this back.' }
    Write-Output 'Windows has no page file from the next start on. Restart it, then -Do Table. Do not forget -Undo PageFile after -Do Shrink.'
}
function Undo-PageFile {
    if (-not (Test-Path -LiteralPath $PageFilePath)) { throw 'This script did not turn the page file off. Nothing was changed.' }
    $was = Get-Content -Raw -LiteralPath $PageFilePath | ConvertFrom-Json
    if ($was.Automatic) { Get-CimInstance Win32_ComputerSystem | Set-CimInstance -Property @{ AutomaticManagedPagefile = $true } }
    else {
        $there = @(Get-CimInstance Win32_PageFileSetting | ForEach-Object Name)
        foreach ($setting in $was.Settings) {
            if ($setting.Name -notin $there) { $null = New-CimInstance -ClassName Win32_PageFileSetting -Property @{ Name = $setting.Name; InitialSize = [uint32]$setting.InitialSize; MaximumSize = [uint32]$setting.MaximumSize } }
        }
    }
    [IO.File]::Delete($PageFilePath)
    Write-Output 'The page file is set as it was before. It is there from the next start on.'
}

# One GB more to the front than needed, so that the end of the smaller C: is free.
function Step-Table($Table) {
    $plan = @(Get-Plan $Table)[-1]
    $size = if ($plan -isnot [string]) { $plan.WindowsSize } else { $script:wanted }
    if (-not $size) { throw 'C: cannot get small enough for another reason. Nothing was changed.' }
    & (Join-Path $PSScriptRoot 'move-table.ps1') -Drive C -LimitGB ($size / 1GB - 1) -Do
    Write-Output 'Next: -Do Shrink.'
}

function Step-Shrink($Table, $State) {
    if ($State) { throw 'C: was made smaller already, or a try broke off. -Undo Shrink takes it back.' }
    $output = @(Get-Plan $Table)
    if ($script:problems) { $output | Where-Object { $_ -is [string] }; throw 'Stopped because of the lines that start with NO. Nothing was changed.' }
    $plan = $output[-1]
    $before = Get-Drive $Table
    Save-Table $Table
    $State = [pscustomobject]@{ WindowsId = $plan.Windows.Id; WindowsWas = $plan.Windows.Size; WindowsSize = $plan.WindowsSize; BootStart = $plan.BootStart
                                MacStart = $plan.MacStart; MacSize = $plan.MacSize; BootId = ''; MacId = ''; BootReady = $false; Option = -1 }
    Save-State $State
    Resize-Partition -DriveLetter C -Size $plan.WindowsSize
    $after = Get-Drive $Table
    Assert-Others $before $after @($State.WindowsId)
    $c = $after | Where-Object Id -eq $State.WindowsId
    if ($c.Offset -ne $plan.Windows.Offset -or $c.Size -ne $plan.WindowsSize) { throw "C: has $($c.Size) bytes, not $($plan.WindowsSize). -Undo Shrink takes it back." }
    Write-Output "C: has $(Format-Size $c.Size) now. Next: -Do Partitions."
    if (Test-Path -LiteralPath $PageFilePath) { Write-Output 'The page file is still off: -Undo PageFile, then restart Windows.' }
}

function Undo-Shrink($Table, $State) {
    if (-not $State) { throw 'C: was not made smaller by this script. Nothing was changed.' }
    if ($State.BootId -or $State.MacId) { throw 'The two partitions are in the way. -Undo Partitions comes first. Nothing was changed.' }
    $before = Get-Drive $Table
    $c = $before | Where-Object Id -eq $State.WindowsId
    if (-not $c) { throw 'C: was not found. Nothing was changed.' }
    if ($c.Size -ne $State.WindowsWas) {
        $after = @($before | Where-Object { $_.Offset -gt $c.Offset }) | Select-Object -First 1
        if ($after -and $after.Offset -lt $c.Offset + $State.WindowsWas) { throw 'Something else is in the space that C: had. Nothing was changed.' }
        Resize-Partition -DriveLetter C -Size $State.WindowsWas
    }
    $now = Get-Drive $Table
    Assert-Others $before $now @($State.WindowsId)
    if (($now | Where-Object Id -eq $State.WindowsId).Size -ne $State.WindowsWas) { throw 'C: did not get its size back. Try again, or use Disk Management.' }
    [IO.File]::Delete($StatePath)
    Write-Output "C: has its $(Format-Size $State.WindowsWas) back."
}

function Step-Partitions($Table, $State) {
    if (-not $State) { throw '-Do Shrink comes first. Nothing was changed.' }
    $before = Get-Drive $Table
    $c = $before | Where-Object Id -eq $State.WindowsId
    if (-not $c -or $c.Size -ne $State.WindowsSize) { throw 'C: does not have the size it was given. Nothing was changed.' }
    foreach ($new in @{ Key = 'BootId'; Offset = $State.BootStart; Size = $BootBytes; Type = $EspType }, @{ Key = 'MacId'; Offset = $State.MacStart; Size = $State.MacSize; Type = $MacType }) {
        $now = Get-Drive $Table
        if (Find-Ours $now $State.($new.Key) $new.Offset $new.Size) { continue }
        # Made right before the last try broke off, so its ID is not written down yet.
        $made = Find-New $now $new.Offset $new.Size $new.Type
        if (-not $made) {
            if ($now | Where-Object { $_.Offset -lt $new.Offset + $new.Size -and $new.Offset -lt $_.Offset + $_.Size }) { throw 'The space for the new partitions is in use.' }
            # Each gets its type here and keeps it: Set-Partition gave a partition the ID of another one in Windows 11, seen on a virtual drive.
            $null = New-Partition -DiskNumber $Table.Disk -Offset $new.Offset -Size $new.Size -GptType "{$($new.Type)}"
            $made = Find-New (Get-Drive $Table) $new.Offset $new.Size $new.Type
            if (-not $made) { throw 'Windows made another partition than asked for. Remove it in Disk Management, then try again.' }
        }
        $State.($new.Key) = $made.Id
        Save-State $State
        Assert-Others $before (Get-Drive $Table) @($State.BootId, $State.MacId)
    }
    Write-Output 'Made "A14 boot" and "A14 macOS". Next: -Do Files.'
}

function Undo-Partitions($Table, $State) {
    if (-not $State) { throw 'This script made no partitions. Nothing was changed.' }
    if ($State.Option -ge 0) { throw 'The firmware still starts from "A14 boot". -Undo TryMenu comes first. Nothing was changed.' }
    $before = Get-Drive $Table
    # One that was made right before a try broke off has no ID written down. The space was free when it was planned.
    if (-not $State.BootId) { $State.BootId = [string](Find-New $before $State.BootStart $BootBytes $EspType).Id }
    if (-not $State.MacId) { $State.MacId = [string](Find-New $before $State.MacStart $State.MacSize $MacType).Id }
    $mac = Find-Ours $before $State.MacId $State.MacStart $State.MacSize
    $boot = Find-Ours $before $State.BootId $State.BootStart $BootBytes
    if ($mac -and (Test-MacHeader $Table $mac) -and -not $EraseMacData) { throw 'macOS is on this partition, and its files would be lost. -EraseMacData allows that. Nothing was changed.' }
    foreach ($part in @($mac, $boot | Where-Object { $_ })) {
        $number = @(Get-Partition -DiskNumber $Table.Disk | Where-Object { "$($_.Guid)".Trim('{}') -eq $part.Id })
        if ($number.Count -ne 1) { throw 'The partition was not found.' }
        Remove-Partition -DiskNumber $Table.Disk -PartitionNumber $number[0].PartitionNumber -Confirm:$false
        Assert-Others $before (Get-Drive $Table) @($State.BootId, $State.MacId)
    }
    $left = @(Get-Drive $Table | Where-Object { $_.Offset -ge $State.BootStart -and $_.Offset -lt $State.MacStart + $State.MacSize })
    if ($left) { throw 'There is another partition in that space. Remove it in Disk Management.' }
    $State.BootId = $State.MacId = ''
    $State.BootReady = $false
    Save-State $State
    Write-Output 'Removed "A14 boot" and "A14 macOS".'
}

function Get-BootPath($Table, $State) {
    $path = @(@(Get-Partition -DiskNumber $Table.Disk | Where-Object { "$($_.Guid)".Trim('{}') -eq $State.BootId })[0].AccessPaths | Where-Object { $_ -like '\\?\Volume{*' -or $Image })[0]
    if (-not $path) { throw 'Windows does not open "A14 boot". Restart Windows, then try again.' }
    $path
}

function Step-Files($Table, $State, $Root, $FirmwareFiles, $Files, $Saved) {
    if (-not $State -or -not $State.BootId -or -not $State.MacId) { throw '-Do Partitions comes first. Nothing was changed.' }
    if (-not $Root -or -not $Files -or -not $Menu) { throw 'This step needs -Media, -Bundle and -Menu. Nothing was changed.' }
    if (-not $Image -and (-not $FirmwareFiles.Adsp -or -not $FirmwareFiles.Zap)) { throw 'a14-adsp.bin or a14-zap.bin is missing on the USB drive. Run make-usb.ps1 with -Update. Nothing was changed.' }
    $parts = Get-Drive $Table
    $mac = Find-Ours $parts $State.MacId $State.MacStart $State.MacSize
    $boot = Find-Ours $parts $State.BootId $State.BootStart $BootBytes
    if (-not $mac -or -not $boot -or $mac.Type -ne $MacType -or $boot.Type -ne $EspType) { throw 'The two partitions are not as they were made. Nothing was changed.' }
    if ((Test-MacHeader $Table $mac) -and -not $EraseMacData) { throw 'macOS is there already. -EraseMacData replaces it and loses its files. Nothing was changed.' }
    $areas = Get-Areas $mac.Size $Root $FirmwareFiles.Adsp $FirmwareFiles.Zap
    if ($Saved -and $Saved.Count -gt $areas[-1].Count) { throw 'The partition for macOS is smaller than the USB drive''s file with its saved files. Nothing was changed.' }

    $find = { @(Get-Partition -DiskNumber $Table.Disk | Where-Object { "$($_.Guid)".Trim('{}') -eq $State.BootId })[0] }
    if (-not $State.BootReady) {
        $target = & $find
        if ($target.Offset -ne $State.BootStart -or $target.Size -ne $BootBytes) { throw 'The partition for the menu was not found. Nothing was changed.' }
        $null = $target | Format-Volume -FileSystem FAT32 -NewFileSystemLabel 'A14BOOT' -Confirm:$false
        $now = Get-Drive $Table
        $boot = Find-Ours $now $State.BootId $State.BootStart $BootBytes
        if (-not $boot -or $boot.Type -ne $EspType) { throw 'Windows changed "A14 boot" while it formatted it. Take it back with -Undo Partitions.' }
        Assert-Others $parts $now @($State.BootId)
        $State.BootReady = $true
        Save-State $State
    }
    $path = Get-BootPath $Table $State
    Write-Output 'Copying the menu and the kernel.'
    $folder = $path + 'EFI' + $Separator + 'UniXNU' + $Separator
    $null = [IO.Directory]::CreateDirectory($folder + 'Payloads')
    Remove-Versions $folder @()
    Copy-Checked $Menu ($folder + 'menu.efi')
    Copy-Version $folder $Files $State.MacId
    Write-MenuSettings $folder (Get-Version $folder $Files.Id) $null $true
    Write-Output 'Copying macOS. This takes some minutes.'
    $stream = Open-Drive $Table $true
    try {
        # Once more from the drive itself, right before the only writes that do not go through Windows' own commands.
        $mine = @((Get-ImageTable $stream).Parts | Where-Object { $_.Type -eq $MacType })
        if ($mine.Count -ne 1 -or $mine[0].Id -ne $State.MacId -or $mine[0].Offset -ne $State.MacStart -or $mine[0].Size -ne $State.MacSize) { throw 'macOS''s partition is not where it was made.' }
        Write-MacPartition $stream $mine[0] $Root $FirmwareFiles $Saved
    } finally { $stream.Dispose() }
    if ($Saved) { Write-Output 'Do not start macOS from the USB drive again before the first start from the internal drive: what it saves there would not come along.' }
    Write-Output 'macOS is on the internal drive. Next: -Do TryMenu.'
}

function Undo-Files($Table, $State) {
    if (-not $State -or -not $State.MacId) { throw 'This script copied no files. Nothing was changed.' }
    if ($State.Option -ge 0) { throw 'The firmware still starts from "A14 boot". -Undo TryMenu comes first. Nothing was changed.' }
    $mac = Find-Ours (Get-Drive $Table) $State.MacId $State.MacStart $State.MacSize
    if (-not $mac) { throw 'macOS''s partition was not found. Nothing was changed.' }
    if (-not (Test-MacHeader $Table $mac)) { Write-Output 'There is no macOS on the internal drive.'; return }
    if (-not $EraseMacData) { throw 'This loses macOS''s files on the internal drive. -EraseMacData allows that. Nothing was changed.' }
    $stream = Open-Drive $Table $true
    try {
        $null = $stream.Seek($mac.Offset, [IO.SeekOrigin]::Begin)
        $stream.Write((New-Object byte[] $Page), 0, $Page)
        $stream.Flush($true)
    } finally { $stream.Dispose() }
    Write-Output 'macOS on the internal drive does not start any more. -Undo Partitions gives the space back.'
}

# What both directions of an update need: the two partitions as they were made, and the folder with the menu.
function Get-Installed($Table, $State) {
    if (-not $State -or -not $State.MacId) { throw 'This script has not installed macOS here. Nothing was changed.' }
    $parts = Get-Drive $Table
    $mac = Find-Ours $parts $State.MacId $State.MacStart $State.MacSize
    $boot = Find-Ours $parts $State.BootId $State.BootStart $BootBytes
    if (-not $mac -or $mac.Type -ne $MacType -or -not $boot -or $boot.Type -ne $EspType -or -not (Test-MacHeader $Table $mac)) { throw 'The two partitions are not as they were made. Nothing was changed.' }
    $folder = (Get-BootPath $Table $State) + 'EFI' + $Separator + 'UniXNU' + $Separator
    [pscustomobject]@{ Mac = $mac; Folder = $folder; Menu = Read-MenuSettings $folder }
}

# In macOS's partition an update touches one block, the header of the sound file with the drivers' marks.
function Reset-Marks($Table, $Mac) {
    $stream = Open-Drive $Table $true
    try {
        $header = Read-Bytes $stream $Mac.Offset $Page
        for ($i = 0; $i -lt [BitConverter]::ToInt32($header, 48); $i++) {
            if ((Get-Ascii $header (64 + 32 * $i) 8) -cne 'adsp') { continue }
            $at = $Mac.Offset + [BitConverter]::ToInt64($header, 64 + 32 * $i + 8) * $Page
            $block = Read-Bytes $stream $at $Page
            if ($at -le $Mac.Offset -or $at + $Page -gt $Mac.Offset + $Mac.Size -or (Get-Ascii $block 0 8) -cne 'A14ADSP1') { throw 'The sound file on the internal drive is not as it was made.' }
            Clear-Marks $block
            $null = $stream.Seek($at, [IO.SeekOrigin]::Begin)
            $stream.Write($block, 0, $Page)
            $stream.Flush($true)
        }
    } finally { $stream.Dispose() }
}

function Step-Update($Table, $State, $Files) {
    if (-not $Files) { throw 'This step needs -Bundle. Nothing was changed.' }
    $here = Get-Installed $Table $State
    $folder = $here.Folder
    if ($Files.Id -ceq $here.Menu.Current) { throw 'This version is installed already. Nothing was changed.' }
    if ($Files.Id -ceq $here.Menu.Previous) { throw 'This is the version before. -Undo Update goes back to it. Nothing was changed.' }
    $current = Get-Version $folder $here.Menu.Current
    # macOS's files are changes to the first disk, and the kernel takes only the system that its policies are for.
    foreach ($name in 'scratch-data.img', 'kernel.macho.vroot') {
        if ((Get-FileHash -LiteralPath (Join-Path $Files.Payloads $name)).Hash -ne (Get-FileHash -LiteralPath ((Get-VersionFolder $folder $current.Id) + $Separator + $name)).Hash) {
            throw "This version is for another macOS system ($name differs). An update cannot bring that. Nothing was changed."
        }
    }
    if ($Files.Format -lt $current.Format) { throw 'This older version cannot open the files that macOS has saved since. Nothing was changed.' }
    $final = $Files.Format -gt $current.Format
    if ($final -and -not $NoWayBack) { throw 'After this version has started once, no older one can open macOS''s files, so there is no way back. -NoWayBack allows that. Nothing was changed.' }

    # Room for the new one: the version before last goes, first from the menu.
    if ($here.Menu.Previous) { Write-MenuSettings $folder $current $null $here.Menu.Trial }
    Remove-Versions $folder @($current.Id)
    [IO.File]::Delete($folder + 'menu-before.efi')
    Copy-Version $folder $Files $State.MacId
    if ($Menu -and (Get-FileHash -LiteralPath $Menu).Hash -ne (Get-FileHash -LiteralPath ($folder + 'menu.efi')).Hash) {
        Copy-Checked ($folder + 'menu.efi') ($folder + 'menu-before.efi')
        Copy-Checked $Menu ($folder + 'menu.efi.new')
        Move-Over ($folder + 'menu.efi.new') ($folder + 'menu.efi')
    }
    Reset-Marks $Table $here.Mac
    Write-MenuSettings $folder (Get-Version $folder $Files.Id) $(if (-not $final) { $current }) $here.Menu.Trial
    if ($final) { Remove-Versions $folder @($Files.Id); Write-Output "Version $($Files.Id) is installed. There is no older one to go back to." }
    else { Write-Output "Version $($Files.Id) is installed. If it does not work, choose `"macOS, the version before`" in the menu, or go back with -Undo Update." }
}

function Undo-Update($Table, $State) {
    $here = Get-Installed $Table $State
    $folder = $here.Folder
    if (-not $here.Menu.Previous) { throw 'There is no version before this one on the drive. Nothing was changed.' }
    $previous = Get-Version $folder $here.Menu.Previous
    if ($previous.Format -lt (Get-Version $folder $here.Menu.Current).Format) { throw 'The version before cannot open macOS''s files any more. Nothing was changed.' }
    if ([IO.File]::Exists($folder + 'menu-before.efi')) { Move-Over ($folder + 'menu-before.efi') ($folder + 'menu.efi') }
    Reset-Marks $Table $here.Mac
    Write-MenuSettings $folder $previous $null $here.Menu.Trial
    Remove-Versions $folder @($previous.Id)
    Write-Output "Version $($previous.Id) is in use again. macOS's files stayed as they are."
}

# Every version in the menu starts as a trial, or none does.
function Step-SaveFiles($Table, $State, [bool]$Trial) {
    $here = Get-Installed $Table $State
    if ($here.Menu.Trial -eq $Trial) { throw "macOS on the internal drive $(if ($Trial) { 'starts as a trial' } else { 'saves its files' }) already. Nothing was changed." }
    $previous = if ($here.Menu.Previous) { Get-Version $here.Folder $here.Menu.Previous }
    Write-MenuSettings $here.Folder (Get-Version $here.Folder $here.Menu.Current) $previous $Trial
    if ($Trial) { Write-Output 'macOS on the internal drive starts as a trial again and saves nothing. The files that it saved before stay there, but it does not show them.' }
    else { Write-Output 'macOS on the internal drive saves its files from its next start on. Next: -Do TryMenu once more, which shows the menu at the next start.' }
}

function Step-TryMenu($Table, $State) {
    if (-not $State -or -not $State.MacId) { throw '-Do Files comes first. Nothing was changed.' }
    $parts = Get-Drive $Table
    $boot = Find-Ours $parts $State.BootId $State.BootStart $BootBytes
    $mac = Find-Ours $parts $State.MacId $State.MacStart $State.MacSize
    if (-not $boot -or $boot.Type -ne $EspType -or -not $mac -or -not (Test-MacHeader $Table $mac)) { throw '-Do Files comes first. Nothing was changed.' }
    $order = @(Get-BootOrder)
    if (-not (Test-WindowsOption $order)) { throw 'The firmware has no entry for Windows that the menu could use. Nothing was changed.' }
    $option = New-BootOption 'macOS and Windows' $boot.Number $boot '\EFI\UniXNU\menu.efi'
    if ($State.Option -lt 0) {
        $free = 0
        while ($free -in $order -or $null -ne (Get-FirmwareVariable ('Boot{0:X4}' -f $free))) { $free++ }
        $State.Option = $free
        Save-State $State
    }
    $name = 'Boot{0:X4}' -f $State.Option
    $there = Get-FirmwareVariable $name
    if ($there -and [Convert]::ToBase64String($there) -cne [Convert]::ToBase64String($option)) { throw "The firmware's $name belongs to something else. Nothing was changed." }
    if (-not $there) { Set-FirmwareVariable $name $option }
    if ($State.Option -notin $order) { Set-BootOrder ($order + $State.Option) }
    Set-FirmwareVariable 'BootNext' ([BitConverter]::GetBytes([uint16]$State.Option))
    Write-Output "The next start shows the menu, once. Choose Windows in it first. The start after that is Windows, whatever happens. Then: $(if ((Get-Installed $Table $State).Menu.Trial) { '-Do SaveFiles' } else { '-Do MenuFirst' })."
}

# The entry is ours if it starts from our partition, whatever the firmware has added to it.
function Test-OurOption($State) {
    $data = Get-FirmwareVariable ('Boot{0:X4}' -f $State.Option)
    $data -and [BitConverter]::ToString($data).Contains([BitConverter]::ToString(([Guid]$State.BootId).ToByteArray()))
}

function Undo-TryMenu($State) {
    if (-not $State -or $State.Option -lt 0) { throw 'This script added no entry. Nothing was changed.' }
    $name = 'Boot{0:X4}' -f $State.Option
    if ($null -ne (Get-FirmwareVariable $name)) {
        if (-not (Test-OurOption $State)) { throw "The firmware's $name belongs to something else now. Nothing was changed." }
    }
    $next = Get-FirmwareVariable 'BootNext'
    if ($next -and [BitConverter]::ToUInt16($next, 0) -eq $State.Option) { Set-FirmwareVariable 'BootNext' ([byte[]]@()) }
    $order = @(Get-BootOrder)
    if ($State.Option -in $order) { Set-BootOrder @($order | Where-Object { $_ -ne $State.Option }) }
    if ($null -ne (Get-FirmwareVariable $name)) { Set-FirmwareVariable $name ([byte[]]@()) }
    $State.Option = -1
    Save-State $State
    Write-Output 'The firmware does not know the menu any more. The laptop starts Windows.'
}

function Step-Order($State, [bool]$First) {
    if (-not $State -or $State.Option -lt 0 -or -not (Test-OurOption $State)) { throw '-Do TryMenu comes first. Nothing was changed.' }
    $rest = @(Get-BootOrder | Where-Object { $_ -ne $State.Option })
    if (-not (Test-WindowsOption $rest)) { throw 'The firmware has no entry for Windows. Nothing was changed.' }
    if ($First) { Set-BootOrder (@($State.Option) + $rest); Write-Output 'The laptop starts with the menu from now on.' }
    else { Set-BootOrder ($rest + $State.Option); Write-Output 'The laptop starts Windows first again.' }
}

if ($Do -and $Undo) { throw 'Either -Do or -Undo.' }
if ($Do -or $Undo) { Assert-Allowed }
elseif ($EraseMacData -or $KeepMacFiles -or $NoWayBack) { throw '-EraseMacData, -KeepMacFiles and -NoWayBack go with -Do or -Undo.' }

$state = Get-State
$output = @(Get-LaptopTable)
$table = $output[-1]
# A function answers its messages and its result in one list.
$output | Select-Object -SkipLast 1

# Two more looks, both without changing anything: at the drive itself, and at the firmware's list.
try { Add-Good "Windows and the drive agree about its $(@(Get-Drive $table).Count) partitions" } catch { Add-Problem $_.Exception.Message }
try {
    if (Test-WindowsOption @(Get-BootOrder)) { Add-Good 'The firmware has the entry for Windows that the menu uses' } else { Add-Problem 'The firmware has no entry for Windows that the menu could use.' }
} catch { Add-Problem "The firmware's list could not be read: $($_.Exception.Message)" }

if ($Undo) {
    # Taking back is allowed with a problem on the list above: it is what one does then.
    $steps = if ($Undo -eq 'All') { 'MenuFirst', 'TryMenu', 'Files', 'Partitions', 'Shrink' } else { , $Undo }
    foreach ($step in $steps) {
        if ($Undo -eq 'All') {
            $state = Get-State
            if (-not $state) { break }
            if ($step -in 'MenuFirst', 'TryMenu' -and $state.Option -lt 0) { continue }
            if ($step -eq 'MenuFirst' -and -not (Test-OurOption $state)) { continue }
            if ($step -eq 'Files' -and -not $state.MacId) { continue }
        }
        switch ($step) {
            'Update' { Undo-Update $table $state }
            'MenuFirst' { Step-Order $state $false }
            'SaveFiles' { Step-SaveFiles $table $state $true }
            'TryMenu' { Undo-TryMenu $state }
            'Files' { Undo-Files $table $state }
            'Partitions' { Undo-Partitions $table $state }
            'Shrink' { Undo-Shrink $table $state }
            'Hibernation' { Step-Hibernation 'on' }
            'Table' { Write-Output 'Windows works the same with its table in either place. There is nothing to take back.' }
            'PageFile' { Undo-PageFile }
            'RestorePoints' { throw 'Deleted restore points do not come back. Windows makes new ones.' }
            'Journal' { Write-Output 'Windows makes its list of changed files again by itself. There is nothing to take back.' }
        }
    }
    return
}

$root = $firmwareFiles = $saved = $files = $null
if ($Media) {
    $root = Get-RootInfo (Join-Path $Media 'root-windows.img')
    $firmwareFiles = Get-Firmware $Media
    Add-Good "macOS on the USB drive is complete, $(Format-Size $root.Length)"
    if (-not $firmwareFiles.Adsp) { Add-Note 'Without a14-adsp.bin there is no sound.' }
    if (-not $firmwareFiles.Zap) { Add-Note 'Without a14-zap.bin there are no graphics.' }
}
if ($Menu) { Test-Menu $Menu; Add-Good 'The boot menu is the right one' }
if ($Bundle) {
    try { $files = Get-BundleInfo $Bundle ([bool]$Image); Add-Good 'The bundle is complete' } catch { Add-Problem $_.Exception.Message }
}
if ($KeepMacFiles) {
    if ($Do -ne 'Files' -or -not $Media -or -not $files) { throw '-KeepMacFiles goes with -Do Files, -Media and -Bundle.' }
    $saved = Get-Saved (Join-Path $Media 'mac-data.bin') (Join-Path $files.Payloads 'scratch-data.img')
    Add-Good "The files that macOS saved on the USB drive come along, $(Format-Size ($saved.Count * $Page))"
}

if ($Do) {
    if ($Do -ne 'Update' -and -not $WindowsCanBeReplaced) { throw 'Changing partitions can lose Windows. Have a copy of it or a Windows installer stick, then add -WindowsCanBeReplaced. Nothing was changed.' }
    if ($table.Protected -and -not $HaveRecoveryKey) { throw 'BitLocker protects C:. Write its recovery key down somewhere else first, then add -HaveRecoveryKey. Nothing was changed.' }
    if ($script:problems) { throw 'Stopped because of the lines that start with NO. Nothing was changed.' }
    switch ($Do) {
        'Journal' {
            $null = @(Get-Plan $table)
            if ($script:blocker -notmatch '\$UsnJrnl') { throw 'This list is not in the way. Nothing was changed.' }
            Step-Journal
        }
        'Hibernation' {
            $null = @(Get-Plan $table)
            if ($script:blocker -notmatch 'hiberfil') { throw 'The hibernation file is not in the way. Nothing was changed.' }
            Step-Hibernation 'off'
        }
        'RestorePoints' { Step-RestorePoints }
        'PageFile' { Step-PageFile }
        'Table' { Step-Table $table }
        'Shrink' { Step-Shrink $table $state }
        'Partitions' { Step-Partitions $table $state }
        'Files' { Step-Files $table $state $root $firmwareFiles $files $saved }
        'TryMenu' { Step-TryMenu $table $state }
        'SaveFiles' { Step-SaveFiles $table $state $false }
        'MenuFirst' {
            if ((Get-Installed $table $state).Menu.Trial) { throw 'macOS on the internal drive starts as a trial and saves nothing. -Do SaveFiles comes first. Nothing was changed.' }
            Step-Order $state $true
        }
        'Update' { Step-Update $table $state $files }
    }
    return
}

if ($state) {
    Add-Note "An installation has begun: C: smaller, $(if ($state.MacId) { 'partitions made' } else { 'no partitions yet' }), $(if ($state.Option -ge 0) { 'menu added' } else { 'no menu yet' })."
    Write-Output "`nStopped here. Nothing on this computer was changed."
    return
}
$output = @(Get-Plan $table)
$plan = if ($output -and $output[-1] -isnot [string]) { $output[-1] }
$output | Where-Object { $_ -is [string] }
if ($plan) {
    $after = if ($plan.Next) { "Partition $($plan.Next.Number) and those after it stay as they are" } else { 'Nothing follows' }
    Write-Output @"

What an installation would do:
  C:          $(Format-Size $plan.Windows.Size) becomes $(Format-Size $plan.WindowsSize), same start at byte $($plan.Windows.Offset), new size $($plan.WindowsSize) bytes
  A14 boot    new, 1 GB, FAT32, at byte $($plan.BootStart), size $BootBytes
  A14 macOS   new, $(Format-Size $plan.MacSize), at byte $($plan.MacStart), size $($plan.MacSize)
  $after
"@
}
if ($script:wanted -and -not $state) { Show-Ways }
if ($script:problems) { Write-Output "`n$($script:problems.Count) of the checks say NO, so an installation would not start." }
Write-Output "`nStopped here. Nothing on this computer was changed."
