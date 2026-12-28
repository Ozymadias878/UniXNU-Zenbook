# Says which of Windows' own files lie in the part of C: that macOS would get. Windows names only one such file at a time, the last one, when it
# is asked how small C: can get. This reads the list of all files (the MFT) from C: itself. It only reads and changes nothing. Names are shown for
# Windows' own files only; all others are counted.
#
#   look-at-c.ps1 [-LimitGB 240]      in an administrator PowerShell
[CmdletBinding()]
param(
    # What C: would be left with.
    [double]$LimitGB = 240,
    # Tests only: the file of an NTFS volume instead of C:.
    [string]$Image
)
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
namespace ZenbookA14 {
    using System;
    using System.Collections.Generic;
    using System.IO;
    using System.Runtime.InteropServices;
    public class Item { public long Record; public long Parent = -1; public string Name = ""; public string Stream = ""; public long End; public long Above; public long Size; public int Pieces; }
    public class LookAtC {
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern Microsoft.Win32.SafeHandles.SafeFileHandle CreateFile(string name, uint access, uint sharing, IntPtr security, uint disposition,
            uint flags, IntPtr template);
        Stream volume;
        public long Cluster, RecordSize, Limit, Records, Unread;
        public List<long[]> Table = new List<long[]>();
        public Dictionary<long, string> Names = new Dictionary<long, string>();
        public Dictionary<long, long> Parents = new Dictionary<long, long>();
        public Dictionary<string, Item> Items = new Dictionary<string, Item>();

        public LookAtC(string image, long limit) {
            if (!String.IsNullOrEmpty(image)) volume = new FileStream(image, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
            else {
                // GENERIC_READ; others may read, write and delete; OPEN_EXISTING.
                var handle = CreateFile("\\\\.\\C:", 0x80000000u, 7, IntPtr.Zero, 3, 0, IntPtr.Zero);
                if (handle.IsInvalid) throw new System.ComponentModel.Win32Exception();
                volume = new FileStream(handle, FileAccess.Read, 4096, false);
            }
            byte[] boot = Read(0, 4096);
            if (System.Text.Encoding.ASCII.GetString(boot, 3, 4) != "NTFS") throw new InvalidDataException("This is not an NTFS volume.");
            int sector = BitConverter.ToUInt16(boot, 11), per = boot[13];
            Cluster = (long)sector * (per > 128 ? 1 << (256 - per) : per);
            sbyte size = (sbyte)boot[64];
            RecordSize = size < 0 ? 1L << -size : size * Cluster;
            Limit = limit;
            // The table's own record says where the table is. When the table is in many pieces, further records say so, and those lie in the pieces known by then.
            byte[] own = Read(BitConverter.ToInt64(boot, 48) * Cluster, (int)Math.Max(RecordSize, 4096));
            if (!Repair(own, 0)) throw new InvalidDataException("The table of files could not be read.");
            AddTable(own, 0);
            byte[] list = AttributeList(own);
            var seen = new HashSet<long>();
            for (int at = 0; list != null && at + 26 <= list.Length; ) {
                int length = BitConverter.ToUInt16(list, at + 4);
                if (length < 26) break;
                long record = BitConverter.ToInt64(list, at + 16) & 0xFFFFFFFFFFFF;
                if (BitConverter.ToInt32(list, at) == 0x80 && record != 0 && seen.Add(record)) {
                    byte[] more = ReadRecord(record);
                    if (more != null) AddTable(more, 0);
                }
                at += length;
            }
        }
        byte[] Read(long at, int count) {
            byte[] data = new byte[count];
            volume.Seek(at, SeekOrigin.Begin);
            for (int done = 0; done < count; ) {
                int got = volume.Read(data, done, count - done);
                if (got <= 0) throw new EndOfStreamException();
                done += got;
            }
            return data;
        }
        // The last two bytes of each sector are kept in the record's head.
        bool Repair(byte[] data, int at) {
            if (data[at] != 'F' || data[at + 1] != 'I' || data[at + 2] != 'L' || data[at + 3] != 'E') return false;
            int from = BitConverter.ToUInt16(data, at + 4), count = BitConverter.ToUInt16(data, at + 6);
            if (from + 2 * count > RecordSize) return false;
            for (int i = 1; i < count && i * 512 <= RecordSize; i++) {
                int end = at + i * 512 - 2;
                if (data[end] != data[at + from] || data[end + 1] != data[at + from + 1]) return false;
                data[end] = data[at + from + 2 * i];
                data[end + 1] = data[at + from + 2 * i + 1];
            }
            return true;
        }
        byte[] ReadRecord(long record) {
            long at = record * RecordSize, first = at / Cluster;
            foreach (long[] run in Table)
                if (first >= run[0] && first < run[0] + run[2]) {
                    long place = (run[1] + first - run[0]) * Cluster + at % Cluster, start = place - place % 4096;
                    byte[] data = Read(start, (int)Math.Max(4096, RecordSize)), one = new byte[RecordSize];
                    Array.Copy(data, (int)(place - start), one, 0, (int)RecordSize);
                    return Repair(one, 0) ? one : null;
                }
            return null;
        }
        // Each run: first cluster within the file, first cluster on the volume (-1: a hole), count.
        static List<long[]> Runs(byte[] data, int at) {
            var runs = new List<long[]>();
            long file = BitConverter.ToInt64(data, at + 16), place = 0;
            int p = at + BitConverter.ToUInt16(data, at + 32), end = at + BitConverter.ToInt32(data, at + 4);
            while (p < end && data[p] != 0) {
                int a = data[p] & 15, b = data[p] >> 4;
                p++;
                if (a == 0 || a > 8 || b > 8 || p + a + b > end) break;
                long count = 0, move = 0;
                for (int i = 0; i < a; i++) count |= (long)data[p + i] << (8 * i);
                for (int i = 0; i < b; i++) move |= (long)data[p + a + i] << (8 * i);
                if (b > 0 && b < 8 && (data[p + a + b - 1] & 0x80) != 0) move -= 1L << (8 * b);
                p += a + b;
                place += move;
                runs.Add(new long[] { file, b == 0 ? -1 : place, count });
                file += count;
            }
            return runs;
        }
        IEnumerable<int> Attributes(byte[] data, int start) {
            int at = start + BitConverter.ToUInt16(data, start + 20), end = start + (int)RecordSize;
            while (at + 24 <= end && BitConverter.ToUInt32(data, at) != 0xFFFFFFFFu) {
                int length = BitConverter.ToInt32(data, at + 4);
                if (length < 24 || at + length > end) yield break;
                yield return at;
                at += length;
            }
        }
        void AddTable(byte[] data, int start) {
            foreach (int at in Attributes(data, start))
                if (BitConverter.ToInt32(data, at) == 0x80 && data[at + 9] == 0 && data[at + 8] != 0) Table.AddRange(Runs(data, at));
        }
        byte[] AttributeList(byte[] data) {
            foreach (int at in Attributes(data, 0)) {
                if (BitConverter.ToInt32(data, at) != 0x20) continue;
                if (data[at + 8] == 0) {
                    byte[] inside = new byte[BitConverter.ToInt32(data, at + 16)];
                    Array.Copy(data, at + BitConverter.ToUInt16(data, at + 20), inside, 0, inside.Length);
                    return inside;
                }
                var all = new List<byte>();
                foreach (long[] run in Runs(data, at)) all.AddRange(Read(run[1] * Cluster, (int)(run[2] * Cluster)));
                long size = BitConverter.ToInt64(data, at + 48);
                return all.GetRange(0, (int)Math.Min(size, all.Count)).ToArray();
            }
            return null;
        }
        public void Look() {
            const int Piece = 1 << 20;
            foreach (long[] run in Table)
                for (long done = 0; done < run[2] * Cluster; done += Piece) {
                    byte[] data = Read(run[1] * Cluster + done, (int)Math.Min(Piece, run[2] * Cluster - done));
                    for (int at = 0; at + RecordSize <= data.Length; at += (int)RecordSize) {
                        if (data[at] != 'F' && data[at] != 'B') continue;
                        if (!Repair(data, at)) { Unread++; continue; }
                        if ((BitConverter.ToUInt16(data, at + 22) & 1) != 0) One(data, at, (run[0] * Cluster + done + at) / RecordSize);
                    }
                }
        }
        void One(byte[] data, int start, long record) {
            Records++;
            // A further record of a file names its main one, with a count above the number: the table itself has number 0.
            long main = BitConverter.ToInt64(data, start + 32);
            if (main != 0) record = main & 0xFFFFFFFFFFFF;
            foreach (int at in Attributes(data, start)) {
                int kind = BitConverter.ToInt32(data, at);
                if (kind == 0x30 && data[at + 8] == 0) {
                    int name = at + BitConverter.ToUInt16(data, at + 20);
                    // The short DOS name is not the one to show.
                    if (data[name + 65] == 2 && Names.ContainsKey(record)) continue;
                    Names[record] = System.Text.Encoding.Unicode.GetString(data, name + 66, 2 * data[name + 64]);
                    Parents[record] = BitConverter.ToInt64(data, name) & 0xFFFFFFFFFFFF;
                }
                if (data[at + 8] == 0) continue;
                string stream = kind.ToString("X") + ":" + System.Text.Encoding.Unicode.GetString(data, at + BitConverter.ToUInt16(data, at + 10), 2 * data[at + 9]);
                Item item = null;
                foreach (long[] part in Runs(data, at)) {
                    if (part[1] < 0) continue;
                    if (item == null && !Items.TryGetValue(record + " " + stream, out item)) {
                        item = new Item();
                        item.Record = record;
                        item.Stream = stream;
                        Items[record + " " + stream] = item;
                    }
                    long end = (part[1] + part[2]) * Cluster;
                    item.End = Math.Max(item.End, end);
                    item.Size += part[2] * Cluster;
                    item.Above += Math.Max(0, Math.Min(part[2] * Cluster, end - Limit));
                    item.Pieces++;
                }
            }
        }
        public string PathOf(long record) {
            string path = "";
            for (int i = 0; i < 40 && record != 5; i++) {
                string name;
                if (!Names.TryGetValue(record, out name)) return "?" + path;
                path = "\\" + name + path;
                record = Parents[record];
            }
            return path == "" ? "\\" : path;
        }
        public void Close() { volume.Dispose(); }
    }
}
'@

$limit = [int64]($LimitGB * 1GB)
$look = New-Object ZenbookA14.LookAtC -ArgumentList $Image, $limit
try { $look.Look() } finally { $look.Close() }

$kinds = @{ '20' = 'list'; '80' = 'content'; 'A0' = 'folder'; 'B0' = 'map'; '100' = 'log' }
$own, $count, $bytes, $last = @(), 0, [int64]0, [int64]0
foreach ($item in $look.Items.Values) {
    $path = $look.PathOf($item.Record)
    # The first 24 records are NTFS itself. The rest of Windows' own: under $Extend, restore points, and the files for memory.
    $system = $item.Record -lt 24 -or $path -match '^\\(\$|System Volume Information\\|(pagefile|swapfile|hiberfil)\.sys$)'
    if ($system) {
        $kind, $name = $item.Stream -split ':', 2
        $shown = $path + $(if ($name) { ":$name" }) + ' (' + $(if ($kinds[$kind]) { $kinds[$kind] } else { $kind }) + ')'
        $own += [pscustomobject]@{ Path = $shown; End = $item.End; Above = $item.Above; Size = $item.Size; Pieces = $item.Pieces }
    } elseif ($item.Above) { $count++; $bytes += $item.Above; if ($item.End -gt $last) { $last = $item.End } }
}
Write-Output "C: would be left with $LimitGB GB. The list has $($look.Records) entries, $($look.Unread) could not be read."
Write-Output "`nWindows' own files, the last place first (in GB from the start of C:):"
$own | Where-Object { $_.Above -or $_.Path -match '^\\(\$(Mft|LogFile|Bitmap|Boot)|pagefile|swapfile|hiberfil)' } | Sort-Object End -Descending | ForEach-Object {
    '{0} ends at {1,7:N2}  {2,9:N1} MB of {3,9:N1} MB lie behind the limit, {4} pieces  {5}' -f $(if ($_.Above) { 'BEHIND' } else { 'before' }), ($_.End / 1GB), ($_.Above / 1MB), ($_.Size / 1MB), $_.Pieces, $_.Path
}
Write-Output ("`nAll other files: {0} parts with {1:N1} GB lie behind the limit, the last one ends at {2:N2} GB." -f $count, ($bytes / 1GB), ($last / 1GB))
Write-Output "`nThis only looked. Nothing was changed."
