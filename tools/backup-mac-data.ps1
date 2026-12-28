<#
Copies what macOS saved on the USB drive (mac-data.bin, package/yoga-usb/YogaDataStore.h) to this computer, and puts such a copy back.
Run it as administrator while the USB drive is plugged into Windows: macOS writes to the drive directly, so this has to read it the same way.

  backup-mac-data.ps1 -Folder FOLDER [-Keep 10] [-MaxGB 40] [-Remember]     a new copy. Only what changed since the last one takes space
  backup-mac-data.ps1                                                       the same, with what -Remember saved
  backup-mac-data.ps1 -List                                                 the copies there are
  backup-mac-data.ps1 -Check                                                reads every copy again and compares it with its checksums
  backup-mac-data.ps1 -Restore NUMBER                                       puts a copy back on the drive (0: the newest)
  backup-mac-data.ps1 -Image FILE -Seed scratch-data.img [-Number N]        the copy as a disk image that any Mac opens

A copy is read again after it is written, and counts only when it is the same. Copies are removed only when -Keep (how many stay) or
-MaxGB (how much all of them may take) says so, the oldest first, and never the newest. Without both, all of them stay.
-KeepFreeGB (20) stops a copy that would leave less than that free on this computer.

-Restore first copies what is on the drive now. Then it writes the old state only to free blocks of mac-data.bin, reads it back, and
switches over with one last block, as macOS does when it saves. Until that block, the drive starts as before.
#>
param(
    [string]$Folder,
    [ValidateRange(0, 10000)][int]$Keep = 0,
    [ValidateRange(0, 100000)][double]$MaxGB = 0,
    [ValidateRange(0, 100000)][double]$KeepFreeGB = 20,
    [switch]$Remember,
    [switch]$List,
    [switch]$Check,
    [int]$Restore = -1,
    [string]$Image,
    [string]$Seed,
    [int]$Number = 0,
    # Put a copy back although the drive's own files cannot be copied first. What is damaged there is lost for good.
    [switch]$WithoutCopy,
    [switch]$Yes,
    # For the test on another computer: a file in place of the drive.
    [string]$Store,
    [string]$Device,
    [string]$Settings
)
$ErrorActionPreference = 'Stop'
if (-not $Settings) { $Settings = Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) 'A14MacBackup\settings.json' }
if (-not $Folder -and [IO.File]::Exists($Settings)) {
    $saved = [IO.File]::ReadAllText($Settings) | ConvertFrom-Json
    $Folder = $saved.Folder
    if (-not $PSBoundParameters.ContainsKey('Keep')) { $Keep = $saved.Keep }
    if (-not $PSBoundParameters.ContainsKey('MaxGB')) { $MaxGB = $saved.MaxGB }
    if (-not $PSBoundParameters.ContainsKey('KeepFreeGB')) { $KeepFreeGB = $saved.KeepFreeGB }
}
if (-not $Folder) { throw 'Say where the copies go: -Folder C:\Some\Folder. With -Remember this is needed once.' }
$Folder = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Folder)

if (-not ('A14.MacBackup' -as [type])) {
    $code = @'
using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Win32.SafeHandles;

namespace A14 {

public class Refused : Exception { public Refused(string why) : base(why) {} }

static class Sum {
    static readonly uint[][] table = Make();
    [ThreadStatic] static SHA256 sha;

    static uint[][] Make() {
        uint[][] t = new uint[8][];
        for (int k = 0; k < 8; ++k) t[k] = new uint[256];
        for (uint i = 0; i < 256; ++i) {
            uint c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) != 0 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            t[0][i] = c;
        }
        for (int i = 0; i < 256; ++i) for (int k = 1; k < 8; ++k) t[k][i] = t[0][t[k - 1][i] & 0xff] ^ (t[k - 1][i] >> 8);
        return t;
    }
    public static uint Crc(byte[] d, int count) {
        uint c = 0xffffffffu;
        int i = 0;
        for (; i + 8 <= count; i += 8) {
            c ^= (uint)(d[i] | d[i + 1] << 8 | d[i + 2] << 16 | d[i + 3] << 24);
            c = table[7][c & 0xff] ^ table[6][(c >> 8) & 0xff] ^ table[5][(c >> 16) & 0xff] ^ table[4][c >> 24] ^
                table[3][d[i + 4]] ^ table[2][d[i + 5]] ^ table[1][d[i + 6]] ^ table[0][d[i + 7]];
        }
        for (; i < count; ++i) c = table[0][(c ^ d[i]) & 0xff] ^ (c >> 8);
        return ~c;
    }
    public static byte[] Sha(byte[] d, int at, int count) {
        if (sha == null) sha = NewSha();
        return sha.ComputeHash(d, at, count);
    }
    public static SHA256 NewSha() {
        // Windows' own is several times faster than .NET Framework's.
        try { return (SHA256)CryptoConfig.CreateFromName("System.Security.Cryptography.SHA256CryptoServiceProvider") ?? SHA256.Create(); }
        catch (Exception) { return SHA256.Create(); }
    }
    public static bool Same(byte[] a, int at, byte[] b, int bt, int count) {
        for (int i = 0; i < count; ++i) if (a[at + i] != b[bt + i]) return false;
        return true;
    }
}

struct Id : IEquatable<Id> {
    public ulong A, B, C, D;
    public Id(byte[] b, int at) {
        A = BitConverter.ToUInt64(b, at); B = BitConverter.ToUInt64(b, at + 8);
        C = BitConverter.ToUInt64(b, at + 16); D = BitConverter.ToUInt64(b, at + 24);
    }
    public bool Equals(Id o) { return A == o.A && B == o.B && C == o.C && D == o.D; }
    public override bool Equals(object o) { return o is Id && Equals((Id)o); }
    public override int GetHashCode() { return (int)A; }
    public void Put(BinaryWriter w) { w.Write(A); w.Write(B); w.Write(C); w.Write(D); }
}

// ---- mac-data.bin ----

class Save {
    public uint Slot;
    public ulong Generation;
    public byte[] Seed = new byte[32];
    public uint[] RootBlock, RootCrc;
    public ulong Pages;
    public uint Crc;
    public uint[] Map;      // for each page: 0 the first disk's, 1 zeros, else its block
    public string Bad;      // the first thing that is wrong
}

class MacDrive : IDisposable {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint sharing, IntPtr security, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(SafeFileHandle device, uint code, IntPtr input, uint inputBytes, IntPtr output, uint outputBytes, out uint got, IntPtr overlapped);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool FlushFileBuffers(SafeFileHandle handle);

    public const int Page = 4096, First = 3, LeafPages = 1024, RootLeaves = 512, MaxRoots = 500, SuperCrc = 72 + MaxRoots * 8 + 4;
    Stream stream;
    readonly bool raw;
    readonly long start;
    public readonly uint Blocks;
    readonly object turn = new object();

    // device: \\.\D: (the volume) or a file. origin: where the volume starts on the disk that the first block counts from.
    public MacDrive(string device, string store, long origin, bool writing) {
        byte[] b = new byte[Page];
        using (FileStream file = new FileStream(store, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
            if (file.Read(b, 0, Page) != Page || Encoding.ASCII.GetString(b, 0, 8) != "YOGASTR1") throw new Refused("The first block of " + store + " is not as it should be.");
        ulong lba = BitConverter.ToUInt64(b, 8), count = BitConverter.ToUInt64(b, 16);
        start = checked((long)lba * 512 - origin);
        if (start < 0 || count <= First || count > uint.MaxValue) throw new Refused("The first block of " + store + " is not as it should be.");
        Blocks = (uint)count;
        raw = device.StartsWith("\\\\.\\");
        if (raw) {
            SafeFileHandle handle = CreateFileW(device, writing ? 0xc0000000u : 0x80000000u, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
            if (handle.IsInvalid) throw new Refused("Windows does not open " + device + ", error " + Marshal.GetLastWin32Error() + ".");
            if (writing) {
                // Windows lets nobody write below a mounted volume. The lock works only while no program has a file open there.
                bool locked = false;
                uint got;
                for (int i = 0; i < 20 && !locked; ++i) {
                    locked = DeviceIoControl(handle, 0x00090018, IntPtr.Zero, 0, IntPtr.Zero, 0, out got, IntPtr.Zero);     // FSCTL_LOCK_VOLUME
                    if (!locked) Thread.Sleep(500);
                }
                if (!locked) { handle.Dispose(); throw new Refused("A program has a file open on the USB drive. Close File Explorer windows and programs that use it, and try again."); }
                if (!DeviceIoControl(handle, 0x00090020, IntPtr.Zero, 0, IntPtr.Zero, 0, out got, IntPtr.Zero)) {                  // FSCTL_DISMOUNT_VOLUME
                    handle.Dispose();
                    throw new Refused("Windows does not let go of the USB drive.");
                }
            }
            stream = new FileStream(handle, writing ? FileAccess.ReadWrite : FileAccess.Read, Page);
        } else stream = new FileStream(device, FileMode.Open, writing ? FileAccess.ReadWrite : FileAccess.Read, FileShare.ReadWrite, Page);
        byte[] seen = new byte[Page];
        Read(0, seen, 0, 1);
        if (!Sum.Same(b, 0, seen, 0, 24)) { Dispose(); throw new Refused("The drive does not have mac-data.bin where its first block says."); }
    }
    public void Dispose() { if (stream != null) stream.Dispose(); stream = null; }

    public void Read(uint block, byte[] to, int at, int count) {
        if (block + (long)count > Blocks) throw new Refused("A block outside mac-data.bin was asked for.");
        lock (turn) {
            stream.Seek(start + (long)block * Page, SeekOrigin.Begin);
            for (int got = 0; got < count * Page;) {
                int n = stream.Read(to, at + got, count * Page - got);
                if (n <= 0) throw new IOException("The drive ends too early.");
                got += n;
            }
        }
    }
    public void Write(uint block, byte[] from, int count) {
        if (block < 1 || block + (long)count > Blocks) throw new Refused("A block outside mac-data.bin was to be written.");
        lock (turn) {
            stream.Seek(start + (long)block * Page, SeekOrigin.Begin);
            stream.Write(from, 0, count * Page);
        }
    }
    public void Sync() {
        lock (turn) {
            stream.Flush();
            FileStream f = (FileStream)stream;
            if (raw) FlushFileBuffers(f.SafeFileHandle);    // a stick may refuse this one; what was written is read back in any case
            else f.Flush(true);
        }
    }

    // A superblock, or null when there is none.
    public Save Open(uint slot) {
        byte[] b = new byte[Page];
        Read(slot, b, 0, 1);
        Save s = new Save();
        s.Slot = slot;
        s.Generation = BitConverter.ToUInt64(b, 8);
        s.Pages = BitConverter.ToUInt64(b, 16);
        uint roots = BitConverter.ToUInt32(b, 64);
        s.Crc = BitConverter.ToUInt32(b, SuperCrc);
        if (Encoding.ASCII.GetString(b, 0, 8) != "YOGASUP1" || s.Crc != Sum.Crc(b, SuperCrc) || BitConverter.ToUInt64(b, 24) != Blocks ||
            s.Generation % 2 != slot - 1 || roots > MaxRoots || s.Pages > (ulong)roots * RootLeaves * LeafPages) return null;
        Buffer.BlockCopy(b, 32, s.Seed, 0, 32);
        s.RootBlock = new uint[roots];
        s.RootCrc = new uint[roots];
        for (int i = 0; i < roots; ++i) {
            s.RootBlock[i] = BitConverter.ToUInt32(b, 72 + i * 8);
            s.RootCrc[i] = BitConverter.ToUInt32(b, 76 + i * 8);
        }
        return s;
    }

    // Reads the maps and checks them as the kernel does. used gets every block that the save has.
    public void Walk(Save s, ulong[] used) {
        ulong[] mine = new ulong[(Blocks + 63) / 64];
        s.Map = new uint[s.Pages];
        byte[] root = new byte[Page], leaf = new byte[Page];
        for (int r = 0; r < s.RootBlock.Length; ++r) {
            if (s.RootBlock[r] == 0) continue;
            if (!Claim(s, mine, s.RootBlock[r], "root " + r) || !Try(s, s.RootBlock[r], root, s.RootCrc[r], "root " + r)) continue;
            for (int i = 0; i < RootLeaves; ++i) {
                uint block = BitConverter.ToUInt32(root, i * 8);
                if (block == 0) continue;
                string what = "map " + (r * RootLeaves + i);
                long page = ((long)r * RootLeaves + i) * LeafPages;
                if (page >= s.Map.Length) { Wrong(s, what + " is past the end of the disk"); continue; }
                if (!Claim(s, mine, block, what) || !Try(s, block, leaf, BitConverter.ToUInt32(root, i * 8 + 4), what)) continue;
                for (int k = 0; k < LeafPages; ++k) {
                    uint at = BitConverter.ToUInt32(leaf, k * 4);
                    if (at == 0) continue;
                    if (page + k >= s.Map.Length) { Wrong(s, what + " has a page past the end of the disk"); continue; }
                    if (at == 1 || Claim(s, mine, at, what + " page " + k)) s.Map[page + k] = at;
                }
            }
        }
        for (int i = 0; i < used.Length; ++i) used[i] |= mine[i];
    }
    static void Wrong(Save s, string what) { if (s.Bad == null) s.Bad = what; }
    bool Claim(Save s, ulong[] mine, uint block, string what) {
        if (block < First || block >= Blocks) { Wrong(s, what + " is outside the file"); return false; }
        if ((mine[block / 64] >> (int)(block % 64) & 1) != 0) { Wrong(s, what + " shares its block with something else"); return false; }
        mine[block / 64] |= 1UL << (int)(block % 64);
        return true;
    }
    bool Try(Save s, uint block, byte[] to, uint crc, string what) {
        try { Read(block, to, 0, 1); } catch (IOException) { Wrong(s, what + " cannot be read"); return false; }
        if (Sum.Crc(to, Page) == crc) return true;
        Wrong(s, what + " is damaged");
        return false;
    }
}

// ---- The copies ----
//
// The disk is cut into pieces of 16 pages. For each piece: two 16-bit masks, which pages have content and which were made zeros (the others
// are the first disk's), and the SHA-256 of each page with content. The SHA-256 of all that names the piece.
//   NNNNNN.pack   the pieces that were new with copy NNNNNN: "A14PACK1", then each one (masks and pages, deflated when that is shorter),
//                 then a table (name, place, length here, length) and "A14PEND1", where the table starts, its length, its SHA-256
//   NNNNNN.copy   which pieces the disk had: "A14COPY1", facts, (piece number, name) for each, and the SHA-256 of all before
// A piece is in one pack, whatever number of copies has it.

class Place { public string Pack; public long At; public int Stored, Whole; }

class Copy {
    public int Number;
    public DateTime Time;
    public ulong Generation, Pages;
    public uint Crc;
    public byte[] Seed;
    public uint[] Piece;
    public Id[] Name;
    public long Content;    // bytes in use on the macOS disk
}

public class MacBackup {
    const int Page = 4096, PiecePages = 16, PieceMost = 4 + PiecePages * Page, Batch = 512;
    readonly string folder;
    readonly Action<string> say;
    Dictionary<Id, Place> places;
    List<Copy> copies;

    public MacBackup(string folder, Action<string> say) { this.folder = folder; this.say = say; }
    string PathOf(int number, string kind) { return Path.Combine(folder, number.ToString("d6") + kind); }
    static string Size(long bytes) { return bytes >= 1L << 30 ? (bytes / (double)(1L << 30)).ToString("0.0") + " GB" : (bytes / (double)(1L << 20)).ToString("0.0") + " MB"; }

    // ---- Files ----

    static byte[] ReadChecked(string path) {
        byte[] b = File.ReadAllBytes(path);
        if (b.Length < 40 || !Sum.Same(Sum.Sha(b, 0, b.Length - 32), 0, b, b.Length - 32, 32)) throw new Refused(path + " is damaged.");
        return b;
    }
    Copy ReadCopy(string path) {
        byte[] b = ReadChecked(path);
        if (Encoding.ASCII.GetString(b, 0, 8) != "A14COPY1") throw new Refused(path + " is not a copy of macOS's files.");
        Copy c = new Copy();
        using (BinaryReader r = new BinaryReader(new MemoryStream(b, 8, b.Length - 40))) {
            c.Number = r.ReadInt32();
            c.Time = new DateTime(r.ReadInt64(), DateTimeKind.Utc);
            c.Generation = r.ReadUInt64();
            c.Pages = r.ReadUInt64();
            c.Crc = r.ReadUInt32();
            c.Seed = r.ReadBytes(32);
            c.Content = r.ReadInt64();
            int n = r.ReadInt32();
            c.Piece = new uint[n];
            c.Name = new Id[n];
            byte[] name = new byte[32];
            for (int i = 0; i < n; ++i) {
                c.Piece[i] = r.ReadUInt32();
                r.Read(name, 0, 32);
                c.Name[i] = new Id(name, 0);
            }
        }
        return c;
    }
    void WriteCopy(Copy c) {
        MemoryStream m = new MemoryStream();
        BinaryWriter w = new BinaryWriter(m);
        w.Write(Encoding.ASCII.GetBytes("A14COPY1"));
        w.Write(c.Number); w.Write(c.Time.Ticks); w.Write(c.Generation); w.Write(c.Pages); w.Write(c.Crc); w.Write(c.Seed); w.Write(c.Content);
        w.Write(c.Piece.Length);
        for (int i = 0; i < c.Piece.Length; ++i) { w.Write(c.Piece[i]); c.Name[i].Put(w); }
        w.Flush();
        w.Write(Sum.Sha(m.GetBuffer(), 0, (int)m.Length));
        w.Flush();
        string path = PathOf(c.Number, ".copy");
        using (FileStream f = new FileStream(path + ".part", FileMode.Create, FileAccess.Write, FileShare.None)) { f.Write(m.GetBuffer(), 0, (int)m.Length); f.Flush(true); }
        ReadChecked(path + ".part");
        File.Move(path + ".part", path);
    }
    // The table of a pack.
    static List<KeyValuePair<Id, Place>> ReadPack(string path) {
        using (FileStream f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read)) {
            byte[] end = new byte[52];
            if (f.Length < 60) throw new Refused(path + " is damaged.");
            f.Seek(-52, SeekOrigin.End);
            Fill(f, end, 0, 52);
            long at = BitConverter.ToInt64(end, 8);
            int bytes = BitConverter.ToInt32(end, 16);
            if (Encoding.ASCII.GetString(end, 0, 8) != "A14PEND1" || at < 8 || bytes < 0 || bytes % 48 != 0 || at + bytes + 52 != f.Length) throw new Refused(path + " is damaged.");
            byte[] table = new byte[bytes];
            f.Seek(at, SeekOrigin.Begin);
            Fill(f, table, 0, bytes);
            if (!Sum.Same(Sum.Sha(table, 0, bytes), 0, end, 20, 32)) throw new Refused(path + " is damaged.");
            List<KeyValuePair<Id, Place>> all = new List<KeyValuePair<Id, Place>>(bytes / 48);
            for (int i = 0; i < bytes; i += 48) {
                Place p = new Place();
                p.Pack = path;
                p.At = BitConverter.ToInt64(table, i + 32);
                p.Stored = BitConverter.ToInt32(table, i + 40);
                p.Whole = BitConverter.ToInt32(table, i + 44);
                if (p.At < 8 || p.Stored <= 0 || p.Stored > p.Whole || p.Whole > PieceMost || p.At + p.Stored > at) throw new Refused(path + " is damaged.");
                all.Add(new KeyValuePair<Id, Place>(new Id(table, i), p));
            }
            return all;
        }
    }
    static void Fill(Stream f, byte[] to, int at, int count) {
        while (count > 0) {
            int n = f.Read(to, at, count);
            if (n <= 0) throw new IOException("A file ends too early.");
            at += n; count -= n;
        }
    }
    void Load() {
        places = new Dictionary<Id, Place>();
        copies = new List<Copy>();
        if (!Directory.Exists(folder)) return;
        // A damaged file must not keep the next copy from being made: that one gets what was in it from the drive again.
        foreach (string path in Directory.GetFiles(folder, "*.pack")) {
            try { foreach (KeyValuePair<Id, Place> p in ReadPack(path)) places[p.Key] = p.Value; }
            catch (Refused e) { SetAside(path, e.Message); }
        }
        foreach (string path in Directory.GetFiles(folder, "*.copy")) {
            try { copies.Add(ReadCopy(path)); } catch (Refused e) { SetAside(path, e.Message); }
        }
        copies.Sort(delegate(Copy a, Copy b) { return a.Number.CompareTo(b.Number); });
    }

    void SetAside(string path, string why) {
        say(why + " It is now called " + Path.GetFileName(path) + ".damaged and is not used any more.");
        File.Move(path, path + ".damaged");
    }
    // Which of the copies lack a piece.
    int Incomplete() {
        int n = 0;
        foreach (Copy c in copies) {
            int missing = 0;
            foreach (Id name in c.Name) if (!places.ContainsKey(name)) ++missing;
            if (missing == 0) continue;
            ++n;
            say("Copy " + c.Number + " is not complete: " + missing + " of its " + c.Name.Length + " parts are lost.");
        }
        return n;
    }

    static byte[] Deflate(byte[] d, int count) {
        MemoryStream m = new MemoryStream(count);
        using (DeflateStream z = new DeflateStream(m, CompressionLevel.Fastest, true)) z.Write(d, 0, count);
        return m.ToArray();
    }
    // A piece as it was, checked against its name.
    static byte[] Unpack(byte[] stored, int whole, Id name) {
        byte[] d = stored;
        if (stored.Length != whole) {
            d = new byte[whole];
            using (DeflateStream z = new DeflateStream(new MemoryStream(stored), CompressionMode.Decompress)) Fill(z, d, 0, whole);
        }
        return NameOf(d, whole).Equals(name) ? d : null;
    }
    static Id NameOf(byte[] piece, int bytes) {
        int pages = (bytes - 4) / Page;
        byte[] list = new byte[4 + pages * 32];
        Buffer.BlockCopy(piece, 0, list, 0, 4);
        for (int i = 0; i < pages; ++i) Buffer.BlockCopy(Sum.Sha(piece, 4 + i * Page, Page), 0, list, 4 + i * 32, 32);
        return new Id(Sum.Sha(list, 0, list.Length), 0);
    }
    static int Bits(int mask) { int n = 0; for (; mask != 0; mask &= mask - 1) ++n; return n; }

    // Every piece of `wanted`, in the order it lies in the packs, checked. use(index in wanted, the piece) may run on several threads at a time.
    // With `broken`, pieces that are damaged go there instead of ending it.
    void EachPiece(Id[] wanted, string doing, Action<int, byte[]> use, HashSet<Id> broken = null) {
        int[] order = new int[wanted.Length];
        Place[] at = new Place[wanted.Length];
        for (int i = 0; i < order.Length; ++i) {
            order[i] = i;
            if (!places.TryGetValue(wanted[i], out at[i])) throw new Refused("A part of the copy is missing in " + folder + ".");
        }
        Array.Sort(order, delegate(int a, int b) {
            int c = string.CompareOrdinal(at[a].Pack, at[b].Pack);
            return c != 0 ? c : at[a].At.CompareTo(at[b].At);
        });
        FileStream f = null;
        Progress progress = new Progress(say, doing, order.Length);
        try {
            byte[][] stored = new byte[Batch][];
            for (int from = 0; from < order.Length; from += Batch) {
                int n = Math.Min(Batch, order.Length - from);
                for (int i = 0; i < n; ++i) {
                    Place p = at[order[from + i]];
                    if (f == null || f.Name != Path.GetFullPath(p.Pack)) {
                        if (f != null) f.Dispose();
                        f = new FileStream(p.Pack, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20);
                    }
                    stored[i] = new byte[p.Stored];
                    if (f.Position != p.At) f.Seek(p.At, SeekOrigin.Begin);
                    Fill(f, stored[i], 0, p.Stored);
                }
                string bad = null;
                Parallel.For(0, n, delegate(int i) {
                    int index = order[from + i];
                    byte[] piece = null;
                    try { piece = Unpack(stored[i], at[index].Whole, wanted[index]); } catch (InvalidDataException) {} catch (IOException) {}
                    if (piece == null && broken != null) { lock (broken) broken.Add(wanted[index]); return; }
                    if (piece == null) { bad = at[index].Pack; return; }
                    use(index, piece);
                });
                if (bad != null) throw new Refused(bad + " is damaged.");
                progress.At(from + n);
            }
        } finally { if (f != null) f.Dispose(); }
    }

    class Progress {
        readonly Action<string> say; readonly string what; readonly long all; int told; readonly DateTime began = DateTime.UtcNow;
        public Progress(Action<string> say, string what, long all) { this.say = say; this.what = what; this.all = all; }
        public void At(long done) {
            int tenth = all == 0 ? 10 : (int)(done * 10 / all);
            if (tenth == told) return;
            told = tenth;
            if ((DateTime.UtcNow - began).TotalSeconds > 3) say(what + ": " + tenth * 10 + "%");
        }
    }

    // Writes pieces to a new pack. Nothing has its final name before it was read again and is right.
    class PackWriter : IDisposable {
        public readonly string Final;
        readonly FileStream f;
        readonly MemoryStream table = new MemoryStream();
        readonly BinaryWriter list;
        public int Count;
        public PackWriter(string path) {
            Final = path;
            f = new FileStream(path + ".part", FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20);
            f.Write(Encoding.ASCII.GetBytes("A14PACK1"), 0, 8);
            list = new BinaryWriter(table);
        }
        public void Add(Id name, byte[] stored, int count, int whole) {
            name.Put(list); list.Write(f.Position); list.Write(count); list.Write(whole);
            f.Write(stored, 0, count);
            ++Count;
        }
        public void Close() {
            list.Flush();
            byte[] end = new byte[52];
            Encoding.ASCII.GetBytes("A14PEND1").CopyTo(end, 0);
            BitConverter.GetBytes(f.Position).CopyTo(end, 8);
            BitConverter.GetBytes((int)table.Length).CopyTo(end, 16);
            Sum.Sha(table.GetBuffer(), 0, (int)table.Length).CopyTo(end, 20);
            f.Write(table.GetBuffer(), 0, (int)table.Length);
            f.Write(end, 0, 52);
            f.Flush(true);
            f.Dispose();
        }
        public void Dispose() { f.Dispose(); }
    }
    void Finish(PackWriter pack, string doing) {
        pack.Close();
        List<KeyValuePair<Id, Place>> now = ReadPack(pack.Final + ".part");
        if (now.Count != pack.Count) throw new Refused("The new copy cannot be read back.");
        Dictionary<Id, Place> before = places;
        places = new Dictionary<Id, Place>();
        Id[] names = new Id[now.Count];
        for (int i = 0; i < names.Length; ++i) { names[i] = now[i].Key; places[names[i]] = now[i].Value; }
        try { EachPiece(names, doing, delegate {}); } finally { places = before; }
        File.Move(pack.Final + ".part", pack.Final);
        foreach (KeyValuePair<Id, Place> p in now) { p.Value.Pack = pack.Final; places[p.Key] = p.Value; }
    }

    // ---- Making a copy ----

    // The newest save that is complete, or null.
    static Save Newest(MacDrive drive, ulong[] used, Action<string> say) {
        Save a = drive.Open(1), b = drive.Open(2);
        if (a == null || (b != null && b.Generation > a.Generation)) { Save t = a; a = b; b = t; }
        if (a != null) drive.Walk(a, used);
        if (b != null) drive.Walk(b, used);
        if (a != null && a.Bad == null) return a;
        if (a != null) say("The newest save (" + a.Generation + ") is damaged: " + a.Bad + ".");
        if (b != null && b.Bad == null) { say("The save before it (" + b.Generation + ") is complete and is used."); return b; }
        if (b != null) say("The save before it (" + b.Generation + ") is damaged too: " + b.Bad + ".");
        return null;
    }

    // Answers the number of the copy that has the drive's present state.
    public int Make(string device, string store, long origin, int keep, long most, long keepFree) {
        using (MacDrive drive = new MacDrive(device, store, origin, false)) {
            Save save = Newest(drive, new ulong[(drive.Blocks + 63) / 64], say);
            if (save == null) throw new Refused("There is no complete save on the drive, so there is nothing to copy. The copies you have were not touched.");
            Load();
            int number = Make(drive, save, keepFree);
            Prune(keep, most);
            return number;
        }
    }

    int Make(MacDrive drive, Save save, long keepFree) {
        foreach (Copy old in copies)
            if (old.Generation == save.Generation && old.Crc == save.Crc && Sum.Same(old.Seed, 0, save.Seed, 0, 32) && Array.TrueForAll(old.Name, places.ContainsKey)) {
                say("Nothing has changed since copy " + old.Number + " (save " + save.Generation + ").");
                return old.Number;
            }
        Directory.CreateDirectory(folder);

        // First every page's checksum, in the order the pages lie on the drive.
        uint[] map = save.Map;
        int[] rank = new int[drive.Blocks];
        int content = 0;
        foreach (uint block in map) if (block > 1) { rank[block] = 1; ++content; }
        uint[] order = new uint[content];
        for (uint block = 0, n = 0; block < rank.Length; ++block) if (rank[block] != 0) { order[n] = block; rank[block] = (int)n++; }
        byte[] sums = new byte[(long)content * 32];
        say("Save " + save.Generation + " has " + Size((long)content * Page) + ". Reading it...");
        Progress progress = new Progress(say, "Reading", content);
        const int Run = 2048;
        byte[] data = new byte[Run * Page], next = new byte[Run * Page];
        Task hashing = null;
        for (int from = 0; from < content;) {
            int to = from;
            while (to < content && order[to] - order[from] < Run) ++to;
            drive.Read(order[from], next, 0, (int)(order[to - 1] - order[from]) + 1);
            if (hashing != null) hashing.Wait();
            byte[] now = next; next = data; data = now;
            int a = from, z = to;
            hashing = Task.Run(delegate {
                Parallel.For(0, (z - a + 63) / 64, delegate(int part) {
                    for (int i = a + part * 64; i < z && i < a + part * 64 + 64; ++i)
                        Buffer.BlockCopy(Sum.Sha(now, (int)(order[i] - order[a]) * Page, Page), 0, sums, i * 32, 32);
                });
            });
            from = to;
            progress.At(from);
        }
        if (hashing != null) hashing.Wait();

        Copy copy = new Copy();
        copy.Number = 1;
        foreach (Copy old in copies) if (old.Number >= copy.Number) copy.Number = old.Number + 1;
        while (File.Exists(PathOf(copy.Number, ".pack")) || File.Exists(PathOf(copy.Number, ".copy"))) ++copy.Number;
        copy.Time = DateTime.UtcNow;
        copy.Generation = save.Generation;
        copy.Pages = save.Pages;
        copy.Crc = save.Crc;
        copy.Seed = save.Seed;
        copy.Content = (long)content * Page;
        List<uint> pieces = new List<uint>();
        List<Id> names = new List<Id>();
        List<int> fresh = new List<int>();
        HashSet<Id> seen = new HashSet<Id>();
        long freshBytes = 0;
        byte[] list = new byte[4 + PiecePages * 32];
        for (int first = 0; first < map.Length; first += PiecePages) {
            int has = 0, zero = 0, n = 0;
            for (int i = 0; i < PiecePages && first + i < map.Length; ++i) {
                uint block = map[first + i];
                if (block == 1) zero |= 1 << i;
                else if (block != 0) { has |= 1 << i; Buffer.BlockCopy(sums, rank[block] * 32, list, 4 + n++ * 32, 32); }
            }
            if ((has | zero) == 0) continue;
            Masks(list, has, zero);
            Id name = new Id(Sum.Sha(list, 0, 4 + n * 32), 0);
            pieces.Add((uint)(first / PiecePages));
            names.Add(name);
            if (places.ContainsKey(name) || !seen.Add(name)) continue;
            fresh.Add(pieces.Count - 1);
            freshBytes += 4 + n * Page;
        }
        copy.Piece = pieces.ToArray();
        copy.Name = names.ToArray();
        sums = null; rank = null; order = null;

        // It gets smaller by deflating, but nobody knows by how much.
        long free = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(folder))).AvailableFreeSpace;
        if (free - freshBytes - 48L * fresh.Count - 40L * pieces.Count < keepFree)
            throw new Refused("The copy needs up to " + Size(freshBytes) + ", and " + folder + " has " + Size(free) + " free, of which " + Size(keepFree) + " have to stay. Nothing was written.");
        say(Size(freshBytes) + " of it is new" + (copies.Count == 0 ? "." : " since the last copy."));
        if (fresh.Count > 0) {
            PackWriter pack = new PackWriter(PathOf(copy.Number, ".pack"));
            try {
                Pack(drive, map, copy, fresh, pack);
                Finish(pack, "Checking the copy");
            } catch {
                pack.Dispose();
                File.Delete(pack.Final + ".part");
                throw;
            }
        }
        WriteCopy(copy);
        copies.Add(copy);
        long bytes = File.Exists(PathOf(copy.Number, ".pack")) ? new FileInfo(PathOf(copy.Number, ".pack")).Length : 0;
        say("Copy " + copy.Number + " is complete and checked: save " + copy.Generation + ", " + Size(copy.Content) + " of files, " + Size(bytes) + " on this computer.");
        return copy.Number;
    }
    static void Masks(byte[] b, int has, int zero) { b[0] = (byte)has; b[1] = (byte)(has >> 8); b[2] = (byte)zero; b[3] = (byte)(zero >> 8); }

    // Reads the pages a second time, so a page that the drive gave wrong once does not get into the copy.
    void Pack(MacDrive drive, uint[] map, Copy copy, List<int> fresh, PackWriter pack) {
        Progress progress = new Progress(say, "Copying", fresh.Count);
        byte[] run = new byte[256 * Page];
        for (int from = 0; from < fresh.Count; from += Batch) {
            int n = Math.Min(Batch, fresh.Count - from);
            byte[][] piece = new byte[n][];
            List<KeyValuePair<uint, long>> want = new List<KeyValuePair<uint, long>>();     // block, where it goes
            for (int k = 0; k < n; ++k) {
                long first = (long)copy.Piece[fresh[from + k]] * PiecePages;
                int has = 0, zero = 0, count = 0;
                for (int i = 0; i < PiecePages && first + i < map.Length; ++i) {
                    uint block = map[first + i];
                    if (block == 1) zero |= 1 << i;
                    else if (block != 0) { has |= 1 << i; want.Add(new KeyValuePair<uint, long>(block, (long)k << 32 | (uint)(4 + count++ * Page))); }
                }
                piece[k] = new byte[4 + count * Page];
                Masks(piece[k], has, zero);
            }
            want.Sort(delegate(KeyValuePair<uint, long> a, KeyValuePair<uint, long> b) { return a.Key.CompareTo(b.Key); });
            for (int i = 0; i < want.Count;) {
                int z = i + 1;
                while (z < want.Count && want[z].Key - want[z - 1].Key <= 16 && want[z].Key - want[i].Key < 256) ++z;
                drive.Read(want[i].Key, run, 0, (int)(want[z - 1].Key - want[i].Key) + 1);
                for (uint start = want[i].Key; i < z; ++i) Buffer.BlockCopy(run, (int)(want[i].Key - start) * Page, piece[want[i].Value >> 32], (int)(want[i].Value & 0xffffffff), Page);
            }
            byte[][] small = new byte[n][];
            bool wrong = false;
            Parallel.For(0, n, delegate(int k) {
                if (!NameOf(piece[k], piece[k].Length).Equals(copy.Name[fresh[from + k]])) wrong = true;
                small[k] = Deflate(piece[k], piece[k].Length);
            });
            if (wrong) throw new Refused("The USB drive gave two different answers for the same place. Nothing was kept. Try again, and if it happens again, the drive is failing.");
            for (int k = 0; k < n; ++k) {
                byte[] d = small[k].Length < piece[k].Length ? small[k] : piece[k];
                pack.Add(copy.Name[fresh[from + k]], d, d.Length, piece[k].Length);
            }
            progress.At(from + n);
        }
    }

    // ---- Old copies ----

    long Total() {
        long all = 0;
        foreach (string kind in new string[] { "*.pack", "*.copy" }) foreach (string path in Directory.GetFiles(folder, kind)) all += new FileInfo(path).Length;
        return all;
    }
    void Prune(int keep, long most) {
        while (copies.Count > 1 && ((keep > 0 && copies.Count > keep) || (most > 0 && Total() > most))) {
            File.Delete(PathOf(copies[0].Number, ".copy"));
            say("Removed old copy " + copies[0].Number + " of " + copies[0].Time.ToLocalTime().ToString("yyyy-MM-dd HH:mm") + ".");
            copies.RemoveAt(0);
            Sweep();
        }
        if (most > 0 && Total() > most) say("The newest copy alone takes " + Size(Total()) + ", more than -MaxGB allows. It stays.");
    }
    // These pieces of a pack, in a new one.
    void Rewrite(string path, List<KeyValuePair<Id, Place>> stay) {
        int number = 1;
        foreach (string other in Directory.GetFiles(folder, "*.pack*")) number = Math.Max(number, int.Parse(Path.GetFileName(other).Substring(0, 6)) + 1);
        foreach (Copy c in copies) number = Math.Max(number, c.Number + 1);
        PackWriter pack = new PackWriter(PathOf(number, ".pack"));
        try {
            using (FileStream f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20))
                foreach (KeyValuePair<Id, Place> p in stay) {
                    byte[] d = new byte[p.Value.Stored];
                    f.Seek(p.Value.At, SeekOrigin.Begin);
                    Fill(f, d, 0, d.Length);
                    pack.Add(p.Key, d, d.Length, p.Value.Whole);
                }
            Finish(pack, "Tidying up");
        } catch {
            pack.Dispose();
            File.Delete(pack.Final + ".part");
            throw;
        }
    }
    // Pieces that no copy has any more. A pack goes when it has nothing else; one that is mostly such pieces is written anew without them.
    void Sweep() {
        HashSet<Id> live = new HashSet<Id>();
        foreach (Copy c in copies) live.UnionWith(c.Name);
        foreach (string path in Directory.GetFiles(folder, "*.pack")) {
            List<KeyValuePair<Id, Place>> all = ReadPack(path), stay = new List<KeyValuePair<Id, Place>>();
            long bytes = 0, kept = 0;
            foreach (KeyValuePair<Id, Place> p in all) {
                bytes += p.Value.Stored;
                Place used;
                if (live.Contains(p.Key) && places.TryGetValue(p.Key, out used) && used.Pack == path) { stay.Add(p); kept += p.Value.Stored; }
            }
            if (stay.Count > 0 && kept > bytes / 2) continue;
            if (stay.Count > 0) Rewrite(path, stay);
            foreach (KeyValuePair<Id, Place> p in all) {
                Place used;
                if (places.TryGetValue(p.Key, out used) && used.Pack == path) places.Remove(p.Key);
            }
            File.Delete(path);
        }
    }

    public void List() {
        Load();
        if (copies.Count == 0) { say("There are no copies in " + folder + "."); return; }
        foreach (Copy c in copies) say(string.Format("Copy {0}: {1:yyyy-MM-dd HH:mm}, save {2}, {3} of files", c.Number, c.Time.ToLocalTime(), c.Generation, Size(c.Content)));
        say("Together they take " + Size(Total()) + " in " + folder + ".");
    }
    public bool Check() {
        Load();
        HashSet<Id> live = new HashSet<Id>(), broken = new HashSet<Id>();
        foreach (Copy c in copies) live.UnionWith(c.Name);
        live.RemoveWhere(delegate(Id name) { return !places.ContainsKey(name); });
        Id[] all = new Id[live.Count];
        live.CopyTo(all);
        EachPiece(all, "Checking", delegate {}, broken);
        if (broken.Count > 0) {
            // What is still right moves to a new file. The next copy gets the rest from the drive, where macOS still has it.
            HashSet<string> packs = new HashSet<string>();
            foreach (Id name in broken) { packs.Add(places[name].Pack); places.Remove(name); }
            foreach (string path in packs) {
                List<KeyValuePair<Id, Place>> stay = new List<KeyValuePair<Id, Place>>();
                foreach (KeyValuePair<Id, Place> p in places) if (p.Value.Pack == path && live.Contains(p.Key)) stay.Add(p);
                if (stay.Count > 0) Rewrite(path, stay);
                SetAside(path, path + " is damaged.");
            }
        }
        int bad = Incomplete();
        say(bad == 0 ? "All " + copies.Count + " copies are complete." : bad + " of " + copies.Count + " copies are not complete. Make a new one now: it gets back every part that is still on the drive.");
        return bad == 0;
    }
    Copy Find(int number) {
        Load();
        Incomplete();
        if (copies.Count == 0) throw new Refused("There are no copies in " + folder + ".");
        if (number == 0) return copies[copies.Count - 1];
        foreach (Copy c in copies) if (c.Number == number) return c;
        throw new Refused("There is no copy " + number + " in " + folder + ".");
    }
    public string Describe(int number) {
        Copy c = Find(number);
        return "copy " + c.Number + " of " + c.Time.ToLocalTime().ToString("yyyy-MM-dd HH:mm") + " (" + Size(c.Content) + ")";
    }

    // ---- Putting one back ----

    public void Restore(int number, string device, string store, long origin, long keepFree, bool withoutCopy) {
        Copy copy = Find(number);
        EachPiece(copy.Name, "Checking copy " + copy.Number, delegate {});
        using (MacDrive drive = new MacDrive(device, store, origin, true)) {
            ulong[] used = new ulong[(drive.Blocks + 63) / 64];
            Save one = drive.Open(1), two = drive.Open(2), present = Newest(drive, used, say);
            Save any = one ?? two;
            if (any != null && (any.Pages != copy.Pages || !Sum.Same(any.Seed, 0, copy.Seed, 0, 32)))
                throw new Refused("The copy belongs to another first disk than the one this drive starts from. Nothing was changed.");
            if (present != null) Make(drive, present, keepFree);
            else if (any != null && !withoutCopy) throw new Refused("What is on the drive now is damaged and cannot be copied first. Nothing was changed. To go on without that, add -WithoutCopy.");
            ulong generation = Math.Max(one == null ? 0 : one.Generation, two == null ? 0 : two.Generation) + 1;
            for (uint i = 0; i < MacDrive.First; ++i) used[i / 64] |= 1UL << (int)(i % 64);

            // What the copy needs: its pages, a map for each 1024 pages that have an entry, a root for each 512 maps.
            uint[] map = new uint[copy.Pages];
            object turn = new object();
            long needed = 0;
            foreach (uint piece in copy.Piece) if ((long)piece * PiecePages >= map.Length) throw new Refused("The copy is damaged.");
            uint free = 0;
            for (uint i = 0; i < drive.Blocks; ++i) if ((used[i / 64] >> (int)(i % 64) & 1) == 0) ++free;
            needed = copy.Content / Page + (map.Length + 1023) / 1024 + MacDrive.MaxRoots;
            if (needed + 32768 > free)
                throw new Refused("mac-data.bin has " + Size((long)free * Page) + " free and the copy needs " + Size(needed * Page) + ", because the present files stay until the end. Nothing was changed.");
            say("Writing copy " + copy.Number + " to free blocks of the drive...");
            uint cursor = MacDrive.First;
            Func<uint> take = delegate {
                while ((used[cursor / 64] >> (int)(cursor % 64) & 1) != 0) ++cursor;
                used[cursor / 64] |= 1UL << (int)(cursor % 64);
                return cursor++;
            };
            // Blocks in a row go in one write.
            byte[] run = new byte[256 * Page];
            uint runAt = 0;
            int runCount = 0;
            Action flush = delegate { if (runCount > 0) drive.Write(runAt, run, runCount); runCount = 0; };
            Func<byte[], int, uint> put = delegate(byte[] d, int at) {
                uint block = take();
                if (runCount == 256 || (runCount > 0 && block != runAt + (uint)runCount)) flush();
                if (runCount == 0) runAt = block;
                Buffer.BlockCopy(d, at, run, runCount++ * Page, Page);
                return block;
            };
            EachPiece(copy.Name, "Writing", delegate(int index, byte[] piece) {
                int has = piece[0] | piece[1] << 8, zero = piece[2] | piece[3] << 8, n = 0;
                long first = (long)copy.Piece[index] * PiecePages;
                lock (turn) for (int i = 0; i < PiecePages; ++i) {
                    if (((has | zero) >> i & 1) == 0) continue;
                    if (first + i >= map.Length) throw new Refused("The copy is damaged.");
                    map[first + i] = (has >> i & 1) != 0 ? put(piece, 4 + n++ * Page) : 1;
                }
            });
            byte[] super = new byte[Page], root = new byte[Page], leaf = new byte[Page];
            int roots = (map.Length + 1024 * 512 - 1) / (1024 * 512);
            for (int r = 0; r < roots; ++r) {
                bool any2 = false;
                Array.Clear(root, 0, Page);
                for (int l = 0; l < 512; ++l) {
                    long first = ((long)r * 512 + l) * 1024;
                    bool entry = false;
                    for (int i = 0; i < 1024; ++i) {
                        uint at = first + i < map.Length ? map[first + i] : 0;
                        entry |= at != 0;
                        BitConverter.GetBytes(at).CopyTo(leaf, i * 4);
                    }
                    if (!entry) continue;
                    any2 = true;
                    BitConverter.GetBytes(put(leaf, 0)).CopyTo(root, l * 8);
                    BitConverter.GetBytes(Sum.Crc(leaf, Page)).CopyTo(root, l * 8 + 4);
                }
                if (!any2) continue;
                BitConverter.GetBytes(put(root, 0)).CopyTo(super, 72 + r * 8);
                BitConverter.GetBytes(Sum.Crc(root, Page)).CopyTo(super, 76 + r * 8);
            }
            flush();
            drive.Sync();
            Encoding.ASCII.GetBytes("YOGASUP1").CopyTo(super, 0);
            BitConverter.GetBytes(generation).CopyTo(super, 8);
            BitConverter.GetBytes(copy.Pages).CopyTo(super, 16);
            BitConverter.GetBytes((ulong)drive.Blocks).CopyTo(super, 24);
            copy.Seed.CopyTo(super, 32);
            BitConverter.GetBytes((uint)roots).CopyTo(super, 64);
            BitConverter.GetBytes(Sum.Crc(super, MacDrive.SuperCrc)).CopyTo(super, MacDrive.SuperCrc);

            // Read all of it back before it counts.
            Save written = new Save();
            written.Generation = generation; written.Pages = copy.Pages; written.RootBlock = new uint[roots]; written.RootCrc = new uint[roots];
            for (int r = 0; r < roots; ++r) { written.RootBlock[r] = BitConverter.ToUInt32(super, 72 + r * 8); written.RootCrc[r] = BitConverter.ToUInt32(super, 76 + r * 8); }
            drive.Walk(written, new ulong[used.Length]);
            if (written.Bad != null) throw new Refused("The drive did not keep what was written: " + written.Bad + ". It still starts as before.");
            Compare(drive, written.Map, copy);

            drive.Write(1 + (uint)(generation % 2), super, 1);
            drive.Sync();
            Save now = drive.Open(1 + (uint)(generation % 2));
            if (now == null || now.Generation != generation) throw new Refused("The drive did not keep the last block. Start this again.");
            say("Copy " + copy.Number + " is back on the drive, as save " + generation + ". macOS starts from it the next time.");
        }
    }
    void Compare(MacDrive drive, uint[] map, Copy copy) {
        Progress progress = new Progress(say, "Reading back", copy.Piece.Length);
        byte[] piece = new byte[PieceMost];
        for (int k = 0; k < copy.Piece.Length; ++k) {
            long first = (long)copy.Piece[k] * PiecePages;
            int has = 0, zero = 0, n = 0;
            for (int i = 0; i < PiecePages && first + i < map.Length;) {
                uint block = map[first + i];
                if (block < 2) { if (block == 1) zero |= 1 << i; ++i; continue; }
                int count = 0;
                while (i + count < PiecePages && first + i + count < map.Length && map[first + i + count] == block + (uint)count) has |= 1 << (i + count++);
                drive.Read(block, piece, 4 + n * Page, count);
                n += count; i += count;
            }
            Masks(piece, has, zero);
            if (!NameOf(piece, 4 + n * Page).Equals(copy.Name[k])) throw new Refused("The drive did not keep what was written. It still starts as before.");
            progress.At(k + 1);
        }
    }

    // ---- As a disk image ----

    // seed: scratch-data.img of the version the copy was made with: "how many", then (start, length) of each stretch that is not zeros, then those.
    public void ToImage(int number, string seed, string image) {
        Copy copy = Find(number);
        if (File.Exists(image)) throw new Refused(image + " exists already.");
        using (FileStream to = new FileStream(image, FileMode.CreateNew, FileAccess.ReadWrite))
        using (BinaryReader from = new BinaryReader(new FileStream(seed, FileMode.Open, FileAccess.Read, FileShare.Read))) {
            uint got;
            if (Path.DirectorySeparatorChar == '\\') Sparse(to, out got);
            to.SetLength((long)copy.Pages * Page);
            from.BaseStream.Seek(24, SeekOrigin.Begin);
            long n = from.ReadInt64(), at = 32 + 16 * n;
            if (n < 0 || at > from.BaseStream.Length) throw new Refused(seed + " is not the first disk.");
            for (long i = 0; i < n; ++i) {
                from.BaseStream.Seek(32 + 16 * i, SeekOrigin.Begin);
                long place = from.ReadInt64(), length = from.ReadInt64();
                if (place < 0 || length < 0 || place + length > to.Length || at + length > from.BaseStream.Length) throw new Refused(seed + " is not the first disk.");
                from.BaseStream.Seek(at, SeekOrigin.Begin);
                to.Seek(place, SeekOrigin.Begin);
                byte[] d = new byte[1 << 20];
                for (long left = length; left > 0;) { int part = (int)Math.Min(left, d.Length); Fill(from.BaseStream, d, 0, part); to.Write(d, 0, part); left -= part; }
                at += length;
            }
            byte[] zeros = new byte[Page];
            object turn = new object();
            EachPiece(copy.Name, "Writing the image", delegate(int index, byte[] piece) {
                int has = piece[0] | piece[1] << 8, zero = piece[2] | piece[3] << 8, k = 0;
                lock (turn) for (int i = 0; i < PiecePages; ++i) {
                    if (((has | zero) >> i & 1) == 0) continue;
                    to.Seek(((long)copy.Piece[index] * PiecePages + i) * Page, SeekOrigin.Begin);
                    if ((has >> i & 1) != 0) to.Write(piece, 4 + k++ * Page, Page); else to.Write(zeros, 0, Page);
                }
            });
            to.Flush(true);
        }
        say("Copy " + copy.Number + " is now the disk image " + image + ". On a Mac, open it with a double click.");
    }
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(SafeFileHandle device, uint code, IntPtr input, uint inputBytes, IntPtr output, uint outputBytes, out uint got, IntPtr overlapped);
    static void Sparse(FileStream f, out uint got) { DeviceIoControl(f.SafeFileHandle, 0x000900c4, IntPtr.Zero, 0, IntPtr.Zero, 0, out got, IntPtr.Zero); }     // FSCTL_SET_SPARSE
}
}
'@
    $options = @{ TypeDefinition = $code }
    if ($PSVersionTable.PSVersion.Major -ge 6) { $options.CompilerOptions = '-langversion:5', '-optimize+' }
    Add-Type @options
}

$say = [Action[string]] { param($line) Write-Host $line }
$backup = [A14.MacBackup]::new($Folder, $say)
$one = $null
try {
    if ($List) { $backup.List(); return }
    if ($Image) {
        if (-not $Seed) { throw 'Say where scratch-data.img of the installed version is: -Seed ...\esp\EFI\UniXNU\Payloads\scratch-data.img' }
        $path = $ExecutionContext.SessionState.Path
        $backup.ToImage($Number, $path.GetUnresolvedProviderPathFromPSPath($Seed), $path.GetUnresolvedProviderPathFromPSPath($Image))
        return
    }

    # Two of these at a time would write the same files.
    $null = [IO.Directory]::CreateDirectory($Folder)
    $one = [IO.FileStream]::new((Join-Path $Folder 'in-use.lock'), [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::Write, [IO.FileShare]::None)
    if ($Check) {
        if ($backup.Check()) { return }
        throw 'Not all copies are complete.'
    }
    $origin = [int64]0
    if (-not $Device) {
        $admin = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
        if (-not $admin.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
            throw 'Run this in a PowerShell window that was opened as administrator.'
        }
        if (-not $Store) {
            $found = @(Get-Volume | Where-Object { $_.DriveLetter -and $_.FileSystem -eq 'exFAT' } |
                ForEach-Object { "$($_.DriveLetter):\UniXNU\macos-27.3-26C5035r\mac-data.bin" } | Where-Object { [IO.File]::Exists($_) })
            if ($found.Count -ne 1) { throw "Expected one USB drive with macOS on it, found $($found.Count). Plug it in and try again." }
            $Store = $found[0]
        }
        $partition = Get-Partition -DriveLetter $Store[0]
        $disk = $partition | Get-Disk
        if ($disk.BusType -ne 'USB' -or $disk.IsBoot -or $disk.IsSystem) { throw 'Expected mac-data.bin on a USB drive.' }
        if ((Get-Partition -DriveLetter $Store[0]).DiskNumber -eq ([IO.Path]::GetPathRoot($Folder)[0] | ForEach-Object { (Get-Partition -DriveLetter $_ -ErrorAction SilentlyContinue).DiskNumber })) {
            throw 'The copies must not be on the USB drive itself: they would be lost with it.'
        }
        $Device = '\\.\' + $Store[0] + ':'
        $origin = [int64]$partition.Offset
    }
    if ($Restore -ge 0) {
        $what = $backup.Describe($Restore)
        if (-not $Yes) {
            Write-Host "This puts $what back on the drive. Newer files and changes in macOS go, but they are copied first."
            if ((Read-Host 'Type yes to go on') -ne 'yes') { Write-Host 'Nothing was changed.'; return }
        }
        $backup.Restore($Restore, $Device, $Store, $origin, [int64]($KeepFreeGB * 1GB), $WithoutCopy.IsPresent)
        return
    }
    $null = $backup.Make($Device, $Store, $origin, $Keep, [int64]($MaxGB * 1GB), [int64]($KeepFreeGB * 1GB))
    if ($Remember) {
        $null = [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Settings))
        [IO.File]::WriteAllText($Settings, (ConvertTo-Json @{ Folder = $Folder; Keep = $Keep; MaxGB = $MaxGB; KeepFreeGB = $KeepFreeGB }))
        Write-Host "From now on, backup-mac-data.ps1 without options makes a copy in $Folder."
    }
} catch {
    $inner = $_.Exception
    while ($inner.InnerException) { $inner = $inner.InnerException }
    throw $inner.Message
} finally { if ($one) { $one.Dispose() } }
