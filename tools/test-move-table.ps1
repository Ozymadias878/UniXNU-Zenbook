# Tries move-table.ps1 in Windows without touching a real drive: it makes a virtual one, whose content is a file next to this script, puts the
# end of its table of files behind a limit, moves it, lets Windows make the volume smaller, and checks every file and the volume itself. The virtual
# drive is removed at the end. Last, it looks at C: with move-table.ps1, which changes nothing there.
#
#   test-move-table.ps1      in an administrator PowerShell; needs 4 GB free and takes some minutes
[CmdletBinding()]
param([double]$LimitForC = 240)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$mover = Join-Path $PSScriptRoot 'move-table.ps1'
$image = Join-Path $PSScriptRoot 'move-test.vhdx'
if (Test-Path -LiteralPath $image) { throw "$image is there already, from a run that broke off. Eject its drive in the Explorer, delete the file, and try again." }
if ((Get-Volume -DriveLetter $image[0]).SizeRemaining -lt 6GB) { throw 'There has to be 6 GB free.' }
$LimitGB = 2.0

if (-not ('ZenbookA14.Many' -as [type])) {
    Add-Type -TypeDefinition @'
namespace ZenbookA14 {
    using System.IO;
    public static class Many {
        // Takes space without writing it.
        public static bool Block(string path, long size) {
            try { using (var file = new FileStream(path, FileMode.CreateNew)) file.SetLength(size); return true; }
            catch (IOException) { File.Delete(path); return false; }
        }
        // Small files, whose content NTFS keeps in the table itself: the table grows by 1 KB for each.
        public static void Small(string folder, int count) {
            Directory.CreateDirectory(folder);
            for (int i = 0; i < count; i++) File.WriteAllText(Path.Combine(folder, "small " + i), "content of " + i);
        }
        public static int Good(string folder, int count) {
            int good = 0;
            for (int i = 0; i < count; i++) if (File.ReadAllText(Path.Combine(folder, "small " + i)) == "content of " + i) good++;
            return good;
        }
    }
}
'@
}

function Get-TestDisk {
    # Nothing here may touch another drive: it has to be the one that is this file.
    $file = Get-DiskImage -ImagePath $image
    $disk = $file | Get-Disk
    if (-not $disk -or @($disk).Count -ne 1 -or "$($disk.BusType)" -ne 'File Backed Virtual' -or $file.Number -ne $disk.Number -or $disk.IsBoot -or $disk.IsSystem) { throw 'The virtual drive was not found.' }
    $disk
}
function Test-Everything([string]$Letter, [string]$When) {
    $good = [ZenbookA14.Many]::Good("${Letter}:\many", 30000)
    if ($good -ne 30000) { throw "${When}: only $good of 30000 small files are right." }
    if ((Get-FileHash -LiteralPath "${Letter}:\big").Hash -ne $hash) { throw "${When}: the big file changed." }
    # Without a switch chkdsk only reads.
    # While the drive is in use it can see a change half done, so it gets a second try.
    for ($try = 1; $try -le 3; $try++) {
        $said = & chkdsk.exe "${Letter}:"
        if ($LASTEXITCODE -eq 0) { break }
        Start-Sleep -Seconds 5
    }
    if ($LASTEXITCODE -ne 0) { $said | Select-Object -Last 12; throw "${When}: chkdsk says $LASTEXITCODE." }
    Write-Output "ok    ${When}: 30000 small files and a big one are right, and chkdsk finds nothing"
}

$orders = Join-Path $env:TEMP 'a14-move-test.txt'
try {
    Set-Content -LiteralPath $orders -Encoding Ascii -Value "create vdisk file=`"$image`" maximum=3072 type=expandable"
    $said = & diskpart.exe /s $orders
    if (-not (Test-Path -LiteralPath $image)) { $said; throw 'Windows made no virtual drive.' }
    $null = Mount-DiskImage -ImagePath $image -NoDriveLetter
    $disk = Get-TestDisk
    if ($disk.PartitionStyle -ne 'RAW' -or $disk.Size -ne 3GB) { throw 'The virtual drive is not empty.' }
    $null = Initialize-Disk -Number $disk.Number -PartitionStyle GPT
    $disk = Get-TestDisk
    # The letter comes last, so that the Explorer does not offer to format the drive.
    $partition = New-Partition -DiskNumber $disk.Number -UseMaximumSize
    $null = $partition | Format-Volume -FileSystem NTFS -NewFileSystemLabel 'move test' -Confirm:$false
    $partition | Add-PartitionAccessPath -AssignDriveLetter
    $letter = "$((Get-Partition -DiskNumber (Get-TestDisk).Number | Where-Object DriveLetter).DriveLetter)"
    if ($letter -notmatch '^[D-Z]$') { throw 'The virtual drive got no letter.' }
    Write-Output "ok    A virtual drive with 3 GB is ${letter}:"

    # A file with content first, then blocks until the drive is full.
    $bytes = New-Object byte[] (64MB)
    (New-Object Random 14).NextBytes($bytes)
    [IO.File]::WriteAllBytes("${letter}:\big", $bytes)
    $hash = (Get-FileHash -LiteralPath "${letter}:\big").Hash
    $null = [IO.Directory]::CreateDirectory("${letter}:\blocks")
    $number = 0
    foreach ($size in 32MB, 4MB, 256KB) { while ([ZenbookA14.Many]::Block("${letter}:\blocks\$number", $size)) { $number++ } }
    # The type comes with the script. This call changes nothing.
    $null = & $mover -Drive $letter -LimitGB $LimitGB
    $cluster = (Get-Volume -DriveLetter $letter).AllocationUnitSize
    $places = foreach ($block in [IO.Directory]::GetFiles("${letter}:\blocks")) {
        $file = New-Object ZenbookA14.Table -ArgumentList $letter, ('blocks\' + [IO.Path]::GetFileName($block))
        try { [pscustomobject]@{ Path = $block; Start = [int64](($file.Pieces() | ForEach-Object { $_[1] } | Measure-Object -Minimum).Minimum) * $cluster } } finally { $file.Dispose() }
    }
    # Only the last part of the drive gets free, so the table can only grow there. Then the part in front of the limit gets free.
    $behind = @($places | Where-Object { $_.Start -ge 2.2GB })
    foreach ($place in $behind) { [IO.File]::Delete($place.Path) }
    [ZenbookA14.Many]::Small("${letter}:\many", 30000)
    foreach ($place in $places) { [IO.File]::Delete($place.Path) }
    Test-Everything $letter 'Before the move'
    $seen = @(& $mover -Drive $letter -LimitGB $LimitGB)
    if (-not ($seen -match '^BEHIND')) { $seen; throw 'The table did not get behind the limit, so this test shows nothing.' }

    & $mover -Drive $letter -LimitGB $LimitGB -Do
    Test-Everything $letter 'After the move'
    $least = (Get-PartitionSupportedSize -DriveLetter $letter).SizeMin
    Write-Output "note  Windows can make it $([math]::Round($least / 1GB, 2)) GB now"
    $null = Get-TestDisk
    Resize-Partition -DriveLetter $letter -Size 2176MB
    Test-Everything $letter 'After Windows made the volume smaller'
    $null = Dismount-DiskImage -ImagePath $image
    $null = Mount-DiskImage -ImagePath $image
    $letter = "$((Get-Partition -DiskNumber (Get-TestDisk).Number | Where-Object DriveLetter).DriveLetter)"
    Test-Everything $letter 'After the drive was taken out and put back'
    Write-Output "`nPASS  The table can be moved, and Windows then makes the volume smaller."
} catch {
    Write-Output "`nFAIL  $($_.Exception.Message) (line $($_.InvocationInfo.ScriptLineNumber))"
} finally {
    if (Test-Path -LiteralPath $orders) { [IO.File]::Delete($orders) }
    if (Test-Path -LiteralPath $image) {
        try { $null = Dismount-DiskImage -ImagePath $image } catch { }
        [IO.File]::Delete($image)
        Write-Output 'The virtual drive is removed.'
    }
}
Write-Output "`nC: as it is, for reading only:"
try { & $mover -Drive C -LimitGB $LimitForC } catch { Write-Output "NO    $($_.Exception.Message)" }
