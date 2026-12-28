# Moves the end of NTFS's table of files ($MFT) to the front part of a volume, so that Windows can make the volume smaller. It uses the function
# that Windows has for this, FSCTL_MOVE_FILE, whose documentation names $MFT::$DATA among the files it takes. Windows stays in charge: it copies
# the clusters, changes the volume's own records, and refuses a place that is not free.
#
#   move-table.ps1 -Drive X -LimitGB 240         says where the table is and what would move; changes nothing
#   move-table.ps1 -Drive X -LimitGB 240 -Do     moves it. LOCKED for real drives: it takes a virtual one, whose content is a file
#
# In an administrator PowerShell. test-move-table.ps1 tries it on a virtual drive.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][ValidatePattern('^[A-Za-z]$')][string]$Drive,
    [Parameter(Mandatory = $true)][double]$LimitGB,
    [switch]$Do
)
$ErrorActionPreference = 'Stop'

if (-not ('ZenbookA14.Table' -as [type])) {
    Add-Type -TypeDefinition @'
namespace ZenbookA14 {
    using System;
    using System.Collections.Generic;
    using System.ComponentModel;
    using System.Runtime.InteropServices;
    using Microsoft.Win32.SafeHandles;
    public class Table : IDisposable {
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern SafeFileHandle CreateFile(string name, uint access, uint sharing, IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool DeviceIoControl(SafeFileHandle device, uint code, byte[] input, int inputSize, byte[] output, int outputSize, out int returned, IntPtr overlapped);
        const uint GetVolumeBitmap = 0x9006F, GetRetrievalPointers = 0x90073, MoveFile = 0x90074;
        SafeFileHandle volume, file;
        public string Path;

        public Table(string drive, string name) {
            // GENERIC_READ. The move itself is asked for, not written by this program.
            volume = CreateFile("\\\\.\\" + drive + ":", 0x80000000u, 7, IntPtr.Zero, 3, 0, IntPtr.Zero);
            if (volume.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error(), "Windows does not open " + drive + ":. Run this as administrator.");
            int error = 0;
            foreach (string path in new string[] { drive + ":\\" + name + "::$DATA", drive + ":\\" + name, "\\\\?\\" + drive + ":\\" + name + "::$DATA" }) {
                // FILE_READ_ATTRIBUTES and SYNCHRONIZE; FILE_FLAG_BACKUP_SEMANTICS and FILE_FLAG_OPEN_REPARSE_POINT.
                file = CreateFile(path, 0x100080, 7, IntPtr.Zero, 3, 0x02200000, IntPtr.Zero);
                if (!file.IsInvalid) { Path = path; return; }
                error = Marshal.GetLastWin32Error();
            }
            volume.Dispose();
            throw new Win32Exception(error, "Windows does not open " + name + " (error " + error + ").");
        }
        public void Dispose() { file.Dispose(); volume.Dispose(); }

        // Each piece: first cluster within the file, first cluster on the volume, count. Holes are left out.
        public List<long[]> Pieces() {
            var pieces = new List<long[]>();
            byte[] answer = new byte[65536];
            long from = 0;
            for (;;) {
                int size;
                bool all = DeviceIoControl(file, GetRetrievalPointers, BitConverter.GetBytes(from), 8, answer, answer.Length, out size, IntPtr.Zero);
                int error = Marshal.GetLastWin32Error();
                if (!all && error == 38) return pieces;    // the end; also for a file without clusters
                if (!all && error != 234) throw new Win32Exception(error);
                int count = BitConverter.ToInt32(answer, 0);
                long start = BitConverter.ToInt64(answer, 8);
                for (int i = 0; i < count; i++) {
                    long next = BitConverter.ToInt64(answer, 16 + 16 * i), place = BitConverter.ToInt64(answer, 24 + 16 * i);
                    if (place >= 0) pieces.Add(new long[] { start, place, next - start });
                    start = next;
                }
                if (all) return pieces;
                if (count == 0) throw new InvalidOperationException("Windows gave no answer about the file's place.");
                from = start;
            }
        }
        // One bit for each cluster from the start of the volume: used or free.
        public byte[] Used(long clusters) {
            byte[] answer = new byte[16 + (clusters + 7) / 8], bits = new byte[(clusters + 7) / 8];
            int size;
            if (!DeviceIoControl(volume, GetVolumeBitmap, new byte[8], 8, answer, answer.Length, out size, IntPtr.Zero) && Marshal.GetLastWin32Error() != 234)
                throw new Win32Exception();
            if (BitConverter.ToInt64(answer, 0) != 0 || size < answer.Length) throw new InvalidOperationException("Windows gave too little of the volume's map.");
            Array.Copy(answer, 16, bits, 0, bits.Length);
            return bits;
        }
        public void Move(long[] move) {
            byte[] input = new byte[40];
            // MOVE_FILE_DATA: the file, the first cluster within it, the new place, how many. On 64-bit Windows it has 32 bytes.
            BitConverter.GetBytes(file.DangerousGetHandle().ToInt64()).CopyTo(input, 0);
            BitConverter.GetBytes(move[0]).CopyTo(input, 8);
            BitConverter.GetBytes(move[1]).CopyTo(input, 16);
            BitConverter.GetBytes((int)move[2]).CopyTo(input, 24);
            int size;
            if (!DeviceIoControl(volume, MoveFile, input, 32, null, 0, out size, IntPtr.Zero)) throw new Win32Exception();
        }
        // What has to move to be in front of the limit, and to where: the smallest free place that takes a piece whole, or else the largest ones.
        public static List<long[]> Plan(List<long[]> pieces, byte[] used, long limit) {
            var free = new List<long[]>();
            long start = -1;
            for (long i = 0; i <= limit; i++) {
                bool taken = i == limit || (used[i / 8] >> (int)(i % 8) & 1) != 0;
                if (!taken && start < 0) start = i;
                if (taken && start >= 0) { free.Add(new long[] { start, i - start }); start = -1; }
            }
            var moves = new List<long[]>();
            foreach (long[] piece in pieces) {
                long skip = Math.Max(0, limit - piece[1]), from = piece[0] + skip, left = piece[2] - skip;
                while (left > 0) {
                    long[] best = null;
                    foreach (long[] place in free) {
                        if (place[1] == 0) continue;
                        if (best == null) best = place;
                        else if (best[1] >= left ? place[1] >= left && place[1] < best[1] : place[1] > best[1]) best = place;
                    }
                    if (best == null) throw new InvalidOperationException("There is not enough free space in front of the limit.");
                    // 64 MB at most in one go.
                    long count = Math.Min(Math.Min(left, best[1]), 16384);
                    moves.Add(new long[] { from, best[0], count });
                    best[0] += count;
                    best[1] -= count;
                    from += count;
                    left -= count;
                }
            }
            return moves;
        }
    }
}
'@
}

$partition = Get-Partition -DriveLetter $Drive
$disk = Get-Disk -Number $partition.DiskNumber
$volume = Get-Volume -DriveLetter $Drive
if ($volume.FileSystem -ne 'NTFS') { throw "${Drive}: is not NTFS." }
$cluster = [int64]$volume.AllocationUnitSize
# THE LOCK. The owner of the laptop has not agreed to this on a real drive, so it only goes on for a drive that is a file.
if ($Do -and "$($disk.BusType)" -ne 'File Backed Virtual') { throw "This is locked: ${Drive}: is a real drive ($($disk.BusType)). Nothing was changed." }

$limit = [int64][math]::Floor($LimitGB * 1GB / $cluster)
if ($limit -lt 1 -or $limit * $cluster -ge $volume.Size) { throw "The limit has to be inside ${Drive}:, which has $([math]::Round($volume.Size / 1GB, 1)) GB." }
$table = New-Object ZenbookA14.Table -ArgumentList $Drive, '$MFT'
try {
    $show = {
        foreach ($piece in $table.Pieces()) {
            '{0}  {1,9:N1} MB from {2,8:N3} to {3,8:N3} GB' -f $(if ($piece[1] + $piece[2] -gt $limit) { 'BEHIND' } else { 'before' }), ($piece[2] * $cluster / 1MB),
                ($piece[1] * $cluster / 1GB), (($piece[1] + $piece[2]) * $cluster / 1GB)
        }
    }
    Write-Output "The table of files on ${Drive}:, opened as $($table.Path). The limit is $LimitGB GB."
    & $show
    $size = { $sum = [int64]0; foreach ($piece in $table.Pieces()) { $sum += $piece[2] }; $sum }
    $before = & $size
    # Windows may use a place between the look at the map and the move, and the table may grow. Then look again.
    for ($try = 1; ; $try++) {
        $moves = [ZenbookA14.Table]::Plan($table.Pieces(), $table.Used($limit), $limit)
        if (-not $Do -or -not $moves.Count) { break }
        if ($try -gt 5) { throw "$($moves.Count) pieces are still behind the limit. The volume is in order; the rest was not moved." }
        foreach ($move in $moves) {
            try { $table.Move($move) } catch { Write-Output "note  Windows refused $($move[2]) clusters at $($move[1]): $($_.Exception.Message)"; break }
        }
    }
    if ($Do) {
        if ((& $size) -lt $before) { throw 'The table is shorter than before.' }
        Write-Output 'After the move:'
        & $show
        Write-Output "`nok    The whole table lies in front of the limit"
    } else {
        $sum = 0; foreach ($move in $moves) { $sum += $move[2] }
        Write-Output "`n$($moves.Count) moves with $([math]::Round($sum * $cluster / 1MB, 1)) MB would bring all of it in front of the limit. This only looked. Nothing was changed."
    }
} finally { $table.Dispose() }
