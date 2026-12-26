<#
Make the Zenbook A14 USB drive on Windows. Run it in an administrator PowerShell, from the unpacked boot bundle.

    .\make-usb.ps1                       list the USB disks; changes nothing
    .\make-usb.ps1 -DiskNumber N         ERASE USB disk N, then write everything
    .\make-usb.ps1 -DiskNumber N -Update keep the disk and the macOS image, and install this bundle's boot files

What macOS saves stays on the drive with -Update. Add -EraseMacData to start over with a fresh macOS.
-UsbPort 1 boots from the USB-C port nearest you. The default, 0, is the one nearest the hinge.
It refuses any disk that is not USB, or that Windows runs from. An interrupted download resumes with -Update.
#>
param(
    [int]$DiskNumber = -1,
    [switch]$Update,
    [switch]$EraseMacData,
    [ValidateSet(0, 1)][int]$UsbPort = 0
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$espType = '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}'
$minimumBytes = 24GB

function Show-UsbDisks {
    $disks = @(Get-Disk | Where-Object BusType -eq 'USB')
    if (-not $disks) { Write-Output 'No USB disk is attached.'; return }
    $disks | Sort-Object Number |
        Format-Table Number, FriendlyName, @{ Name = 'GB'; Expression = { [math]::Round($_.Size / 1e9) } }, PartitionStyle -AutoSize |
        Out-String | Write-Output
    Write-Output 'Run this again with -DiskNumber N. That erases disk N.'
}

if ($DiskNumber -lt 0) { Show-UsbDisks; return }

$principal = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this in an administrator PowerShell.'
}
$bundle = $PSScriptRoot
foreach ($name in @('manifest.json', 'esp\EFI\BOOT\BOOTAA64.EFI', 'esp\EFI\UniXNU\unixnu.toml', 'usb-root.exe',
                    'write-usb-layout.ps1', 'deploy-usb.ps1')) {
    if (-not (Test-Path -LiteralPath (Join-Path $bundle $name))) { throw "This folder is incomplete: $name is missing." }
}

function Assert-UsbDisk {
    $disk = Get-Disk -Number $DiskNumber
    if ($disk.BusType -ne 'USB' -or $disk.IsBoot -or $disk.IsSystem) {
        throw "Disk $DiskNumber is not an external USB disk. Nothing was changed."
    }
    if ($disk.LogicalSectorSize -ne 512) { throw 'This drive uses 4096-byte sectors, which the boot files do not support.' }
    if ($disk.Size -lt $minimumBytes) { throw 'This drive is too small. Use one of 32 GB or more.' }
    $disk
}

$disk = Assert-UsbDisk
if (-not $Update) {
    Write-Output "Disk $DiskNumber is $($disk.FriendlyName), $([math]::Round($disk.Size / 1e9)) GB. These partitions will be ERASED:"
    Get-Partition -DiskNumber $DiskNumber -ErrorAction SilentlyContinue |
        Format-Table PartitionNumber, DriveLetter, Type, @{ Name = 'GB'; Expression = { [math]::Round($_.Size / 1e9, 1) } } -AutoSize |
        Out-String | Write-Output
    if ((Read-Host "Type ERASE $DiskNumber to continue") -cne "ERASE $DiskNumber") { throw 'Cancelled. Nothing was changed.' }
    # The disk number could have moved to another drive while the question was open.
    $again = Assert-UsbDisk
    if ($again.UniqueId -ne $disk.UniqueId -or $again.Size -ne $disk.Size) { throw 'The disk changed. Nothing was changed.' }

    if ($disk.PartitionStyle -ne 'RAW') { Clear-Disk -Number $DiskNumber -RemoveData -RemoveOEM -Confirm:$false }
    if ((Get-Disk -Number $DiskNumber).PartitionStyle -eq 'RAW') { Initialize-Disk -Number $DiskNumber -PartitionStyle GPT }
    elseif ((Get-Disk -Number $DiskNumber).PartitionStyle -ne 'GPT') { Set-Disk -Number $DiskNumber -PartitionStyle GPT }

    # Windows only formats an EFI partition reliably while it is still a plain data partition, so set its type last.
    $esp = New-Partition -DiskNumber $DiskNumber -Size 1GB
    $null = $esp | Format-Volume -FileSystem FAT32 -NewFileSystemLabel 'A14BOOT' -Confirm:$false
    $data = New-Partition -DiskNumber $DiskNumber -UseMaximumSize -AssignDriveLetter
    $null = $data | Format-Volume -FileSystem exFAT -NewFileSystemLabel 'A14DATA' -Confirm:$false
    Set-Partition -DiskNumber $DiskNumber -PartitionNumber $esp.PartitionNumber -GptType $espType
}

$parts = @(Get-Partition -DiskNumber $DiskNumber)
$espParts = @($parts | Where-Object GptType -eq $espType)
$dataParts = @($parts | Where-Object { [int][char]$_.DriveLetter -ne 0 -and (Get-Volume -Partition $_).FileSystem -eq 'exFAT' })
if ($espParts.Count -ne 1 -or $dataParts.Count -ne 1) {
    throw "Disk $DiskNumber does not have the layout this script makes. Run it without -Update to erase and set it up."
}
$espRoot = @($espParts[0].AccessPaths | Where-Object { $_ -like '\\?\Volume{*' })[0]
$letter = [string]$dataParts[0].DriveLetter
$media = "${letter}:\UniXNU\macos-27.3-26C5035r"
$image = Join-Path $media 'root-windows.img'

# The image goes on first, while the drive is empty, so that it stays in one piece.
$null = [IO.Directory]::CreateDirectory($media)
if (-not [IO.File]::Exists($image)) {
    & (Join-Path $bundle 'usb-root.exe') $image
    if ($LASTEXITCODE -ne 0) {
        throw "The macOS image is not finished. Run this again with -DiskNumber $DiskNumber -Update to resume."
    }
}

foreach ($name in @('EFI\BOOT\BOOTAA64.EFI', 'EFI\UniXNU\unixnu.toml')) {
    $from = Join-Path $bundle ('esp\' + $name)
    $to = $espRoot + $name
    $expected = (Get-Content -Raw -LiteralPath (Join-Path $bundle 'manifest.json') | ConvertFrom-Json).sha256.PSObject.Properties[
        'esp/' + $name.Replace('\', '/')].Value
    if ((Get-FileHash -LiteralPath $from).Hash -ne $expected) { throw "$name in this folder is damaged. Unpack the bundle again." }
    # deploy-usb.ps1 replaces the menu itself, and keeps the one it finds as a backup.
    if ($name -like '*unixnu.toml' -and [IO.File]::Exists($to)) { continue }
    $null = [IO.Directory]::CreateDirectory($to.Substring(0, $to.LastIndexOf('\')))
    [IO.File]::Copy($from, $to, $true)
}

& (Join-Path $bundle 'write-usb-layout.ps1') -DataDrive $letter
$revision = (Get-FileHash -LiteralPath (Join-Path $bundle 'manifest.json')).Hash.Substring(0, 12).ToLowerInvariant()
$espId = [Guid]([regex]::Match($espRoot, '\{([0-9a-fA-F-]+)\}').Groups[1].Value)
& (Join-Path $bundle 'deploy-usb.ps1') -Bundle $bundle -DataDrive $letter -EspId $espId -Revision $revision -UsbPort $UsbPort -EraseMacData:$EraseMacData
$port = @('nearest the hinge', 'nearest you')[$UsbPort]
Write-Output "The drive is ready. Eject it, and boot from the USB-C port $port."
