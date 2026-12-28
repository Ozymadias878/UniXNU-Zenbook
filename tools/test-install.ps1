# Runs the installer (install-internal.ps1) in Windows without touching a real drive or the firmware. It makes a virtual drive, whose content is a
# file in this folder, with partitions like the laptop's, and lets the installer do all its steps there with small made-up files: smaller C:, new
# partitions, files, menu, update, and everything back. The firmware's variables are files in a folder. The virtual drive is removed at the end.
#
#   test-install.ps1      in an administrator PowerShell, on the charger; needs 6 GB free and takes some minutes
#
# tests/emulator/boot-menu/install.py --pack FOLDER makes the folder with everything it needs.
[CmdletBinding()]
param()
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$installer = Join-Path $PSScriptRoot 'install-internal.ps1'
# These two are looked up from inside the installer too, which has variables of its own: their names must not be there.
$testVhd = Join-Path $PSScriptRoot 'install-test.vhdx'
$work = Join-Path $PSScriptRoot 'install-test-work'
if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Run this as administrator.' }
foreach ($path in $testVhd, $work) { if (Test-Path -LiteralPath $path) { throw "$path is there already, from a run that broke off. Eject its drive in the Explorer, delete it, and try again." } }
# Loaded first: a module that loads later would take the names back that are taken over below.
Import-Module Storage
if ((Storage\Get-Volume -DriveLetter $testVhd[0]).SizeRemaining -lt 6GB) { throw 'There has to be 6 GB free.' }
$EspType = '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}'
$MacType = '{41313443-4d41-434f-8053-556e69584e55}'
$Page = 4096
$testLetter = ''

function Get-TestDisk {
    # Nothing here may touch another drive: it has to be the one that is this file.
    $file = Get-DiskImage -ImagePath $testVhd
    $disk = $file | Storage\Get-Disk
    if (-not $disk -or @($disk).Count -ne 1 -or "$($disk.BusType)" -ne 'File Backed Virtual' -or $file.Number -ne $disk.Number -or $disk.IsBoot -or $disk.IsSystem) { throw 'The virtual drive was not found.' }
    $disk
}
function Assert-TestDisk($Number) { if ($null -eq $Number -or $Number -ne (Get-TestDisk).Number) { throw "STOPPED: something asked for drive $Number, which is not the virtual one." } }
function Get-Lines($Number) { @(Storage\Get-Partition -DiskNumber $Number | Sort-Object Offset | ForEach-Object { "$($_.Guid) $($_.GptType) $($_.Offset) $($_.Size)" }) }
function Get-Real { $real = Storage\Get-Partition -DriveLetter $env:SystemDrive[0]; @(Get-Lines $real.DiskNumber) -join "`n" }
function Get-Sha([byte[]]$Bytes, [int]$From = 0) { $sha = [Security.Cryptography.SHA256]::Create(); try { [BitConverter]::ToString($sha.ComputeHash($Bytes, $From, $Bytes.Length - $From)) } finally { $sha.Dispose() } }

# The virtual drive itself.
function Open-Test([bool]$Write) {
    $number = (Get-TestDisk).Number
    $handle = [ZenbookA14.Install]::CreateFile("\\.\PhysicalDrive$number", $(if ($Write) { [uint32]3221225472 } else { [uint32]2147483648 }), 3, [IntPtr]::Zero, 3, [uint32]2147483648, [IntPtr]::Zero)
    if ($handle.IsInvalid) { throw 'Windows does not open the virtual drive.' }
    [IO.FileStream]::new($handle, $(if ($Write) { [IO.FileAccess]::ReadWrite } else { [IO.FileAccess]::Read }), $Page, $false)
}
function Read-Test([int64]$At, [int]$Count) {
    $stream = Open-Test $false
    try {
        $bytes = New-Object byte[] $Count
        $null = $stream.Seek($At, [IO.SeekOrigin]::Begin)
        $done = 0
        while ($done -lt $Count) { $got = $stream.Read($bytes, $done, $Count - $done); if ($got -le 0) { throw "Short read at $At." }; $done += $got }
        , $bytes
    } finally { $stream.Dispose() }
}
function Write-Test([int64]$At, [byte[]]$Bytes) {
    $stream = Open-Test $true
    try { $null = $stream.Seek($At, [IO.SeekOrigin]::Begin); $stream.Write($Bytes, 0, $Bytes.Length); $stream.Flush($true) } finally { $stream.Dispose() }
}
function Mount-Test {
    $null = Mount-DiskImage -ImagePath $testVhd
    $script:testLetter = "$((Storage\Get-Partition -DiskNumber (Get-TestDisk).Number | Where-Object DriveLetter | Select-Object -First 1).DriveLetter)"
    if ($testLetter -notmatch '^[D-Z]$') { throw 'The virtual drive got no letter.' }
}

# What the installer calls. "C:" is the virtual drive's Windows partition here, and a change to any other drive stops.
function global:Get-Partition($DriveLetter, $DiskNumber) {
    if ($DriveLetter) { if ("$DriveLetter" -ne 'C') { throw 'STOPPED: another letter.' }; Storage\Get-Partition -DriveLetter $testLetter }
    else { Assert-TestDisk $DiskNumber; Storage\Get-Partition -DiskNumber $DiskNumber }
}
function global:Get-Disk($Number) {
    Assert-TestDisk $Number
    $disk = Storage\Get-Disk -Number $Number
    [pscustomobject]@{ Number = $disk.Number; BusType = 'NVMe'; PartitionStyle = "$($disk.PartitionStyle)"; IsBoot = $true; HealthStatus = "$($disk.HealthStatus)"; IsReadOnly = $disk.IsReadOnly
        IsOffline = $disk.IsOffline; FriendlyName = 'the virtual drive'; LogicalSectorSize = $disk.LogicalSectorSize; Size = $disk.Size }
}
function global:Get-Volume($DriveLetter) { Storage\Get-Volume -DriveLetter $testLetter }
function global:Get-PartitionSupportedSize($DriveLetter) { Storage\Get-PartitionSupportedSize -DriveLetter $testLetter }
function global:Get-BitLockerVolume($MountPoint) { [pscustomobject]@{ VolumeStatus = 'FullyDecrypted'; ProtectionStatus = 'Off' } }
function global:Resize-Partition($DriveLetter, [uint64]$Size) {
    if ("$DriveLetter" -ne 'C') { throw 'STOPPED: another letter.' }
    Assert-TestDisk (Storage\Get-Partition -DriveLetter $testLetter).DiskNumber
    Storage\Resize-Partition -DriveLetter $testLetter -Size $Size
}
function global:New-Partition($DiskNumber, [uint64]$Offset, [uint64]$Size, $GptType) { Assert-TestDisk $DiskNumber; Storage\New-Partition -DiskNumber $DiskNumber -Offset $Offset -Size $Size -GptType $GptType }
function global:Remove-Partition($DiskNumber, $PartitionNumber, [switch]$Confirm) { Assert-TestDisk $DiskNumber; Storage\Remove-Partition -DiskNumber $DiskNumber -PartitionNumber $PartitionNumber -Confirm:$false }
function global:Format-Volume([Parameter(ValueFromPipeline = $true)]$Partition, $FileSystem, $NewFileSystemLabel, [switch]$Confirm) {
    process { Assert-TestDisk $Partition.DiskNumber; $Partition | Storage\Format-Volume -FileSystem $FileSystem -NewFileSystemLabel $NewFileSystemLabel -Confirm:$false }
}

function Invoke-Installer([string]$Title, [hashtable]$Arguments) {
    Write-Output "`n--- $Title"
    $clock = [Diagnostics.Stopwatch]::StartNew()
    & $installer -MacGB 40 -Firmware (Join-Path $work 'firmware') @Arguments
    Write-Output "ok    $Title, $([math]::Round($clock.Elapsed.TotalSeconds, 1)) s"
}
# Does Set-Partition, which the installer does not use, still give a partition the ID of another one when the numbers do not follow the places on
# the drive? Only a note. The partitions go again.
function Test-SetPartition {
    $number = (Get-TestDisk).Number
    try {
        $made = @(foreach ($size in 64MB, 32MB) { Storage\New-Partition -DiskNumber $number -Size $size -GptType $MacType })
        Storage\Remove-Partition -DiskNumber $number -PartitionNumber $made[0].PartitionNumber -Confirm:$false
        $new = @(foreach ($place in 0, 32MB) { Storage\New-Partition -DiskNumber $number -Offset ($made[0].Offset + $place) -Size 32MB -GptType $MacType })
        Write-Output 'note  Before Set-Partition:'; Storage\Get-Partition -DiskNumber $number | ForEach-Object { "      $($_.PartitionNumber) $($_.Guid) at $($_.Offset)" }
        Storage\Set-Partition -DiskNumber $number -PartitionNumber $new[0].PartitionNumber -GptType $EspType
        Write-Output "note  After it, for partition $($new[0].PartitionNumber):"; Storage\Get-Partition -DiskNumber $number | ForEach-Object { "      $($_.PartitionNumber) $($_.Guid) at $($_.Offset)" }
    } catch { Write-Output "note  Set-Partition: $($_.Exception.Message)" }
}
function Get-Variables { @(Get-ChildItem -LiteralPath (Join-Path $work 'firmware') | Sort-Object Name | ForEach-Object { "$($_.Name)=$([BitConverter]::ToString([IO.File]::ReadAllBytes($_.FullName)))" }) -join "`n" }
# Everything that is not the installer's: the partitions around, a file on C:, and what is in the partitions without a file system.
function Test-Others([string]$When) {
    $now = Get-Lines (Get-TestDisk).Number
    $missing = @($others | Where-Object { $now -cnotcontains $_ })
    if ($missing) { throw "${When}: a partition changed: $($missing -join '; ')" }
    foreach ($place in $noise.Keys) { if ((Get-Sha (Read-Test $place 1MB)) -ne $noise[$place]) { throw "${When}: the content at byte $place changed." } }
    if ((Get-FileHash -LiteralPath "${testLetter}:\file.bin").Hash -ne $fileHash) { throw "${When}: the file on C: changed." }
    if ((Get-Real) -cne $realBefore) { throw "${When}: the REAL drive's partitions changed." }
    Write-Output "ok    ${When}: all other partitions, a file on C: and the real drive's partitions are as before"
}
function Test-Mac([string]$When) {
    $mac = Storage\Get-Partition -DiskNumber (Get-TestDisk).Number | Where-Object { "$($_.GptType)" -eq $MacType }
    if (@($mac).Count -ne 1) { throw "${When}: macOS's partition was not found." }
    $head = Read-Test $mac.Offset $Page
    if ([Text.Encoding]::ASCII.GetString($head, 0, 8) -cne 'A14MACOS') { throw "${When}: macOS's partition has no header." }
    foreach ($pair in @('root', 'root-windows.img', 0), @('store', 'mac-data.bin', 1)) {
        $want = [IO.File]::ReadAllBytes((Join-Path $PSScriptRoot "media\$($pair[1])"))
        for ($i = 0; $i -lt [BitConverter]::ToInt32($head, 48); $i++) {
            if ([Text.Encoding]::ASCII.GetString($head, 64 + 32 * $i, 8).TrimEnd([char]0) -cne $pair[0]) { continue }
            $have = Read-Test ($mac.Offset + [BitConverter]::ToInt64($head, 72 + 32 * $i) * $Page) $want.Length
            # The store's first page says where it is, so it differs.
            $skip = $pair[2] * $Page
            if ((Get-Sha $have $skip) -ne (Get-Sha $want $skip)) { throw "${When}: $($pair[1]) is not on the drive as it should be." }
            $pair[0] = 'done'
        }
        if ($pair[0] -ne 'done') { throw "${When}: macOS's partition has no area for $($pair[1])." }
    }
    Write-Output "ok    ${When}: macOS's system and saved files are on the drive, byte for byte"
}

$programData = $env:ProgramData
$orders = Join-Path $env:TEMP 'a14-install-test.txt'
$passed = $false
try {
    $realBefore = Get-Real
    $null = New-Item -ItemType Directory -Path $work, (Join-Path $work 'data')
    Copy-Item -Recurse -LiteralPath (Join-Path $PSScriptRoot 'firmware') -Destination (Join-Path $work 'firmware')
    # Where the installer writes down what it did. The real one is not touched.
    $env:ProgramData = Join-Path $work 'data'
    $variables = Get-Variables

    Set-Content -LiteralPath $orders -Encoding Ascii -Value "create vdisk file=`"$testVhd`" maximum=122880 type=expandable"
    $said = & diskpart.exe /s $orders
    if (-not (Test-Path -LiteralPath $testVhd)) { $said; throw 'Windows made no virtual drive.' }
    $null = Mount-DiskImage -ImagePath $testVhd -NoDriveLetter
    $disk = Get-TestDisk
    if ($disk.PartitionStyle -ne 'RAW' -or $disk.Size -ne 120GB) { throw 'The virtual drive is not empty.' }
    $null = Initialize-Disk -Number $disk.Number -PartitionStyle GPT
    $number = (Get-TestDisk).Number
    $first = Storage\New-Partition -DiskNumber $number -Size 80MB -GptType '{97745aba-135a-44c3-9adc-05616173c24c}'
    $null = Storage\New-Partition -DiskNumber $number -Size 260MB -GptType $EspType
    $windows = Storage\New-Partition -DiskNumber $number -Size 112GB
    $last = Storage\New-Partition -DiskNumber $number -Size 1257MB -GptType '{de94bba4-06d1-4d40-a16a-bfd50179d6ac}'
    $null = $windows | Storage\Format-Volume -FileSystem NTFS -NewFileSystemLabel 'install test' -Confirm:$false
    $null = Dismount-DiskImage -ImagePath $testVhd
    Mount-Test
    # A letter can also go to another partition.
    $windows = Storage\Get-Partition -DiskNumber (Get-TestDisk).Number | Where-Object Size -eq 112GB
    if ("$($windows.DriveLetter)" -notmatch '^[D-Z]$') { $windows | Add-PartitionAccessPath -AssignDriveLetter; $windows = Storage\Get-Partition -DiskNumber (Get-TestDisk).Number | Where-Object Size -eq 112GB }
    $testLetter = "$($windows.DriveLetter)"
    if ($testLetter -notmatch '^[D-Z]$') { throw 'The virtual drive got no letter.' }
    Write-Output "ok    A virtual drive with partitions like the laptop's; its Windows partition is ${testLetter}:"
    $bytes = New-Object byte[] (16MB)
    (New-Object Random 14).NextBytes($bytes)
    [IO.File]::WriteAllBytes("${testLetter}:\file.bin", $bytes)
    $fileHash = (Get-FileHash -LiteralPath "${testLetter}:\file.bin").Hash

    # The first look changes nothing. It also loads the part that opens the drive.
    Invoke-Installer 'Only look' @{ Media = "$PSScriptRoot\media"; Bundle = "$PSScriptRoot\bundle-1"; Menu = "$PSScriptRoot\menu.efi" }
    $noise = @{}
    foreach ($place in $first.Offset, ($first.Offset + $first.Size - 1MB), $last.Offset, ($last.Offset + $last.Size - 1MB)) {
        $some = New-Object byte[] (1MB)
        (New-Object Random ([int]($place / 1MB))).NextBytes($some)
        Write-Test $place $some
        $noise[[int64]$place] = Get-Sha $some
    }
    $all = Get-Lines (Get-TestDisk).Number
    $others = @($all | Where-Object { $_ -notlike "$($windows.Guid) *" })
    Test-Others 'Before the first step'
    # Does Windows guard a partition that it uses? The same bytes go back to where they are.
    $same = Read-Test ($windows.Offset + 1GB) $Page
    try { Write-Test ($windows.Offset + 1GB) $same; Write-Output 'note  Windows does NOT stop a direct write into a partition that it uses' }
    catch { Write-Output "note  Windows stops a direct write into a partition that it uses: $($_.Exception.Message)" }

    $do = @{ WindowsCanBeReplaced = $true }
    $files = @{ Media = "$PSScriptRoot\media"; Bundle = "$PSScriptRoot\bundle-1"; Menu = "$PSScriptRoot\menu.efi"; KeepMacFiles = $true }
    Invoke-Installer 'Shrink' ($do + @{ Do = 'Shrink' })
    Test-Others 'After Shrink'
    Invoke-Installer 'Partitions' ($do + @{ Do = 'Partitions' })
    Test-Others 'After Partitions'
    Invoke-Installer 'Files' ($do + $files + @{ Do = 'Files' })
    Test-Mac 'After Files'
    Test-Others 'After Files'
    $null = Dismount-DiskImage -ImagePath $testVhd
    Mount-Test
    $testLetter = "$((Storage\Get-Partition -DiskNumber (Get-TestDisk).Number | Where-Object { "$($_.Guid)" -eq "$($windows.Guid)" }).DriveLetter)"
    if ($testLetter -notmatch '^[D-Z]$') { throw 'The virtual drive got no letter back.' }
    Test-Mac 'After the drive was taken out and put back'
    Test-Others 'After the drive was taken out and put back'
    Invoke-Installer 'TryMenu' ($do + @{ Do = 'TryMenu' })
    Invoke-Installer 'SaveFiles' ($do + @{ Do = 'SaveFiles' })
    Invoke-Installer 'MenuFirst' ($do + @{ Do = 'MenuFirst' })
    Invoke-Installer 'Update' @{ Do = 'Update'; Bundle = "$PSScriptRoot\bundle-2" }
    Test-Mac 'After Update'
    Invoke-Installer 'Undo Update' @{ Undo = 'Update' }
    Test-Others 'After an update and back'
    Invoke-Installer 'Undo All' @{ Undo = 'All'; EraseMacData = $true }
    Test-Others 'After everything was taken back'
    if ((@(Get-Lines (Get-TestDisk).Number) -join "`n") -cne ($all -join "`n")) { throw 'The partitions are not all as at the start.' }
    if ((Get-Variables) -cne $variables) { throw 'The variables are not all as at the start.' }
    for ($try = 1; $try -le 3; $try++) { $said = & chkdsk.exe "${testLetter}:"; if ($LASTEXITCODE -eq 0) { break }; Start-Sleep -Seconds 5 }
    if ($LASTEXITCODE -ne 0) { $said | Select-Object -Last 12; throw "chkdsk says $LASTEXITCODE." }
    Test-SetPartition
    Write-Output "`nPASS  Every step of the installer works in Windows on a virtual drive, and everything can be taken back."
    $passed = $true
} catch {
    Write-Output "`nFAIL  $($_.Exception.GetType().Name): $($_.Exception.Message)"
    Write-Output "      $($_.InvocationInfo.ScriptName) line $($_.InvocationInfo.ScriptLineNumber): $("$($_.InvocationInfo.Line)".Trim())"
    # What helps to find the reason, for reading only.
    try {
        foreach ($part in Storage\Get-Partition -DiskNumber (Get-TestDisk).Number) {
            Write-Output "      $($part.PartitionNumber) $($part.Guid) $($part.GptType) at $($part.Offset), $($part.Size) bytes, letter '$($part.DriveLetter)', paths: $($part.AccessPaths -join ' ')"
            foreach ($path in $part.AccessPaths) { try { Write-Output "        $path has $(@([IO.Directory]::GetFileSystemEntries($path)).Count) entries" } catch { Write-Output "        ${path}: $($_.Exception.Message)" } }
        }
        Write-Output "      PowerShell $($PSVersionTable.PSVersion), .NET $([Environment]::Version), Windows $([Environment]::OSVersion.Version)"
    } catch { Write-Output "      $($_.Exception.Message)" }
} finally {
    $env:ProgramData = $programData
    foreach ($name in 'Get-Partition', 'Get-Disk', 'Get-Volume', 'Get-PartitionSupportedSize', 'Get-BitLockerVolume', 'Resize-Partition', 'New-Partition', 'Remove-Partition', 'Format-Volume') { Remove-Item -Path "Function:\global:$name" -ErrorAction SilentlyContinue }
    if (Test-Path -LiteralPath $orders) { [IO.File]::Delete($orders) }
    if (Test-Path -LiteralPath $testVhd) {
        try { $null = Dismount-DiskImage -ImagePath $testVhd } catch { }
        try { [IO.File]::Delete($testVhd); Write-Output 'The virtual drive is removed.' } catch { Write-Output "The virtual drive's file could not be removed: $testVhd" }
    }
    if (Test-Path -LiteralPath $work) { Remove-Item -Recurse -Force -LiteralPath $work }
}
if ((Get-Real) -ceq $realBefore) { Write-Output "The real drive's partitions are as before." } else { Write-Output 'WARNING: the partitions of the real drive are not as before.' }
