# Runs tools/install-internal.ps1 with stand-ins for Windows' commands. They work on the file of an emulated drive, with sgdisk, so that the script
# and its stand-ins do not share an idea of what a partition table is. See install.py.
#
#   fake-windows.ps1 SCRIPT RUNS.json     each run: Image, Folder, Laptop (what differs), Break (a command that fails), Arguments
param([string]$Script, [string]$Runs)
$ErrorActionPreference = 'Stop'

function global:Read-Fake {
    foreach ($line in (sgdisk -p $fake.Image)) {
        if ($line -notmatch '^\s+(\d+)\s+(\d+)\s+(\d+)\s') { continue }
        $number, $first, $last = [int]$Matches[1], [int64]$Matches[2], [int64]$Matches[3]
        $info = (sgdisk -i $number $fake.Image) -join "`n"
        $id = [regex]::Match($info, 'unique GUID: (\S+)').Groups[1].Value
        [pscustomobject]@{ DiskNumber = 0; PartitionNumber = $number; GptType = '{' + [regex]::Match($info, 'GUID code: (\S+)').Groups[1].Value + '}'; Guid = "{$id}"
            Offset = [uint64]($first * 512); Size = [uint64](($last - $first + 1) * 512); Type = [regex]::Match($info, "Partition name: '(.*)'").Groups[1].Value
            AccessPaths = @(if (Test-Path "$($fake.Folder)/volume-$id") { "$($fake.Folder)/volume-$id/" }) }
    }
}
# A command that Windows does not finish: before it did anything, or right after.
function global:Invoke-Fake([string]$Command, [scriptblock]$Work) {
    $fake.Calls += $Command
    $here = $fake.Break -and $fake.Break.Command -eq $Command -and @($fake.Calls | Where-Object { $_ -eq $Command }).Count -eq $fake.Break.Call
    if ($here -and $fake.Break.When -eq 'before') { throw 'BROKE OFF' }
    & $Work
    if ($here) { throw 'BROKE OFF' }
}
function global:Invoke-Sgdisk { $said = sgdisk -a 1 @args $fake.Image 2>&1; if ($LASTEXITCODE) { throw "sgdisk: $said" } }

# Restore points and the settings of the page file last over runs, as files.
function global:Read-Setting([string]$Name, $Default) {
    $path = "$($fake.Folder)/windows-$Name.json"
    if (Test-Path $path) { Get-Content -Raw $path | ConvertFrom-Json } else { $Default }
}
function global:Write-Setting([string]$Name, $Value) { ConvertTo-Json -InputObject @($Value) | Set-Content "$($fake.Folder)/windows-$Name.json" }
function global:Get-CimInstance([string]$Class) {
    switch ($Class) {
        'Win32_Battery' { [pscustomobject]@{ BatteryStatus = $fake.Laptop.Battery } }
        'Win32_ShadowCopy' { Read-Setting 'points' $fake.Laptop.Points | ForEach-Object { [pscustomobject]@{ VolumeName = $_ } } }
        'Win32_PageFileSetting' { Read-Setting 'files' $fake.Laptop.PageFiles | Where-Object { $_ } }
        'Win32_PageFileUsage' { if ($fake.Laptop.PagesInUse) { [pscustomobject]@{ Name = 'c:\pagefile.sys' } } }
        default { [pscustomobject]@{ Model = $fake.Laptop.Model; AutomaticManagedPagefile = Read-Setting 'automatic' $fake.Laptop.Automatic } }
    }
}
function global:Set-CimInstance([Parameter(ValueFromPipeline = $true)]$Object, [hashtable]$Property) {
    process { Invoke-Fake 'Set-CimInstance' { Write-Setting 'automatic' $Property.AutomaticManagedPagefile } }
}
function global:Remove-CimInstance([Parameter(ValueFromPipeline = $true)]$Object) {
    process { Invoke-Fake 'Remove-CimInstance' { Write-Setting 'files' @(Get-CimInstance Win32_PageFileSetting | Where-Object Name -ne $Object.Name) } }
}
function global:New-CimInstance($ClassName, [hashtable]$Property) {
    Invoke-Fake 'New-CimInstance' { Write-Setting 'files' @(@(Get-CimInstance Win32_PageFileSetting) + [pscustomobject]$Property) }
}
function global:vssadmin.exe {
    $given = $args
    Invoke-Fake 'vssadmin' { Write-Setting 'points' @(Get-CimInstance Win32_ShadowCopy | Where-Object VolumeName -ne 'C' | ForEach-Object VolumeName); "vssadmin $given" }
}
function global:Get-Partition($DriveLetter, $DiskNumber) { if ($DriveLetter) { Read-Fake | Where-Object Type -eq 'C' } else { Read-Fake } }
function global:Get-Disk { [pscustomobject]@{ Number = 0; BusType = $fake.Laptop.Bus; PartitionStyle = $fake.Laptop.Style; IsBoot = $true; HealthStatus = $fake.Laptop.Health
    IsReadOnly = $false; IsOffline = $false; FriendlyName = 'Simulated drive'; LogicalSectorSize = $fake.Laptop.Block; Size = [uint64](Get-Item $fake.Image).Length } }
function global:Get-Volume { $c = [uint64](Get-Partition -DriveLetter C).Size
    [pscustomobject]@{ UniqueId = 'C'; FileSystem = $fake.Laptop.Fs; Size = $c; SizeRemaining = [uint64]($c - $fake.Laptop.Used) } }
function global:Get-PartitionSupportedSize { [pscustomobject]@{ SizeMin = [uint64]$fake.Laptop.Smallest; SizeMax = [uint64]0 } }
function global:Get-BitLockerVolume { [pscustomobject]@{ VolumeStatus = $fake.Laptop.Lock; ProtectionStatus = $fake.Laptop.Protection } }
function global:Confirm-SecureBootUEFI { if ($null -eq $fake.Laptop.Secure) { throw 'not supported' }; $fake.Laptop.Secure }
function global:Get-WinEvent { if ($fake.Laptop.Blocker) { [pscustomobject]@{ Message = "Eine Analyse.`r`n - Die letzte Datei: $($fake.Laptop.Blocker)`r`n - Cluster: 0x6abfccf`r`n" } } }

function global:Resize-Partition($DriveLetter, [uint64]$Size) {
    Invoke-Fake 'Resize-Partition' {
        $c = Get-Partition -DriveLetter C
        if ($Size -lt $fake.Laptop.Smallest -or $Size % 512) { throw 'Not enough available capacity' }
        $first, $n = [int64]($c.Offset / 512), $c.PartitionNumber
        $next = Read-Fake | Where-Object { $_.Offset -gt $c.Offset } | Sort-Object Offset | Select-Object -First 1
        if ($next.Offset -lt $c.Offset + $Size) { throw 'Size Not Supported' }
        Invoke-Sgdisk -d $n -n "${n}:${first}:$($first + $Size / 512 - 1)" -t "${n}:$($c.GptType.Trim('{}'))" -u "${n}:$($c.Guid.Trim('{}'))" -c "${n}:C"
    }
}
function global:New-Partition($DiskNumber, [uint64]$Offset, [uint64]$Size, $GptType) {
    Invoke-Fake 'New-Partition' {
        if (Read-Fake | Where-Object { $_.Offset -lt $Offset + $Size -and $Offset -lt $_.Offset + $_.Size }) { throw 'Not enough available capacity' }
        Invoke-Sgdisk -n "0:$($Offset / 512):$(($Offset + $Size) / 512 - 1)" -t "0:$($GptType.Trim('{}'))"
        Read-Fake | Where-Object Offset -eq $Offset
    }
}
function global:Remove-Partition($DiskNumber, $PartitionNumber, [switch]$Confirm) { Invoke-Fake 'Remove-Partition' { Invoke-Sgdisk -d $PartitionNumber } }
function global:Format-Volume([Parameter(ValueFromPipeline = $true)]$Partition, $FileSystem, $NewFileSystemLabel, [switch]$Confirm) {
    process {
        Invoke-Fake 'Format-Volume' {
            if ($Partition.GptType -ne '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}') { throw 'Only "A14 boot" gets formatted' }
            $folder = "$($fake.Folder)/volume-$($Partition.Guid.Trim('{}'))"
            if (Test-Path $folder) { Remove-Item -Recurse $folder }
            $null = New-Item -ItemType Directory $folder
        }
    }
}
function global:fsutil.exe { $given = $args; Invoke-Fake 'fsutil' { $global:LASTEXITCODE = 0; "fsutil $given" } }
function global:powercfg.exe { $given = $args; Invoke-Fake 'powercfg' { $global:LASTEXITCODE = 0; "powercfg $given" } }

$all = foreach ($run in (Get-Content -Raw $Runs | ConvertFrom-Json)) {
    $laptop = @{ Model = 'ASUS Zenbook A14 UX3407QA_UX3407QA'; Bus = 'NVMe'; Style = 'GPT'; Health = 'Healthy'; Fs = 'NTFS'; Block = 512; Lock = 'FullyEncrypted'
        Protection = 'Off'; Secure = $false; Battery = 2; Smallest = 190GB; Used = 180GB; Blocker = ''; Points = @(); PageFiles = @(); Automatic = $true; PagesInUse = $false }
    if ($run.Laptop) { foreach ($p in $run.Laptop.PSObject.Properties) { $laptop[$p.Name] = $p.Value } }
    $global:fake = @{ Image = $run.Image; Folder = $run.Folder; Laptop = $laptop; Break = $run.Break; Calls = @() }
    $env:ProgramData = $run.Folder
    $arguments = @{}
    foreach ($p in $run.Arguments.PSObject.Properties) { $arguments[$p.Name] = $p.Value }
    # The output up to an error counts too.
    $said = New-Object Collections.ArrayList
    $failed = $false
    try { & $Script @arguments | ForEach-Object { $null = $said.Add("$_") } } catch { $failed = $true; $null = $said.Add("THROWN $_") }
    [pscustomobject]@{ Said = $said -join "`n"; Failed = $failed; Calls = $fake.Calls -join ' ' }
}
ConvertTo-Json -Depth 4 @($all)
