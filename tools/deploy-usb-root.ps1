param(
    [Parameter(Mandatory = $true)][string]$Bundle,
    [Parameter(Mandatory = $true)][ValidatePattern('^[A-Za-z]$')][string]$DataDrive,
    [Parameter(Mandatory = $true)][Guid]$EspId,
    [Parameter(Mandatory = $true)][ValidatePattern('^[0-9a-f]{7,40}$')][string]$Revision,
    # USB-C port the drive will boot from: 0 is nearest the display hinge, 1 is nearest the user.
    [ValidateSet(0, 1)][int]$UsbPort = 0,
    # Start over: forget every file, setting and app that macOS has saved on the drive.
    [switch]$EraseMacData
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$partition = Get-Partition -DriveLetter $DataDrive
$disk = Get-Disk -Number $partition.DiskNumber
$volume = Get-Volume -DriveLetter $DataDrive
$espRoot = '\\?\Volume{' + $EspId.ToString() + '}\'
$esp = @(Get-Partition -DiskNumber $disk.Number | Where-Object { $_.AccessPaths -contains $espRoot })
$espVolume = @(Get-Volume | Where-Object Path -eq $espRoot)
if ($disk.BusType -ne 'USB' -or $disk.IsBoot -or $disk.IsSystem -or $disk.LogicalSectorSize -ne 512 -or
    $volume.FileSystem -ne 'exFAT' -or $esp.Count -ne 1 -or $espVolume.Count -ne 1 -or
    $esp[0].IsBoot -or $esp[0].IsSystem -or $esp[0].GptType -ne '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}' -or
    $espVolume[0].FileSystem -ne 'FAT32') {
    throw 'Expected the Zenbook A14 USB exFAT data partition and its FAT32 EFI partition on the same external disk.'
}

$media = "${DataDrive}:\UniXNU\macos-27.3-26C5035r"
$layout = Get-Content -Raw -LiteralPath (Join-Path $media 'usb-media-layout.json') | ConvertFrom-Json
$root = Join-Path $media 'root-windows.img'
$length = (Get-Item -LiteralPath $root).Length
$clusterBytes = [uint64]$volume.AllocationUnitSize

function Get-ContiguousCluster([string]$Path, [uint64]$Length) {
    $extents = fsutil.exe file queryextents $Path | Out-String
    $records = [regex]::Matches($extents, '(?im)^\s*VCN:\s*0x([0-9a-f]+)[^\r\n]*?0x([0-9a-f]+)\s+LCN:\s*0x([0-9a-f]+)')
    # fsutil returns 1 on exFAT even when it prints full retrieval pointers.
    if ($records.Count -ne 1 -or $records[0].Groups[1].Value -ne '0' -or
        $Length -gt ([Convert]::ToUInt64($records[0].Groups[2].Value, 16) * $clusterBytes)) {
        throw "The file must occupy a single contiguous USB extent: $Path"
    }
    [Convert]::ToUInt64($records[0].Groups[3].Value, 16)
}

# The CRC-32 of $Data from byte $From to its end.
function Get-Crc32([byte[]]$Data, [int]$From) {
    if (-not ('UniXnuYoga.Checksum' -as [type])) {
        Add-Type -TypeDefinition @'
namespace UniXnuYoga {
    public static class Checksum {
        public static uint Crc32(byte[] data, int from) {
            uint[] table = new uint[256];
            for (uint i = 0; i < 256; i++) {
                uint c = i;
                for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                table[i] = c;
            }
            uint crc = 0xFFFFFFFFu;
            for (int i = from; i < data.Length; i++) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
            return ~crc;
        }
    }
}
'@
    }
    [UniXnuYoga.Checksum]::Crc32($Data, $From)
}

# The two files as the kernel reads them: "A14ADSP1", their sizes, a CRC-32 of what follows the first page; then each from a page's start.
# Nothing for files that are not the 32-bit ELF images the kernel takes.
function New-AdspImage([byte[]]$Tree, [byte[]]$Program) {
    foreach ($elf in @(, $Tree) + @(, $Program)) {
        if ($elf.Length -lt 52 -or $elf.Length -gt 64MB -or $elf[0] -ne 0x7f -or $elf[1] -ne 0x45 -or $elf[2] -ne 0x4c -or
            $elf[3] -ne 0x46 -or $elf[4] -ne 1) { return }
    }
    $programAt = 4096 + [int][Math]::Ceiling($Tree.Length / 4096) * 4096
    $image = New-Object byte[] ($programAt + [int][Math]::Ceiling($Program.Length / 4096) * 4096)
    [Text.Encoding]::ASCII.GetBytes('A14ADSP1').CopyTo($image, 0)
    [BitConverter]::GetBytes([uint32]$Tree.Length).CopyTo($image, 8)
    [BitConverter]::GetBytes([uint32]$Program.Length).CopyTo($image, 12)
    $Tree.CopyTo($image, 4096)
    $Program.CopyTo($image, $programAt)
    [BitConverter]::GetBytes((Get-Crc32 $image 4096)).CopyTo($image, 16)
    , $image
}

# The video decoder's firmware as the kernel reads it (package/a14-video/A14VideoFiles.h): "A14VIDE1", the number of files, then for each
# its name (32 bytes), its size, where it starts and its CRC-32; then each file from a page's start. Nothing when none of the files is a
# 32-bit ELF image.
function New-VideoImage([string[]]$Paths) {
    $files = @()
    $length = 4096
    foreach ($path in $Paths) {
        $bytes = [IO.File]::ReadAllBytes($path)
        $name = [IO.Path]::GetFileName($path).ToLowerInvariant()
        if ($files.Count -lt 4 -and $name -cmatch '^[a-z0-9._-]{1,32}$' -and $bytes.Length -ge 52 -and $bytes.Length -le 16MB -and
            $bytes[0] -eq 0x7f -and $bytes[1] -eq 0x45 -and $bytes[2] -eq 0x4c -and $bytes[3] -eq 0x46 -and $bytes[4] -eq 1) {
            $files += [pscustomobject]@{ Name = $name; Bytes = $bytes; At = $length }
            $length += [int][Math]::Ceiling($bytes.Length / 4096) * 4096
        }
    }
    if ($files.Count -eq 0) { return }
    $image = New-Object byte[] $length
    [Text.Encoding]::ASCII.GetBytes('A14VIDE1').CopyTo($image, 0)
    [BitConverter]::GetBytes([uint32]$files.Count).CopyTo($image, 8)
    for ($i = 0; $i -lt $files.Count; $i++) {
        $entry = 16 + 48 * $i
        [Text.Encoding]::ASCII.GetBytes($files[$i].Name).CopyTo($image, $entry)
        [BitConverter]::GetBytes([uint32]$files[$i].Bytes.Length).CopyTo($image, $entry + 32)
        [BitConverter]::GetBytes([uint32]$files[$i].At).CopyTo($image, $entry + 36)
        [BitConverter]::GetBytes((Get-Crc32 ($files[$i].Bytes) 0)).CopyTo($image, $entry + 40)
        $files[$i].Bytes.CopyTo($image, $files[$i].At)
    }
    , $image
}

# exFAT takes the first free clusters it finds. While that gives more than one piece, keep the first piece out of the
# way with a placeholder and try again; the placeholders go at the end.
function New-ContiguousFile([string]$Path, [int64]$Length) {
    $pads = @()
    try {
        for ($attempt = 0; $attempt -lt 32; $attempt++) {
            $file = [IO.FileStream]::new($Path, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write)
            try { $file.SetLength($Length); $file.Flush($true) } finally { $file.Dispose() }
            $extents = fsutil.exe file queryextents $Path | Out-String
            $records = [regex]::Matches($extents, '(?im)^\s*VCN:\s*0x([0-9a-f]+)[^\r\n]*?0x([0-9a-f]+)\s+LCN:\s*0x([0-9a-f]+)')
            if ($records.Count -eq 1) { return }
            $pad = "$Path.pad$attempt.tmp"
            $pads += $pad
            [IO.File]::Move($Path, $pad)
            if ($records.Count -eq 0) { throw "Windows does not say where it put $Path." }
            $file = [IO.FileStream]::new($pad, [IO.FileMode]::Open, [IO.FileAccess]::Write)
            try {
                $file.SetLength([int64]([Convert]::ToUInt64($records[0].Groups[2].Value, 16) * $clusterBytes))
                $file.Flush($true)
            } finally { $file.Dispose() }
        }
        throw "The drive has no $([math]::Round($Length / 1GB)) GB of free space in one piece."
    } finally {
        foreach ($pad in $pads) { if ([IO.File]::Exists($pad)) { [IO.File]::Delete($pad) } }
    }
}

$lcn = Get-ContiguousCluster $root $length
$sectors = [uint64]($length / 512)
if ($clusterBytes -lt 4096 -or $length % 4096 -or
    $layout.partition_offset -ne $partition.Offset -or $layout.root.sectors -ne $sectors -or $layout.root.bytes -ne $length) {
    throw 'The live root image extent differs from the verified media layout.'
}

$header = New-Object byte[] 4096
$stream = [IO.File]::OpenRead($root)
try {
    if ($stream.Read($header, 0, $header.Length) -ne $header.Length) { throw 'Short root manifest read.' }
} finally { $stream.Dispose() }
$sha256 = [Security.Cryptography.SHA256]::Create()
try {
    $headerHash = [BitConverter]::ToString($sha256.ComputeHash($header, 0, 4064)).Replace('-', '')
} finally { $sha256.Dispose() }
if ([Text.Encoding]::ASCII.GetString($header, 0, 8) -ne 'SHNGROOT' -or
    [BitConverter]::ToUInt64($header, 16) -ne $length -or
    [BitConverter]::ToString($header, 4064, 32).Replace('-', '') -ne $headerHash -or
    $headerHash -ne $layout.root.manifest_sha256) {
    throw 'USB root manifest readback failed.'
}

Add-Type -Namespace UniXnuYoga -Name ExternalMedia -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet=System.Runtime.InteropServices.CharSet.Unicode, SetLastError=true)]
public static extern Microsoft.Win32.SafeHandles.SafeFileHandle CreateFile(string name, uint access, uint sharing,
    System.IntPtr security, uint disposition, uint flags, System.IntPtr template);
[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet=System.Runtime.InteropServices.CharSet.Unicode, SetLastError=true)]
public static extern bool MoveFileEx(string source, string destination, uint flags);
'@
$handle = [UniXnuYoga.ExternalMedia]::CreateFile(('\\.\PhysicalDrive' + $disk.Number), 2147483648, 3,
    [IntPtr]::Zero, 3, 0, [IntPtr]::Zero)
if ($handle.IsInvalid) { throw 'Could not open the identified external USB disk for read-only verification.' }
$raw = [IO.FileStream]::new($handle, [IO.FileAccess]::Read, 4096, $false)
try {
    $null = $raw.Seek($partition.Offset, [IO.SeekOrigin]::Begin)
    $exfat = New-Object byte[] 512
    if ($raw.Read($exfat, 0, $exfat.Length) -ne $exfat.Length -or
        [Text.Encoding]::ASCII.GetString($exfat, 3, 8) -cne 'EXFAT   ' -or $exfat[108] -ne 9 -or
        $exfat[109] -gt 16 -or (512 -shl $exfat[109]) -ne $clusterBytes) {
        throw 'External USB exFAT geometry readback failed.'
    }
    $heap = [uint64][BitConverter]::ToUInt32($exfat, 88) * 512
    $offset = [uint64]($partition.Offset + $heap + $lcn * $clusterBytes)
    $lba = [uint64]($offset / 512)
    if ($offset % 4096 -or $offset + $length -gt $partition.Offset + $partition.Size -or
        $lba -ne $layout.root.start_lba) { throw 'External USB root LBA changed.' }
    $null = $raw.Seek([int64]$offset, [IO.SeekOrigin]::Begin)
    $first = New-Object byte[] 4096
    if ($raw.Read($first, 0, $first.Length) -ne $first.Length -or
        [Convert]::ToBase64String($first) -cne [Convert]::ToBase64String($header)) {
        throw 'Raw external USB read does not match the root image file.'
    }

    $logPath = Join-Path $media 'kernel-boot-log.bin'
    $logBlocks = 1027
    $logLength = $logBlocks * 4096
    if (-not [IO.File]::Exists($logPath)) {
        $initial = New-Object byte[] $logLength
        [Text.Encoding]::ASCII.GetBytes('YOGALOG1').CopyTo($initial, 0)
        [Guid]::NewGuid().ToByteArray().CopyTo($initial, 8)
        [BitConverter]::GetBytes([uint32]$logBlocks).CopyTo($initial, 24)
        $file = [IO.FileStream]::new($logPath, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write)
        try {
            $file.Write($initial, 0, $initial.Length)
            $file.Flush($true)
        } finally { $file.Dispose() }
    }
    if ((Get-Item -LiteralPath $logPath).Length -ne $logLength) { throw 'Unexpected log file size.' }
    $logHeader = New-Object byte[] 4096
    $file = [IO.File]::OpenRead($logPath)
    try {
        if ($file.Read($logHeader, 0, $logHeader.Length) -ne $logHeader.Length -or
            [Text.Encoding]::ASCII.GetString($logHeader, 0, 8) -cne 'YOGALOG1' -or
            [BitConverter]::ToUInt32($logHeader, 24) -ne $logBlocks) { throw 'Invalid USB log file header.' }
    } finally { $file.Dispose() }
    $logCluster = Get-ContiguousCluster $logPath $logLength
    $logOffset = [uint64]($partition.Offset + $heap + $logCluster * $clusterBytes)
    if ($logOffset % 4096 -or $logOffset + $logLength -gt $partition.Offset + $partition.Size -or
        ($logOffset -lt $offset + $length -and $offset -lt $logOffset + $logLength)) {
        throw 'USB log extent exceeds its partition or overlaps the root image.'
    }
    $null = $raw.Seek([int64]$logOffset, [IO.SeekOrigin]::Begin)
    if ($raw.Read($first, 0, $first.Length) -ne $first.Length -or
        [Convert]::ToBase64String($first) -cne [Convert]::ToBase64String($logHeader)) {
        throw 'Raw external USB read does not match the log file header.'
    }
    $logLba = [uint64]($logOffset / 512)
    $logId = [BitConverter]::ToString($logHeader, 8, 16).Replace('-', '').ToLowerInvariant()
    # Where macOS keeps its files between starts (package/yoga-usb/YogaDataStore.h). It takes the free space of the
    # drive, in one piece, and stays from one bundle to the next. Block 0 says where it is; the kernel checks that.
    $storePath = Join-Path $media 'mac-data.bin'
    if ($EraseMacData -and [IO.File]::Exists($storePath)) {
        [IO.File]::Delete($storePath)
        Write-Output 'Erased the files macOS had saved.'
    }
    $storeLba = [uint64]0
    if (-not [IO.File]::Exists($storePath)) {
        $free = [int64](Get-Volume -DriveLetter $DataDrive).SizeRemaining
        # Leave some room, and use no more than the 64 GB disk could fill.
        $storeLength = [int64]([math]::Min([math]::Floor(($free - 1GB) / 1GB), 66)) * 1GB
        if ($storeLength -lt 8GB) {
            Write-Warning 'The drive has less than 9 GB free, so macOS will forget everything when it shuts down.'
        } else {
            New-ContiguousFile $storePath $storeLength
            # The first block, and two blank ones that tell macOS to start with an empty disk. The rest is not written:
            # macOS reads nothing there that it has not written itself.
            $anchor = New-Object byte[] 12288
            [Text.Encoding]::ASCII.GetBytes('YOGASTR1').CopyTo($anchor, 0)
            $storeOffset = [uint64]($partition.Offset + $heap + (Get-ContiguousCluster $storePath $storeLength) * $clusterBytes)
            [BitConverter]::GetBytes([uint64]($storeOffset / 512)).CopyTo($anchor, 8)
            [BitConverter]::GetBytes([uint64]($storeLength / 4096)).CopyTo($anchor, 16)
            $file = [IO.FileStream]::new($storePath, [IO.FileMode]::Open, [IO.FileAccess]::Write)
            try {
                $file.Write($anchor, 0, $anchor.Length)
                $file.Flush($true)
            } finally { $file.Dispose() }
            Write-Output "Made a $([math]::Round($storeLength / 1GB)) GB file for what macOS saves."
        }
    }
    if ([IO.File]::Exists($storePath)) {
        $storeLength = [int64](Get-Item -LiteralPath $storePath).Length
        $storeOffset = [uint64]($partition.Offset + $heap + (Get-ContiguousCluster $storePath $storeLength) * $clusterBytes)
        if ($storeOffset % 4096 -or $storeLength % 4096 -or $storeOffset + $storeLength -gt $partition.Offset + $partition.Size -or
            ($storeOffset -lt $offset + $length -and $offset -lt $storeOffset + $storeLength) -or
            ($storeOffset -lt $logOffset + $logLength -and $logOffset -lt $storeOffset + $storeLength)) {
            throw 'The file for what macOS saves overlaps another one.'
        }
        $null = $raw.Seek([int64]$storeOffset, [IO.SeekOrigin]::Begin)
        if ($raw.Read($first, 0, $first.Length) -ne $first.Length -or
            [Text.Encoding]::ASCII.GetString($first, 0, 8) -cne 'YOGASTR1' -or
            [BitConverter]::ToUInt64($first, 8) -ne $storeOffset / 512 -or
            [BitConverter]::ToUInt64($first, 16) -ne $storeLength / 4096) {
            throw "$storePath is damaged. Run make-usb.ps1 with -Update -EraseMacData to start over; that loses what macOS saved."
        }
        $storeLba = [uint64]($storeOffset / 512)
        Write-Output "Verified the file for what macOS saves at LBA $storeLba."
    }
    $zapLba = [uint64]0
    $zapBytes = [uint32]0
    $zapPath = Join-Path $media 'a14-zap.bin'
    $zapSlotBytes = 16384
    if (-not [IO.File]::Exists($zapPath)) {
        $drvZap = Get-ChildItem -Path 'C:\Windows\System32\DriverStore\FileRepository' -Filter 'qcdxkmsucpurwa.mbn' -Recurse -File -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($drvZap -and $drvZap.Length -ge 52 -and $drvZap.Length -le $zapSlotBytes) {
            $rawZap = [IO.File]::ReadAllBytes($drvZap.FullName)
            if ($rawZap[0] -eq 0x7f -and $rawZap[1] -eq 0x45 -and $rawZap[2] -eq 0x4c -and $rawZap[3] -eq 0x46 -and $rawZap[4] -eq 1) {
                $padded = New-Object byte[] $zapSlotBytes
                [Array]::Copy($rawZap, 0, $padded, 0, $rawZap.Length)
                [BitConverter]::GetBytes([uint32]$rawZap.Length).CopyTo($padded, $zapSlotBytes - 4)
                # Flush to the drive: the check below reads the raw disk, past the file cache.
                $zapFile = [IO.File]::Create($zapPath)
                try { $zapFile.Write($padded, 0, $padded.Length); $zapFile.Flush($true) } finally { $zapFile.Dispose() }
                Write-Output "Staged local ASUS ZAP shader ($($rawZap.Length) bytes) to $zapPath."
            }
        }
    }
    if ([IO.File]::Exists($zapPath) -and (Get-Item -LiteralPath $zapPath).Length -eq $zapSlotBytes) {
        $zapImg = [IO.File]::ReadAllBytes($zapPath)
        $zLen = [BitConverter]::ToUInt32($zapImg, $zapSlotBytes - 4)
        if ($zapImg[0] -eq 0x7f -and $zapImg[1] -eq 0x45 -and $zapImg[2] -eq 0x4c -and $zapImg[3] -eq 0x46 -and
            $zapImg[4] -eq 1 -and $zLen -ge 52 -and $zLen -le ($zapSlotBytes - 4)) {
            $zapCluster = Get-ContiguousCluster $zapPath $zapSlotBytes
            $zapOffset = [uint64]($partition.Offset + $heap + $zapCluster * $clusterBytes)
            if ($zapOffset % 4096 -eq 0 -and $zapOffset + $zapSlotBytes -le $partition.Offset + $partition.Size -and
                -not ($zapOffset -lt $offset + $length -and $offset -lt $zapOffset + $zapSlotBytes) -and
                -not ($zapOffset -lt $logOffset + $logLength -and $logOffset -lt $zapOffset + $zapSlotBytes)) {
                $null = $raw.Seek([int64]$zapOffset, [IO.SeekOrigin]::Begin)
                $zapFirst = New-Object byte[] 4096
                if ($raw.Read($zapFirst, 0, 4096) -eq 4096 -and
                    [Convert]::ToBase64String($zapFirst) -ceq [Convert]::ToBase64String($zapImg, 0, 4096)) {
                    $zapLba = [uint64]($zapOffset / 512)
                    $zapBytes = $zLen
                    Write-Output "Verified external ASUS ZAP shader at LBA $zapLba ($zapBytes bytes)."
                }
            }
        }
    }

    # The audio processor's firmware, for sound: a page of header, its device tree image, its program (package/yoga-usb/A14Adsp.h).
    $adspLba = [uint64]0
    $adspPath = Join-Path $media 'a14-adsp.bin'
    $adspFolder = $null
    if (-not [IO.File]::Exists($adspPath)) {
        $adspFolder = Get-ChildItem -Path 'C:\Windows\System32\DriverStore\FileRepository' -Filter 'qcadsp8380.mbn' -Recurse -File -ErrorAction SilentlyContinue |
            Where-Object { [IO.File]::Exists((Join-Path $_.DirectoryName 'adsp_dtbs.elf')) } |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1 -ExpandProperty DirectoryName
    }
    if ($adspFolder) {
        $adspImage = New-AdspImage ([IO.File]::ReadAllBytes((Join-Path $adspFolder 'adsp_dtbs.elf'))) ([IO.File]::ReadAllBytes((Join-Path $adspFolder 'qcadsp8380.mbn')))
        if ($adspImage -and (Get-Volume -DriveLetter $DataDrive).SizeRemaining -gt 2 * $adspImage.Length) {
            New-ContiguousFile $adspPath $adspImage.Length
            $file = [IO.FileStream]::new($adspPath, [IO.FileMode]::Open, [IO.FileAccess]::Write)
            try { $file.Write($adspImage, 0, $adspImage.Length); $file.Flush($true) } finally { $file.Dispose() }
            Write-Output "Copied the audio processor's firmware ($($adspImage.Length) bytes) to $adspPath."
        }
    }
    if ([IO.File]::Exists($adspPath)) {
        # Clear the mark of a start that did not come back (A14Adsp.h), so that this version tries again.
        $file = [IO.FileStream]::new($adspPath, [IO.FileMode]::Open, [IO.FileAccess]::Write)
        try { $null = $file.Seek(20, [IO.SeekOrigin]::Begin); $file.Write((New-Object byte[] 4), 0, 4); $file.Flush($true) } finally { $file.Dispose() }
        $adspLength = [uint64](Get-Item -LiteralPath $adspPath).Length
        $adspOffset = [uint64]($partition.Offset + $heap + (Get-ContiguousCluster $adspPath $adspLength) * $clusterBytes)
        $adspHead = New-Object byte[] 4096
        $null = $raw.Seek([int64]$adspOffset, [IO.SeekOrigin]::Begin)
        if ($adspOffset % 4096 -eq 0 -and $adspLength % 4096 -eq 0 -and
            $adspOffset + $adspLength -le $partition.Offset + $partition.Size -and
            $raw.Read($adspHead, 0, 4096) -eq 4096 -and [Text.Encoding]::ASCII.GetString($adspHead, 0, 8) -ceq 'A14ADSP1') {
            $adspLba = [uint64]($adspOffset / 512)
            Write-Output "Verified the audio processor's firmware at LBA $adspLba."
        }
    }
    if ($adspLba -eq 0) { Write-Warning 'The audio processor''s firmware is not on the drive, so there will be no sound.' }

    # The video decoder's firmware, for the question of package/a14-video. The kernel finds it through the header of a14-adsp.bin: bytes 64
    # to 71 there are its first sector, or 0. A failure here costs that question and nothing else.
    $videoLba = [uint64]0
    $videoPath = Join-Path $media 'a14-video.bin'
    if ($adspLba -gt 0) {
        try {
            if (-not [IO.File]::Exists($videoPath)) {
                $videoSources = @()
                foreach ($name in 'qcvss8380_pa.mbn', 'qcvss8380.mbn') {
                    $found = Get-ChildItem -Path 'C:\Windows\System32\DriverStore\FileRepository' -Filter $name -Recurse -File -ErrorAction SilentlyContinue |
                        Where-Object { $_.Name -eq $name } | Sort-Object LastWriteTime -Descending | Select-Object -First 1
                    if ($found) { $videoSources += $found.FullName }
                }
                $videoImage = $null
                if ($videoSources.Count -gt 0) { $videoImage = New-VideoImage $videoSources }
                if ($videoImage -and (Get-Volume -DriveLetter $DataDrive).SizeRemaining -gt 2 * $videoImage.Length) {
                    New-ContiguousFile $videoPath $videoImage.Length
                    $file = [IO.FileStream]::new($videoPath, [IO.FileMode]::Open, [IO.FileAccess]::Write)
                    try { $file.Write($videoImage, 0, $videoImage.Length); $file.Flush($true) } finally { $file.Dispose() }
                    Write-Output "Copied the video decoder's firmware ($($videoSources.Count) files, $($videoImage.Length) bytes) to $videoPath."
                }
            }
            if ([IO.File]::Exists($videoPath)) {
                $videoLength = [uint64](Get-Item -LiteralPath $videoPath).Length
                $videoOffset = [uint64]($partition.Offset + $heap + (Get-ContiguousCluster $videoPath $videoLength) * $clusterBytes)
                $videoHead = New-Object byte[] 4096
                $null = $raw.Seek([int64]$videoOffset, [IO.SeekOrigin]::Begin)
                if ($videoOffset % 4096 -eq 0 -and $videoLength % 4096 -eq 0 -and $videoLength -ge 8192 -and
                    $videoOffset + $videoLength -le $partition.Offset + $partition.Size -and
                    $raw.Read($videoHead, 0, 4096) -eq 4096 -and [Text.Encoding]::ASCII.GetString($videoHead, 0, 8) -ceq 'A14VIDE1') {
                    $videoLba = [uint64]($videoOffset / 512)
                    Write-Output "Verified the video decoder's firmware at LBA $videoLba."
                }
            }
        } catch {
            $videoLba = [uint64]0
            Write-Warning "The video decoder's firmware could not be put on the drive: $($_.Exception.Message)"
        }
        # Always written, so that the header never names a file that is gone. Byte 32 is the mark of a question that did not come back.
        $file = [IO.FileStream]::new($adspPath, [IO.FileMode]::Open, [IO.FileAccess]::Write)
        try {
            $null = $file.Seek(32, [IO.SeekOrigin]::Begin); $file.WriteByte(0)
            $null = $file.Seek(64, [IO.SeekOrigin]::Begin); $file.Write([BitConverter]::GetBytes($videoLba), 0, 8)
            $file.Flush($true)
        } finally { $file.Dispose() }
    }
    if ($videoLba -eq 0) { Write-Warning 'The video decoder''s firmware (qcvss8380_pa.mbn, qcvss8380.mbn) is not on the drive, so the kernel cannot ask about it.' }

    # The kernel's list of what macOS reads at every start (package/yoga-usb/A14BootReads.h). Its first block says where it is; the
    # kernel checks that before it writes there. A new list only makes the next start slower, so a file that is not right is made again.
    $readsLba = [uint64]0
    $readsPath = Join-Path $media 'a14-reads.bin'
    $readsBlocks = 64
    $readsLength = $readsBlocks * 4096
    for ($attempt = 0; $attempt -lt 2 -and $readsLba -eq 0; $attempt++) {
        if (-not [IO.File]::Exists($readsPath)) {
            if ((Get-Volume -DriveLetter $DataDrive).SizeRemaining -lt 64MB) { break }
            New-ContiguousFile $readsPath $readsLength
            $readsOffset = [uint64]($partition.Offset + $heap + (Get-ContiguousCluster $readsPath $readsLength) * $clusterBytes)
            $image = New-Object byte[] $readsLength
            [Text.Encoding]::ASCII.GetBytes('A14READ1').CopyTo($image, 0)
            [BitConverter]::GetBytes([uint64]($readsOffset / 512)).CopyTo($image, 8)
            [BitConverter]::GetBytes([uint32]$readsBlocks).CopyTo($image, 16)
            $file = [IO.FileStream]::new($readsPath, [IO.FileMode]::Open, [IO.FileAccess]::Write)
            try { $file.Write($image, 0, $image.Length); $file.Flush($true) } finally { $file.Dispose() }
        }
        if ((Get-Item -LiteralPath $readsPath).Length -eq $readsLength) {
            $readsOffset = [uint64]($partition.Offset + $heap + (Get-ContiguousCluster $readsPath $readsLength) * $clusterBytes)
            $null = $raw.Seek([int64]$readsOffset, [IO.SeekOrigin]::Begin)
            if ($readsOffset % 4096 -eq 0 -and $readsOffset + $readsLength -le $partition.Offset + $partition.Size -and
                $raw.Read($first, 0, $first.Length) -eq $first.Length -and
                [Text.Encoding]::ASCII.GetString($first, 0, 8) -ceq 'A14READ1' -and
                [BitConverter]::ToUInt64($first, 8) -eq $readsOffset / 512 -and
                [BitConverter]::ToUInt32($first, 16) -eq $readsBlocks) {
                $readsLba = [uint64]($readsOffset / 512)
                Write-Output "Verified the list of what macOS reads at the start, at LBA $readsLba."
            }
        }
        if ($readsLba -eq 0) { [IO.File]::Delete($readsPath) }
    }
    if ($readsLba -eq 0) { Write-Warning 'The drive has no room for the list of what macOS reads at the start, so starts stay slower.' }
} finally { $raw.Dispose() }

$bundleRoot = (Resolve-Path -LiteralPath $Bundle).ProviderPath
$manifest = Get-Content -Raw -LiteralPath (Join-Path $bundleRoot 'manifest.json') | ConvertFrom-Json
if (-not $manifest.usb_root_extent_required) { throw 'Expected a verified USB root ESP bundle.' }
$deployment = 'Payloads\UsbRoot-' + $Revision
$installed = $espRoot + 'EFI\UniXNU\' + $deployment
$source = Join-Path $bundleRoot 'esp\EFI\UniXNU\Payloads'
$configSource = Join-Path $bundleRoot 'esp\EFI\UniXNU\unixnu.toml'
$files = @('DarwinBoot.efi', 'kernel.macho', 'kernel.macho.adt', 'kernel.macho.trustcache', 'kernel.macho.crypto-hmac.json',
           'kernel.macho.vroot', 'scratch-data.img')
$hasGpuAddon = $null -ne $manifest.sha256.PSObject.Properties['esp/EFI/UniXNU/Payloads/kernel.macho.gpuaddon']
if ($hasGpuAddon) {
    $files += 'kernel.macho.gpuaddon'
}
foreach ($name in $files) {
    $property = $manifest.sha256.PSObject.Properties["esp/EFI/UniXNU/Payloads/$name"]
    if (-not $hasGpuAddon -and $name -eq 'kernel.macho.trustcache' -and
        $property.Value -ne '002db2e6ee9000c891bad43247bfa9c55ad6d3b2ee62e6c0b9e1965e78926da6') {
        throw 'Expected the unchanged 26C5035r Static, System and App trust caches.'
    }
    if (-not $property -or (Get-FileHash -LiteralPath (Join-Path $source $name)).Hash -ne $property.Value) {
        throw "CI artifact digest mismatch for $name."
    }
}
$configDigest = $manifest.sha256.PSObject.Properties['esp/EFI/UniXNU/unixnu.toml'].Value
if ((Get-FileHash -LiteralPath $configSource).Hash -ne $configDigest) { throw 'CI menu digest mismatch.' }

$config = [IO.File]::ReadAllText($configSource)
$config = $config.Replace('Payloads/', ($deployment.Replace('\', '/') + '/'))
$arg = 'args = "' + $manifest.boot_args + '"'
if ([regex]::Matches($config, [regex]::Escape($arg)).Count -ne 1) { throw 'Unexpected CI boot arguments.' }
$storageArgs = "yoga-usb-root-lba=$lba yoga-usb-root-sectors=$sectors yoga-usb-log-lba=$logLba yoga-usb-log-id=$logId"
if ($storeLba -gt 0) { $storageArgs += " yoga-store-lba=$storeLba" }
$storageArgs += " a14-usb-port=$UsbPort"
if ($zapLba -gt 0 -and $zapBytes -gt 0) { $storageArgs += " yoga-zap-lba=$zapLba yoga-zap-bytes=$zapBytes" }
else { Write-Warning 'The graphics firmware (qcdxkmsucpurwa.mbn) was not found in Windows, so graphics will not start.' }
if ($adspLba -gt 0) { $storageArgs += " a14-adsp-lba=$adspLba" }
if ($readsLba -gt 0) { $storageArgs += " a14-reads-lba=$readsLba" }
# DarwinBoot refuses a longer line.
if ($manifest.boot_args.Length + 1 + $storageArgs.Length -gt 1022) { throw 'The boot arguments are too long.' }
$config = $config.Replace($arg, ('args = "' + $manifest.boot_args + ' ' + $storageArgs + '"'))

# Every bundle gets its own folder and the EFI partition only holds three, so remove the ones that nothing boots any
# more. The entry in use stays, together with the one it replaced, until the new one is verified and active.
function Remove-UnusedDeployment([string]$PayloadRoot, [string[]]$MenuPaths) {
    $inUse = @()
    foreach ($path in $MenuPaths) {
        if (-not [IO.File]::Exists($path)) { continue }
        foreach ($match in [regex]::Matches([IO.File]::ReadAllText($path), 'Payloads/(UsbRoot-[0-9a-f]{7,40})/')) {
            $inUse += $match.Groups[1].Value
        }
    }
    if (-not $inUse) { return }
    foreach ($folder in [IO.Directory]::GetDirectories($PayloadRoot)) {
        $name = [IO.Path]::GetFileName($folder)
        if ($name -cnotmatch '^UsbRoot-[0-9a-f]{7,40}$' -or $inUse -ccontains $name) { continue }
        [IO.Directory]::Delete($folder, $true)
        Write-Output "Removed old boot files $name"
    }
}
$payloadRoot = $espRoot + 'EFI\UniXNU\Payloads'
if ([IO.Directory]::Exists($payloadRoot)) {
    Remove-UnusedDeployment $payloadRoot @(($espRoot + 'EFI\UniXNU\unixnu.toml'), ($installed + '\previous-unixnu.toml'))
}
$null = [IO.Directory]::CreateDirectory($installed)
foreach ($name in $files) {
    $from = Join-Path $source $name
    $to = $installed + '\' + $name
    [IO.File]::Copy($from, $to, $true)
    $verify = [IO.File]::OpenRead($to)
    try { $copied = (Get-FileHash -InputStream $verify).Hash } finally { $verify.Dispose() }
    if ($copied -ne $manifest.sha256.PSObject.Properties["esp/EFI/UniXNU/Payloads/$name"].Value) {
        throw "External EFI readback mismatch for $name."
    }
    Write-Output "Verified $name"
}

$menu = $espRoot + 'EFI\UniXNU\unixnu.toml'
$backup = $installed + '\previous-unixnu.toml'
$next = $espRoot + 'EFI\UniXNU\unixnu.' + $Revision + '.toml.new'
if (-not [IO.File]::Exists($backup)) { [IO.File]::Copy($menu, $backup) }
[IO.File]::WriteAllText($next, $config, (New-Object Text.UTF8Encoding($false)))
if ([IO.File]::ReadAllText($next) -cne $config) { throw 'External EFI menu staging readback failed.' }

if (-not [UniXnuYoga.ExternalMedia]::MoveFileEx($next, $menu, 0x9)) {
    throw (New-Object ComponentModel.Win32Exception([Runtime.InteropServices.Marshal]::GetLastWin32Error()))
}
if ([IO.File]::ReadAllText($menu) -cne $config) { throw 'External EFI menu readback failed.' }
Write-Output "Verified activated boot entry $Revision on USB disk $($disk.Number), root LBA $lba for $sectors sectors."
Write-Output "Verified kernel-boot-log.bin at external USB LBA $logLba."
