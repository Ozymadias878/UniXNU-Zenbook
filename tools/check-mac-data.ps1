<#
Checks what macOS saved on the USB drive (mac-data.bin, package/yoga-usb/YogaDataStore.h).
It only reads the USB drive. Run it as administrator: Windows shows the file as empty after its first
blocks, because macOS writes to the drive directly, so this has to read the drive the same way.

  check-mac-data.ps1 [-Output FOLDER] [-Copy]

FOLDER gets mac-data-check.txt. With -Copy it also gets mac-data-backup.bin: every block of the last two saves, each as its
number (4 bytes) and its content (4096 bytes). That is as large as the files in macOS, so a new copy replaces the last one
once it is complete. For copies to keep, use backup-mac-data.ps1.
#>
param(
    [string]$Output = (Join-Path (Split-Path -Parent $PSScriptRoot) 'a14-parts'),
    [string]$Store,
    [string]$Device,
    [switch]$Copy,
    [switch]$NoBackup    # no copy is the default now; older instructions still name this
)
$ErrorActionPreference = 'Stop'
if (-not $Store) {
    $found = @(Get-Volume | Where-Object { $_.DriveLetter -and $_.FileSystem -eq 'exFAT' } |
        ForEach-Object { "$($_.DriveLetter):\UniXNU\macos-27.3-26C5035r\mac-data.bin" } | Where-Object { [IO.File]::Exists($_) })
    if ($found.Count -ne 1) { throw "Expected one USB drive with macOS on it, found $($found.Count). Plug it in and try again." }
    $Store = $found[0]
}
if (-not $Device) {
    $admin = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
    if (-not $admin.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Run this in a PowerShell window that was opened as administrator.'
    }
    $disk = Get-Partition -DriveLetter $Store[0] | Get-Disk
    if ($disk.BusType -ne 'USB') { throw 'Expected mac-data.bin on a USB drive.' }
    $Device = '\\.\PhysicalDrive' + $disk.Number
}
if (-not (Test-Path -LiteralPath $Output)) { $null = New-Item -ItemType Directory -Path $Output }

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

public static class MacData {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint sharing, IntPtr security, uint disposition, uint flags, IntPtr template);

    const int Page = 4096, First = 3;
    static readonly uint[] table = MakeTable();
    static Stream drive;
    static long start;
    static uint blocks;
    static StringBuilder report = new StringBuilder();

    static uint[] MakeTable() {
        uint[] t = new uint[256];
        for (uint i = 0; i < 256; ++i) {
            uint c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) != 0 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }
    static uint Crc(byte[] data, int count) {
        uint c = 0xffffffffu;
        for (int i = 0; i < count; ++i) c = table[(c ^ data[i]) & 0xff] ^ (c >> 8);
        return ~c;
    }
    static void Say(string format, params object[] with) {
        string line = with.Length == 0 ? format : string.Format(format, with);
        report.Append(line).Append("\r\n");
    }
    static bool Read(uint block, byte[] into, int count) {
        try {
            drive.Seek(start + (long)block * Page, SeekOrigin.Begin);
            for (int got = 0; got < count;) {
                int n = drive.Read(into, got, count - got);
                if (n <= 0) return false;
                got += n;
            }
            return true;
        } catch (IOException e) {
            Say("block {0}: the drive does not read it ({1})", block, e.Message);
            return false;
        }
    }
    static string Look(byte[] data) {
        int zeros = 0, ones = 0, maps = 0;
        for (int i = 0; i < Page; ++i) { if (data[i] == 0) ++zeros; if (data[i] == 0xff) ++ones; }
        for (int i = 0; i < Page; i += 4) if (BitConverter.ToUInt32(data, i) < blocks) ++maps;
        return string.Format("{0} zero bytes, {1} ff bytes, {2} of 1024 numbers fit a map, begins {3}", zeros, ones, maps,
                             BitConverter.ToString(data, 0, 32).Replace("-", ""));
    }

    class Save {
        public uint Slot, Roots;
        public ulong Generation, Pages, Blocks;
        public uint[] RootBlock, RootCrc, LeafBlock, LeafCrc;
        public uint[][] Map;
        public int Bad;
    }

    static Save Open(uint slot) {
        byte[] b = new byte[Page];
        if (!Read(slot, b, Page)) return null;
        string magic = Encoding.ASCII.GetString(b, 0, 8);
        Save s = new Save();
        s.Slot = slot;
        s.Generation = BitConverter.ToUInt64(b, 8);
        s.Pages = BitConverter.ToUInt64(b, 16);
        s.Blocks = BitConverter.ToUInt64(b, 24);
        s.Roots = BitConverter.ToUInt32(b, 64);
        uint crc = BitConverter.ToUInt32(b, 72 + 500 * 8 + 4), real = Crc(b, 72 + 500 * 8 + 4);
        bool good = magic == "YOGASUP1" && crc == real && s.Blocks == blocks && s.Roots <= 500 && s.Generation % 2 == slot - 1;
        Say("slot {0}: magic {1}, save {2}, {3} pages, {4} blocks, {5} roots, crc {6:x8} real {7:x8}: {8}", slot,
            magic.Replace('\0', '.'), s.Generation, s.Pages, s.Blocks, s.Roots, crc, real, good ? "good" : "BAD");
        if (!good) { Say("  {0}", Look(b)); return null; }
        s.RootBlock = new uint[s.Roots];
        s.RootCrc = new uint[s.Roots];
        for (int i = 0; i < s.Roots; ++i) {
            s.RootBlock[i] = BitConverter.ToUInt32(b, 72 + i * 8);
            s.RootCrc[i] = BitConverter.ToUInt32(b, 76 + i * 8);
        }
        return s;
    }

    static bool Claim(Save s, Dictionary<uint, long> owner, uint block, long who, string what) {
        if (block < First || block >= blocks) {
            if (++s.Bad <= 200) Say("  {0}: block {1} is outside the file", what, block);
            return false;
        }
        long other;
        if (owner.TryGetValue(block, out other)) {
            if (++s.Bad <= 200) Say("  {0}: block {1} is used twice, first by {2} page {3}", what, block, other >> 32, other & 0xffffffff);
            return false;
        }
        owner[block] = who;
        return true;
    }

    // Everything a save reaches. known: the checksums of the other save's maps, to tell an old map from garbage.
    static Dictionary<uint, long> Walk(Save s, Dictionary<uint, string> known, Dictionary<uint, string> mine) {
        Dictionary<uint, long> owner = new Dictionary<uint, long>();
        byte[] b = new byte[Page];
        uint leaves = (uint)((s.Pages + 1023) / 1024), used = 0, data = 0;
        s.LeafBlock = new uint[s.Roots * 512];
        s.LeafCrc = new uint[s.Roots * 512];
        s.Map = new uint[s.Roots * 512][];
        Say("save {0}:", s.Generation);
        for (uint r = 0; r < s.Roots; ++r) {
            if (s.RootBlock[r] == 0) continue;
            string what = "root " + r;
            if (!Claim(s, owner, s.RootBlock[r], (long)(1000000 + r) << 32, what) || !Read(s.RootBlock[r], b, Page)) { ++s.Bad; continue; }
            uint real = Crc(b, Page);
            mine[s.RootCrc[r]] = what;
            if (real != s.RootCrc[r]) {
                string old;
                Say("  {0}: block {1} crc {2:x8} real {3:x8}{4}; {5}", what, s.RootBlock[r], s.RootCrc[r], real,
                    known.TryGetValue(real, out old) ? " = the other save's " + old : "", Look(b));
                ++s.Bad;
                continue;
            }
            for (uint i = 0; i < 512; ++i) {
                s.LeafBlock[r * 512 + i] = BitConverter.ToUInt32(b, (int)i * 8);
                s.LeafCrc[r * 512 + i] = BitConverter.ToUInt32(b, (int)i * 8 + 4);
            }
        }
        for (uint l = 0; l < s.LeafBlock.Length; ++l) {
            uint block = s.LeafBlock[l];
            if (block == 0) continue;
            string what = "leaf " + l;
            ++used;
            if (l >= leaves) { Say("  {0} is past the end of the disk", what); ++s.Bad; continue; }
            mine[s.LeafCrc[l]] = what;
            if (!Claim(s, owner, block, (long)l << 32 | 0xffffffff, what)) continue;
            if (!Read(block, b, Page)) { ++s.Bad; continue; }
            uint real = Crc(b, Page);
            if (real != s.LeafCrc[l]) {
                string old;
                if (++s.Bad <= 200) Say("  {0}: block {1} crc {2:x8} real {3:x8}{4}; {5}", what, block, s.LeafCrc[l], real,
                    known.TryGetValue(real, out old) ? " = the other save's " + old : "", Look(b));
                continue;
            }
            uint[] map = s.Map[l] = new uint[1024];
            for (int i = 0; i < 1024; ++i) {
                map[i] = BitConverter.ToUInt32(b, i * 4);
                if (map[i] < 2) continue;
                if (Claim(s, owner, map[i], (long)l << 32 | (uint)i, what + " page " + i)) ++data;
            }
        }
        Say("  {0} maps, {1} pages of data ({2} MB), {3} problems", used, data, data >> 8, s.Bad);
        return owner;
    }

    public static string Run(string device, string store, string backup, bool raw) {
        byte[] b = new byte[Page];
        ulong lba;
        long bytes;
        using (FileStream file = new FileStream(store, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete)) {
            bytes = file.Length;
            if (file.Read(b, 0, Page) != Page || Encoding.ASCII.GetString(b, 0, 8) != "YOGASTR1") throw new Exception("The first block of " + store + " is not as it should be.");
            lba = BitConverter.ToUInt64(b, 8);
            blocks = (uint)BitConverter.ToUInt64(b, 16);
        }
        Say("{0}: {1} bytes, {2} blocks, at sector {3} of {4}", store, bytes, blocks, lba, device);
        if (raw) {
            // GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING
            SafeFileHandle handle = CreateFileW(device, 0x80000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
            if (handle.IsInvalid) throw new Exception("Windows does not open " + device + ", error " + Marshal.GetLastWin32Error());
            drive = new FileStream(handle, FileAccess.Read, Page);
        } else drive = new FileStream(device, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, Page);
        using (drive) {
            start = (long)lba * 512;
            if (!Read(0, b, Page) || Encoding.ASCII.GetString(b, 0, 8) != "YOGASTR1" || BitConverter.ToUInt64(b, 8) != lba)
                throw new Exception("The drive does not have the file where its first block says.");
            Save[] saves = { Open(1), Open(2) };
            if (saves[0] == null || (saves[1] != null && saves[1].Generation > saves[0].Generation)) Array.Reverse(saves);
            Dictionary<uint, long> all = new Dictionary<uint, long>();
            Dictionary<uint, string>[] sums = { new Dictionary<uint, string>(), new Dictionary<uint, string>() };
            for (int i = 1; i >= 0; --i) {
                if (saves[i] == null) continue;
                foreach (uint block in Walk(saves[i], sums[1], sums[i]).Keys) all[block] = 0;
            }
            for (int i = 0; i < 2; ++i)
                Say("RESULT {0}: {1}", i == 0 ? "newest save" : "save before", saves[i] == null ? "not there" : saves[i].Bad == 0 ? "complete" : saves[i].Bad + " problems");
            if (saves[0] != null && saves[1] != null) {
                uint maps = 0, pages = 0;
                for (int l = 0; l < saves[0].Map.Length && l < saves[1].Map.Length; ++l) {
                    uint[] x = saves[0].Map[l], y = saves[1].Map[l];
                    if (x == null || y == null) continue;
                    uint before = pages;
                    for (int i = 0; i < 1024; ++i) if (x[i] != y[i]) ++pages;
                    if (pages != before) ++maps;
                }
                Say("the two differ in {0} pages of {1} maps", pages, maps);
            }
            if (!string.IsNullOrEmpty(backup)) { // PowerShell hands a $null over as ""
                all[1] = all[2] = 0;
                List<uint> order = new List<uint>(all.Keys);
                order.Sort();
                const int most = 256;
                byte[] run = new byte[most * Page];
                long written = 0;
                int unread = 0;
                using (FileStream to = new FileStream(backup + ".part", FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20)) {
                    for (int i = 0; i < order.Count;) {
                        int n = i;
                        while (n < order.Count && order[n] - order[i] < most) ++n;
                        int span = (int)(order[n - 1] - order[i]) + 1;
                        bool ok = Read(order[i], run, span * Page);
                        for (; i < n; ++i) {
                            int at = 0;
                            uint block = order[i];
                            if (ok) at = (int)(block - order[n - 1] + (uint)span - 1) * Page;
                            else if (!Read(block, run, Page)) { ++unread; continue; }
                            to.Write(BitConverter.GetBytes(block), 0, 4);
                            to.Write(run, at, Page);
                            ++written;
                        }
                    }
                    to.Flush(true);
                }
                if (File.Exists(backup)) File.Delete(backup);
                File.Move(backup + ".part", backup);
                Say("copied {0} blocks ({1} MB) to {2}, {3} could not be read", written, written >> 8, backup, unread);
            }
        }
        return report.ToString();
    }
}
'@

$backup = ''
if (-not $Copy -or $NoBackup) { Write-Output 'Checking what macOS saved...' } else {
    Write-Output 'Checking what macOS saved, and copying it to this computer. This can take 10 minutes...'
    $backup = Join-Path $Output 'mac-data-backup.bin'
}
$text = [MacData]::Run($Device, $Store, $backup, $Device.StartsWith('\\.\'))
$path = Join-Path $Output 'mac-data-check.txt'
[IO.File]::WriteAllText($path, $text)
$text -split "`r`n" | Where-Object { $_ -match '^(RESULT|copied)' }
Write-Output "Done. The details are in $path."
