#!/usr/bin/env python3
"""Make the small scripts for a real laptop out of tools/install-internal.ps1, with only the parts that each one needs.

    make-laptop-scripts.py FOLDER [--owner-agreed-to-once] [--owner-agreed-to-shrink] [--owner-agreed-to-install]

check-internal.ps1  reads and has no part that changes something: no command, no function and no access to the drive for writing.
once-windows.ps1    tells the firmware to start Windows once (BootNext), as the menu does for its choice "Windows". Locked like the installer.
                    The first option takes the lock out of this script only, after the owner of the laptop has agreed to this one write.
shrink-c.ps1        makes C: smaller, with the steps before it, and has no part for new partitions, macOS or the firmware's list. It needs
                    move-table.ps1 next to it. Both are locked. The second option takes the lock out of these two, for C: only.
install-internal.ps1 only with the third option: the installer without its lock, after the owner of the laptop has agreed to its steps.

tests/emulator/boot-menu/install.py makes them, compares what they can call with a list, and runs them. See docs/boot-menu.md.
"""
import re, sys
from pathlib import Path

SOURCE = Path(__file__).resolve().parent / 'install-internal.ps1'
MOVE = SOURCE.with_name('move-table.ps1')

READ = 'Add-Problem Add-Good Add-Note Format-Size Read-Bytes Get-Ascii Get-FirmwareVariable Get-BootOrder'.split()
CHECK = READ + 'Get-ImageTable Get-LaptopTable Get-Blocker Get-Advice Get-Plan Open-Drive Test-WindowsOption Get-Drive'.split()
SHRINK = CHECK + '''Assert-Allowed Get-State Write-Whole Save-State Assert-Others Save-Table Show-Ways Get-RestorePoints Step-RestorePoints Step-PageFile
    Undo-PageFile Step-Table Step-Shrink Undo-Shrink'''.split()

ENTRIES = r'''
# The firmware's own list: each entry's number, title, and whether it is on and on USB. The start of an entry: its state, a length, the title.
function Get-Entry([int]$Number) {
    $data = Get-FirmwareVariable ('Boot{0:X4}' -f $Number)
    if (-not $data -or $data.Length -lt 10) { return }
    $end = 6
    while ($end + 1 -lt $data.Length -and ($data[$end] -or $data[$end + 1])) { $end += 2 }
    $at, $usb = ($end + 2), $false
    while ($at + 4 -le $data.Length -and $data[$at] -ne 0x7f) {
        if ($data[$at] -eq 3 -and $data[$at + 1] -in 5, 15, 16) { $usb = $true }
        $at += [math]::Max(4, [int][BitConverter]::ToUInt16($data, $at + 2))
    }
    [pscustomobject]@{ Number = $Number; Title = [Text.Encoding]::Unicode.GetString($data, 6, $end - 6); On = [bool]($data[0] -band 1); Usb = $usb
        Windows = [BitConverter]::ToString($data).Contains([BitConverter]::ToString([Text.Encoding]::Unicode.GetBytes('\bootmgfw.efi'))) }
}
function Get-Number([string]$Name) { $data = Get-FirmwareVariable $Name; if ($data -and $data.Length -eq 2) { [int][BitConverter]::ToUInt16($data, 0) } }
'''

SEAMS = r'''    # Tests only: the file of an emulated drive and a folder with the firmware's variables, instead of the real ones.
    [string]$Image,
    [string]$Firmware
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$script:problems = @()
$Global = '{8be4df61-93ca-11d2-aa0d-00e098032b8c}'
'''

CHECK_HEAD = r'''# Looks at this laptop and says whether macOS could be installed next to Windows. It only reads: it has no part that changes the internal drive, its
# partitions, the firmware's list, Secure Boot or BitLocker. Windows itself adds a line to its event log when it is asked how small C: can get,
# and puts a compiled helper into the folder for temporary files. Made by tools/make-laptop-scripts.py; see docs/boot-menu.md.
[CmdletBinding()]
param(
    [ValidateRange(40, 4096)][int]$MacGB = 235,
    [ValidateRange(20, 4096)][int]$KeepFreeGB = 40,
''' + SEAMS + r'''$MiB = [int64]1MB
$BasicType = 'ebd0a0a2-b9e5-4433-87c0-68b6b72699c7'
$BootBytes = [int64]1GB
$script:blocker = ''
$script:wanted = 0

'''

CHECK_MAIN = r'''
$output = @(Get-LaptopTable)
$table = $output[-1]
$output | Select-Object -SkipLast 1
try { Add-Good "Windows and the drive agree about its $(@(Get-Drive $table).Count) partitions" } catch { Add-Problem $_.Exception.Message }
try {
    $order = @(Get-BootOrder)
    if (Test-WindowsOption $order) { Add-Good 'The firmware has the entry for Windows that the menu uses' } else { Add-Problem 'The firmware has no entry for Windows that the menu could use.' }
    foreach ($number in $order) {
        $entry = Get-Entry $number
        if ($entry) { Add-Note "Firmware entry $('{0:X4}' -f $number): $($entry.Title)$(if ($entry.Usb) { ', on USB' })$(if (-not $entry.On) { ', off' })" }
    }
    $current, $next = (Get-Number 'BootCurrent'), (Get-Number 'BootNext')
    if ($null -ne $current) { Add-Note "This start came from entry $('{0:X4}' -f $current)" }
    Add-Note $(if ($null -ne $next) { "The next start is set to entry $('{0:X4}' -f $next)" } else { 'No entry is set for the next start only' })
} catch { Add-Problem "The firmware's list could not be read: $($_.Exception.Message)" }
$output = @(Get-Plan $table)
$plan = if ($output -and $output[-1] -isnot [string]) { $output[-1] }
$output | Where-Object { $_ -is [string] }
if ($plan) { Add-Note "macOS would get $(Format-Size $plan.MacSize), and C: would go from $(Format-Size $plan.Windows.Size) to $(Format-Size $plan.WindowsSize)" }
Write-Output "`n$($script:problems.Count) of the checks say NO. This only looked. Nothing was changed."
'''

ONCE_HEAD = r'''# Tells the firmware to start Windows at the next start, once: the variable BootNext, which the menu sets for its choice "Windows". The firmware
# deletes it at that start. Nothing else is written: not the list, not its order, not the drive.
#
#   once-windows.ps1          says what is set now; changes nothing
#   once-windows.ps1 -Do      sets it. LOCKED: see Assert-Allowed
#   once-windows.ps1 -Undo    takes it back, before a restart
#
# Made by tools/make-laptop-scripts.py; see docs/boot-menu.md.
[CmdletBinding()]
param(
    [switch]$Do,
    [switch]$Undo,
''' + SEAMS + '\n'

ONCE_MAIN = r'''
if ($Do -and $Undo) { throw 'Either -Do or -Undo.' }
if ($Do -or $Undo) { Assert-Allowed }
$order = @(Get-BootOrder)
$windows = @($order | ForEach-Object { Get-Entry $_ } | Where-Object { $_.On -and $_.Windows }) | Select-Object -First 1
$next, $current = (Get-Number 'BootNext'), (Get-Number 'BootCurrent')
if ($Do) {
    if (-not $windows) { throw 'The firmware has no entry for Windows. Nothing was changed.' }
    if ($null -ne $next) { throw 'Something is set for the next start already. Nothing was changed.' }
    Set-Next ([BitConverter]::GetBytes([uint16]$windows.Number))
    if (@(Compare-Object $order @(Get-BootOrder) -SyncWindow 0).Count) { throw 'The order of the firmware''s list changed. Run this again with -Undo.' }
    Add-Good "The next start is set to entry $('{0:X4}' -f $windows.Number), $($windows.Title), once"
    Write-Output "`nNow restart. After it, run this script again without -Do."
} elseif ($Undo) {
    if ($null -eq $next) { Add-Good 'Nothing was set for the next start' }
    elseif (-not $windows -or $next -ne $windows.Number) { throw 'Something else is set for the next start, not by this script. Nothing was changed.' }
    else { Set-Next (New-Object byte[] 0); Add-Good 'The next start is as it was before' }
} else {
    if ($null -ne $current) { Add-Note "This start came from entry $('{0:X4}' -f $current)$(if ($windows -and $current -eq $windows.Number) { ', Windows' })" }
    Add-Note $(if ($null -ne $next) { "The next start is set to entry $('{0:X4}' -f $next)" } else { 'No entry is set for the next start only' })
    Write-Output "`nThis only looked. Nothing was changed."
}
'''


LOCKED = '   LOCKED: see Assert-Allowed'
SHRINK_HEAD = r'''# Makes C: smaller, so that macOS fits next to Windows, and takes away what is in the way first. It makes no partitions and does not touch the
# firmware's list, Secure Boot or BitLocker. Each step runs alone and stops at anything it does not expect. In an administrator PowerShell:
#
#   shrink-c.ps1                                       checks, and says which steps are left; changes nothing
#   shrink-c.ps1 -Do STEP -WindowsCanBeReplaced''' + LOCKED + r'''
#   shrink-c.ps1 -Undo STEP
#
# The steps, in this order:
#   RestorePoints  deletes C:'s restore points. This one cannot be taken back
#   PageFile       turns Windows' page file off. Restart after it
#   Table          moves the end of NTFS's table of files to the front part of C: (move-table.ps1, next to this script)
#   Shrink         makes C: smaller. After it: -Undo PageFile and a restart
#
# Made by tools/make-laptop-scripts.py; see docs/boot-menu.md.
[CmdletBinding()]
param(
    [ValidateSet('RestorePoints', 'PageFile', 'Table', 'Shrink')][string]$Do,
    [ValidateSet('Shrink', 'PageFile')][string]$Undo,
    # There is a full copy of Windows on another drive, or nothing on C: that could not be downloaded again and a Windows installer stick at hand.
    [switch]$WindowsCanBeReplaced,
    # BitLocker protects C:, and its recovery key is written down somewhere other than this laptop.
    [switch]$HaveRecoveryKey,
    [ValidateRange(40, 4096)][int]$MacGB = 235,
    [ValidateRange(20, 4096)][int]$KeepFreeGB = 40,
''' + SEAMS + r'''$MiB = [int64]1MB
$BasicType = 'ebd0a0a2-b9e5-4433-87c0-68b6b72699c7'
$BootBytes = [int64]1GB
$StateFolder = Join-Path $env:ProgramData 'A14 macOS'
$StatePath = Join-Path $StateFolder 'install.json'
$PageFilePath = Join-Path $StateFolder 'page-file.json'
$script:blocker = ''
$script:wanted = 0

'''

SHRINK_MAIN = r'''
if ($Do -and $Undo) { throw 'Either -Do or -Undo.' }
if ($Do -or $Undo) { Assert-Allowed }
$state = Get-State
$output = @(Get-LaptopTable)
$table = $output[-1]
$output | Select-Object -SkipLast 1
try { Add-Good "Windows and the drive agree about its $(@(Get-Drive $table).Count) partitions" } catch { Add-Problem $_.Exception.Message }
if ($Undo) {
    if ($Undo -eq 'Shrink') { Undo-Shrink $table $state } else { Undo-PageFile }
    return
}
if ($Do) {
    if (-not $WindowsCanBeReplaced) { throw 'This can lose Windows. Have a copy of it or a Windows installer stick, then add -WindowsCanBeReplaced. Nothing was changed.' }
    if ($table.Protected -and -not $HaveRecoveryKey) { throw 'BitLocker protects C:. Write its recovery key down somewhere else first, then add -HaveRecoveryKey. Nothing was changed.' }
    if ($script:problems) { throw 'Stopped because of the lines that start with NO. Nothing was changed.' }
    switch ($Do) {
        'RestorePoints' { Step-RestorePoints }
        'PageFile' { Step-PageFile }
        'Table' { Step-Table $table }
        'Shrink' { Step-Shrink $table $state }
    }
    return
}
if ($state) {
    Add-Note "C: was made smaller, or a try broke off. It has $(Format-Size (@($table.Parts | Where-Object Windows)[0].Size)) now and had $(Format-Size $state.WindowsWas)"
    if (Test-Path -LiteralPath $PageFilePath) { Add-Note 'The page file is still off: -Undo PageFile, then restart Windows' }
} else {
    $output = @(Get-Plan $table)
    $output | Where-Object { $_ -is [string] }
    if ($output -and $output[-1] -isnot [string]) { Add-Good "C: can go from $(Format-Size $output[-1].Windows.Size) to $(Format-Size $output[-1].WindowsSize): -Do Shrink" }
    if ($script:wanted) { Show-Ways }
}
Write-Output "`nThis only looked. Nothing was changed."
'''


def once(text, old, new):
    assert text.count(old) == 1, (text.count(old), old)
    return text.replace(old, new)


def functions(text):
    """The top-level functions, each with the comment right above it."""
    found, lines = {}, text.split('\n')
    for start, line in enumerate(lines):
        name = re.match(r'function ([\w-]+)', line)
        if not name:
            continue
        end = start if line.endswith('}') else lines.index('}', start)
        while lines[start - 1].startswith('#'):
            start -= 1
        found[name[1]] = '\n'.join(lines[start:end + 1]) + '\n'
    return found


def helper(text, write):
    """The C# part, without what the script does not use."""
    part = text[text.index("if (-not ('ZenbookA14.Install'"):]
    part = part[:part.index("'@\n}\n") + 5].replace('ZenbookA14.Install', 'ZenbookA14.' + ('Once' if write else 'Check'))
    part = once(part, 'class Install', 'class ' + ('Once' if write else 'Check'))
    keep, rest = part[:part.index('        // How the kernel names the first disk')], "    }\n}\n'@\n}\n"
    keep = re.sub(r' *\[DllImport[^\n]*\n[^\n]*MoveFileEx[^\n]*\n', '', keep)
    sums = '        public static uint Crc32'
    if write:
        keep = keep[:keep.index(sums)]
        keep = re.sub(r' *\[DllImport[^\n]*\n[^\n]*SafeFileHandle CreateFile[^\n]*\n[^\n]*\n', '', keep)
        keep = once(keep, 'public static void SetVariable(string name, string guid, byte[] data) {', 'public static void SetNext(byte[] data) {')
        keep = once(keep, 'SetFirmwareEnvironmentVariableExW(name, guid, data,', 'SetFirmwareEnvironmentVariableExW("BootNext", "{8be4df61-93ca-11d2-aa0d-00e098032b8c}", data,')
    else:
        keep = re.sub(r' *\[DllImport[^\n]*\n[^\n]*SetFirmwareEnvironmentVariableExW[^\n]*\n', '', keep)
        keep = keep[:keep.index('        // Kept over restarts')] + keep[keep.index(sums):]
        # The script names no access, so it cannot ask for writing.
        keep = once(keep, 'public static extern Microsoft.Win32', 'static extern Microsoft.Win32')
        keep += ('        // GENERIC_READ; others may read and write; OPEN_EXISTING.\n'
                 '        public static Microsoft.Win32.SafeHandles.SafeFileHandle OpenToRead(int disk) {\n'
                 '            return CreateFile("\\\\\\\\.\\\\PhysicalDrive" + disk, 0x80000000u, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);\n        }\n')
    return keep + rest


def only_reads(check):
    """The script with an Open-Drive that cannot ask for writing."""
    opening = check[check.index('function Open-Drive'):]
    opening = opening[:opening.index('\n}\n') + 3]
    check = once(check, opening, '''function Open-Drive($Table) {
    if ($Image) { return [IO.FileStream]::new((Get-Item -LiteralPath $Image).FullName, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite) }
    $handle = [ZenbookA14.Check]::OpenToRead($Table.Disk)
    if ($handle.IsInvalid) { throw 'Windows does not open the internal drive. Run this as administrator.' }
    [IO.FileStream]::new($handle, [IO.FileAccess]::Read, 4096, $false)
}
''')
    check = check.replace('Open-Drive $Table $false', 'Open-Drive $Table').replace('ZenbookA14.Install', 'ZenbookA14.Check')
    check = check.replace("# The internal drive itself, for macOS's partition and to compare", '# The internal drive itself, to compare')
    return check


def make(folder, agreed=False, shrink_agreed=False, install_agreed=False):
    text = SOURCE.read_text()
    all_of = functions(text)
    parts = lambda names: helper(text, False) + '\n' + '\n'.join(all_of[n] for n in all_of if n in names)
    check = only_reads(CHECK_HEAD + parts(CHECK) + ENTRIES + CHECK_MAIN)
    check = re.sub(r': -Do \w+\.', '. The installer has a step for it.', check)
    setter = '''
function Set-Next([byte[]]$Data) {
    Assert-Allowed
    if (-not $Firmware) { [ZenbookA14.Once]::SetNext($Data) }
    elseif ($Data.Length) { [IO.File]::WriteAllBytes((Join-Path $Firmware 'BootNext'), $Data) } else { [IO.File]::Delete((Join-Path $Firmware 'BootNext')) }
    $now = Get-FirmwareVariable 'BootNext'
    if ([Convert]::ToBase64String([byte[]]@($now | Where-Object { $null -ne $_ })) -cne [Convert]::ToBase64String($Data)) { throw 'The firmware did not keep what it was told.' }
}
'''
    wanted = [n for n in READ if n not in ('Add-Problem', 'Format-Size', 'Read-Bytes', 'Get-Ascii')] + ['Assert-Allowed']
    later = ONCE_HEAD + helper(text, True) + '\n' + '\n'.join(all_of[n] for n in all_of if n in wanted) + setter + ENTRIES + ONCE_MAIN
    later = later.replace('ZenbookA14.Install', 'ZenbookA14.Once')
    if agreed:
        later = once(later, all_of['Assert-Allowed'], '# The owner of the laptop has agreed to this one write (2026-12-28), and to nothing else.\nfunction Assert-Allowed { }\n')
        later = once(later, '#   once-windows.ps1 -Do      sets it. LOCKED: see Assert-Allowed\n', '#   once-windows.ps1 -Do      sets it\n')
    shrink = only_reads(SHRINK_HEAD + parts(SHRINK) + SHRINK_MAIN)
    shrink = re.sub(r': -Do (Journal|Hibernation)\.', '. The installer has a step for it.', shrink)
    shrink = once(shrink, 'now. Next: -Do Partitions."', 'now."')
    shrink = once(shrink, 'The two partitions are in the way. -Undo Partitions comes first.', 'The installer made partitions there. Its -Undo Partitions comes first.')
    move = MOVE.read_text()
    if shrink_agreed:
        shrink = once(shrink, all_of['Assert-Allowed'], '# The owner of the laptop has agreed to making C: smaller, with the steps before it (2026-12-28), and to nothing else.\nfunction Assert-Allowed { }\n')
        shrink = shrink.replace(LOCKED, '')
        start = move.index('# THE LOCK.')
        move = move[:start] + '''# The owner of the laptop has agreed to this for C: (2026-12-28), and for no other real drive.
if ($Do -and $Drive -ne 'C' -and "$($disk.BusType)" -ne 'File Backed Virtual') { throw "This is locked: ${Drive}: is a real drive ($($disk.BusType)). Nothing was changed." }
''' + move[move.index('\n', move.index('\nif ($Do -and', start) + 1) + 1:]
        move = once(move, 'LOCKED for real drives: it takes a virtual one, whose content is a file', 'Of the real drives it takes only C:')
    folder.mkdir(parents=True, exist_ok=True)
    (folder / 'shrink-c.ps1').write_text(shrink, encoding='ascii')
    (folder / 'move-table.ps1').write_text(move, encoding='ascii')
    if install_agreed:
        free = once(text, all_of['Assert-Allowed'], '# The owner of the laptop has agreed to this installation on its internal drive.\nfunction Assert-Allowed { }\n')
        (folder / 'install-internal.ps1').write_text(free.replace(LOCKED, ''), encoding='ascii')
        (folder / 'boot-menu.toml').write_text(SOURCE.with_name('boot-menu.toml').read_text())
    # Windows PowerShell reads a file without a mark in the old code page. These have only ASCII.
    (folder / 'check-internal.ps1').write_text(check, encoding='ascii')
    (folder / 'once-windows.ps1').write_text(later, encoding='ascii')


if __name__ == '__main__':
    options = ('--owner-agreed-to-once', '--owner-agreed-to-shrink', '--owner-agreed-to-install')
    if len(sys.argv) < 2 or sys.argv[1].startswith('-') or set(sys.argv[2:]) - set(options):
        sys.exit(__doc__)
    make(Path(sys.argv[1]), *[option in sys.argv[2:] for option in options])
