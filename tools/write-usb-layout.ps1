<#
Write usb-media-layout.json, which deploy-usb-root.ps1 checks before it activates a boot entry.
Run it as administrator once root-windows.img is on the USB drive, and again whenever that file is replaced.
The disk is opened read-only. The only file written is usb-media-layout.json on the USB drive.
#>
param(
    [Parameter(Mandatory = $true)][ValidatePattern('^[A-Za-z]$')][string]$DataDrive
)

$ErrorActionPreference = 'Stop'

$partition = Get-Partition -DriveLetter $DataDrive
$disk = Get-Disk -Number $partition.DiskNumber
$volume = Get-Volume -DriveLetter $DataDrive
if ($disk.BusType -ne 'USB' -or $disk.IsBoot -or $disk.IsSystem -or $disk.LogicalSectorSize -ne 512 -or
    $volume.FileSystem -ne 'exFAT') {
    throw 'Expected an exFAT data partition on an external USB disk with 512-byte sectors.'
}

$media = "${DataDrive}:\UniXNU\macos-27.3-26C5035r"
$root = Join-Path $media 'root-windows.img'
$length = [uint64](Get-Item -LiteralPath $root).Length
$clusterBytes = [uint64]$volume.AllocationUnitSize

# fsutil returns 1 on exFAT even when it prints full retrieval pointers.
$extents = fsutil.exe file queryextents $root | Out-String
$records = [regex]::Matches($extents, '(?im)^\s*VCN:\s*0x([0-9a-f]+)[^\r\n]*?0x([0-9a-f]+)\s+LCN:\s*0x([0-9a-f]+)')
if ($records.Count -ne 1 -or $records[0].Groups[1].Value -ne '0' -or
    $length -gt ([Convert]::ToUInt64($records[0].Groups[2].Value, 16) * $clusterBytes)) {
    throw 'root-windows.img is fragmented. Copy it again onto a freshly formatted data partition.'
}
$lcn = [Convert]::ToUInt64($records[0].Groups[3].Value, 16)

$header = New-Object byte[] 4096
$stream = [IO.File]::OpenRead($root)
try {
    if ($stream.Read($header, 0, $header.Length) -ne $header.Length) { throw 'Short root manifest read.' }
} finally { $stream.Dispose() }
$sha256 = [Security.Cryptography.SHA256]::Create()
try {
    $headerHash = [BitConverter]::ToString($sha256.ComputeHash($header, 0, 4064)).Replace('-', '')
} finally { $sha256.Dispose() }
if ([Text.Encoding]::ASCII.GetString($header, 0, 8) -cne 'SHNGROOT' -or
    [BitConverter]::ToUInt64($header, 16) -ne $length -or
    [BitConverter]::ToString($header, 4064, 32).Replace('-', '') -ne $headerHash) {
    throw 'root-windows.img has no valid root manifest. Build it with tools/build-usb-root.py.'
}

Add-Type -Namespace UniXnuA14 -Name LayoutMedia -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet=System.Runtime.InteropServices.CharSet.Unicode, SetLastError=true)]
public static extern Microsoft.Win32.SafeHandles.SafeFileHandle CreateFile(string name, uint access, uint sharing,
    System.IntPtr security, uint disposition, uint flags, System.IntPtr template);
'@
# GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING
$handle = [UniXnuA14.LayoutMedia]::CreateFile(('\\.\PhysicalDrive' + $disk.Number), 2147483648, 3,
    [IntPtr]::Zero, 3, 0, [IntPtr]::Zero)
if ($handle.IsInvalid) { throw 'Could not open the USB disk for reading. Run this as administrator.' }
$raw = [IO.FileStream]::new($handle, [IO.FileAccess]::Read, 4096, $false)
try {
    $null = $raw.Seek([int64]$partition.Offset, [IO.SeekOrigin]::Begin)
    $exfat = New-Object byte[] 512
    if ($raw.Read($exfat, 0, $exfat.Length) -ne $exfat.Length -or
        [Text.Encoding]::ASCII.GetString($exfat, 3, 8) -cne 'EXFAT   ' -or $exfat[108] -ne 9 -or
        $exfat[109] -gt 16 -or (512 -shl $exfat[109]) -ne $clusterBytes) {
        throw 'Unexpected exFAT geometry on the USB data partition.'
    }
    $heap = [uint64][BitConverter]::ToUInt32($exfat, 88) * 512
    $offset = [uint64]($partition.Offset + $heap + $lcn * $clusterBytes)
    if ($offset % 4096 -or $offset + $length -gt $partition.Offset + $partition.Size) {
        throw 'root-windows.img is not 4 KiB aligned inside its partition.'
    }
    $null = $raw.Seek([int64]$offset, [IO.SeekOrigin]::Begin)
    $first = New-Object byte[] 4096
    if ($raw.Read($first, 0, $first.Length) -ne $first.Length -or
        [Convert]::ToBase64String($first) -cne [Convert]::ToBase64String($header)) {
        throw 'The raw USB read does not match root-windows.img.'
    }
} finally { $raw.Dispose() }

$layout = [ordered]@{
    partition_offset = [uint64]$partition.Offset
    root = [ordered]@{
        start_lba = [uint64]($offset / 512)
        sectors = [uint64]($length / 512)
        bytes = $length
        manifest_sha256 = $headerHash.ToLowerInvariant()
    }
}
$target = Join-Path $media 'usb-media-layout.json'
[IO.File]::WriteAllText($target, ($layout | ConvertTo-Json) + "`n", (New-Object Text.UTF8Encoding($false)))
Write-Output "Wrote $target (root LBA $($layout.root.start_lba), $($layout.root.sectors) sectors)."
