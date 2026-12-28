# Brings what macOS wrote down at its last start from the internal drive into two files, for tools/read-yoga-boot-log.py: the kernel's log from the
# partition "A14 macOS" and the loader's from "A14 boot". It opens the drive for reading only.
#
#   read-internal-log.ps1 [-To FOLDER]      in an administrator PowerShell
[CmdletBinding()]
param([string]$To)
$ErrorActionPreference = 'Stop'
# Not as the default above: Windows PowerShell 5.1 has no value for it there.
if (-not $To) { $To = $PSScriptRoot }
$MacType = '{41313443-4d41-434f-8053-556e69584e55}'
$Page = 4096
$LogBlocks = 1027
$disk = (Get-Partition -DriveLetter $env:SystemDrive[0]).DiskNumber
$parts = @(Get-Partition -DiskNumber $disk | Where-Object { "$($_.GptType)" -eq $MacType })
if ($parts.Count -ne 1) { throw 'There is no partition "A14 macOS" on the internal drive.' }
$mac = $parts[0]

if (-not ('ZenbookA14.Reader' -as [type])) {
    Add-Type -TypeDefinition @'
namespace ZenbookA14 {
    using System;
    using System.Runtime.InteropServices;
    public static class Reader {
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern Microsoft.Win32.SafeHandles.SafeFileHandle CreateFile(string name, uint access, uint sharing, IntPtr security, uint disposition,
            uint flags, IntPtr template);
        // GENERIC_READ; others may read and write; OPEN_EXISTING.
        public static Microsoft.Win32.SafeHandles.SafeFileHandle Open(int disk) {
            return CreateFile("\\\\.\\PhysicalDrive" + disk, 0x80000000u, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
        }
    }
}
'@
}
$handle = [ZenbookA14.Reader]::Open($disk)
if ($handle.IsInvalid) { throw 'Windows does not open the internal drive. Run this as administrator.' }
$stream = [IO.FileStream]::new($handle, [IO.FileAccess]::Read, $Page, $false)
try {
    function Read-At([int64]$At, [int]$Count) {
        $bytes = New-Object byte[] $Count
        $null = $stream.Seek($At, [IO.SeekOrigin]::Begin)
        $done = 0
        while ($done -lt $Count) { $got = $stream.Read($bytes, $done, $Count - $done); if ($got -le 0) { throw "Short read at $At." }; $done += $got }
        , $bytes
    }
    $head = Read-At $mac.Offset $Page
    if ([Text.Encoding]::ASCII.GetString($head, 0, 8) -cne 'A14MACOS') { throw 'macOS is not on its partition.' }
    $log = $null
    for ($i = 0; $i -lt [BitConverter]::ToInt32($head, 48); $i++) {
        if ([Text.Encoding]::ASCII.GetString($head, 64 + 32 * $i, 8).TrimEnd([char]0) -ceq 'log') { $log = Read-At ($mac.Offset + [BitConverter]::ToInt64($head, 72 + 32 * $i) * $Page) ($LogBlocks * $Page) }
    }
} finally { $stream.Dispose() }
if (-not $log -or [Text.Encoding]::ASCII.GetString($log, 0, 8) -cne 'YOGALOG1') { throw 'The partition has no log.' }
$file = Join-Path $To 'internal-kernel-log.bin'
[IO.File]::WriteAllBytes($file, $log)
Write-Output "ok    The kernel's log is in $file"

# The loader's log. "A14 boot" lies right in front of macOS's partition.
$boot = @(Get-Partition -DiskNumber $disk | Where-Object { $_.Offset + $_.Size -eq $mac.Offset })
$path = if ($boot.Count -eq 1) { @($boot[0].AccessPaths | Where-Object { $_ -like '\\?\Volume{*' })[0] }
$found = if ($path) { @([IO.Directory]::GetFiles($path, 'yoga-boot.log', [IO.SearchOption]::AllDirectories)) }
if ($found) {
    $file = Join-Path $To 'internal-loader-log.txt'
    [IO.File]::Copy(@($found)[0], $file, $true)
    Write-Output "ok    The loader's log is in $file"
} else { Write-Output 'note  There is no log of the loader on "A14 boot"' }
Write-Output 'This only read the internal drive.'
