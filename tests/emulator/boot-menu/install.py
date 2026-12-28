#!/usr/bin/env python3
"""Test tools/install-internal.ps1 on image files, with stand-ins for Windows' commands (fake-windows.ps1). Nothing here touches a real drive.

    install.py --menu UniXNU.efi --loader XnuTest.efi --format FOLDER --work DIR [CASE ...]

FOLDER is a checkout with the internal drive's format: package/a14-nvme/A14Partition.h, the kernel's own reader, and
tests/emulator/internal-image.py, which makes a drive that macOS has started from. The menu and the loader are those of run.py.

Needs pwsh and sgdisk besides what run.py needs.
"""
import argparse, hashlib, importlib.util, itertools, json, os, re, shutil, struct, subprocess, time, uuid, zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE.parents[2] / 'tools/install-internal.ps1'
MIB, GIB, PAGE = 1 << 20, 1 << 30, 4096
MAC_TYPE = '41313443-4D41-434F-8053-556E69584E55'
SECTORS = 1000215216    # the A14's 512 GB drive
# A drive like the A14's: 11 small partitions of the firmware, then the ones of Windows. The sizes are examples.
LAPTOP = [*[('97745aba-135a-44c3-9adc-05616173c24c', 76 if i else 80, f'firmware {i}') for i in range(11)], ('C12A7328-F81F-11D2-BA4B-00A0C93EC93B', 260, 'EFI'),
          ('E3C9E316-0B5C-4DB8-817D-F92DF00215AE', 16, 'reserved'), ('EBD0A0A2-B9E5-4433-87C0-68B6B72699C7', 480000, 'C'),
          ('DE94BBA4-06D1-4D40-A16A-BFD50179D6AC', 1000, 'recovery'), ('DE94BBA4-06D1-4D40-A16A-BFD50179D6AC', 260, 'recovery')]
EFI, C, RECOVERY = 11, 13, 14
# What changes the computer. The script may use these only in the steps, which begin with the lock; everything else it calls only asks.
CHANGES = 'Format-Volume New-Partition Remove-Partition Resize-Partition Set-Partition fsutil.exe powercfg.exe vssadmin.exe Set-CimInstance Remove-CimInstance New-CimInstance'.split()

# The names of all commands and methods that a script calls, without its own functions.
CALLS = r'''param([string]$Script)
$tree = [Management.Automation.Language.Parser]::ParseFile($Script, [ref]$null, [ref]$null)
$own = $tree.FindAll({ $args[0] -is [Management.Automation.Language.FunctionDefinitionAst] }, $true).Name
foreach ($call in $tree.FindAll({ $args[0] -is [Management.Automation.Language.CommandAst] }, $true)) {
    $name = $call.GetCommandName(); if (-not $name) { "UNKNOWN:$($call.Extent.StartLineNumber)" } elseif ($name -notin $own) { $name }
}
foreach ($call in $tree.FindAll({ $args[0] -is [Management.Automation.Language.InvokeMemberExpressionAst] }, $true)) { ".$($call.Member.Value)" }
if ($tree.FindAll({ $args[0] -is [Management.Automation.Language.FileRedirectionAst] }, $true)) { 'REDIRECTION' }
'''

READER = r'''
#include "A14Partition.h"
#include <cstdio>
#include <unistd.h>
#include <fcntl.h>
int main(int, char **v) {
    int fd = open(v[1], O_RDONLY); uint8_t page[4096]; a14::MacPartition m;
    int step = m.find(v[2], uint64_t(lseek(fd, 0, SEEK_END)) / 512, 512, page, [&](uint64_t at, uint8_t *to, uint32_t n) { return pread(fd, to, n, at) == n; });
    printf("%d", step);
    for (int i = 0; i < a14::kAreas; ++i) printf(" %llu %llu %llu", (unsigned long long)m.area[i].first, (unsigned long long)m.area[i].bytes, (unsigned long long)m.used[i]);
}
'''


def pwsh(*args):
    done = subprocess.run(['pwsh', '-NoProfile', '-File', *map(str, args)], capture_output=True, text=True)
    assert done.returncode == 0, re.sub(r'\x1b\[[0-9;]*m', '', done.stdout + done.stderr)
    return done.stdout


def first_disk_file():
    """A first disk of 64 GiB in the kernel's form with stretches, and the name that the kernel gives it: zero pages inside a stretch do not count."""
    page = lambda n: hashlib.shake_128(b'disk %d' % n).digest(PAGE)
    stretches = [(0, [page(0), bytes(PAGE), page(2)]), (397, [page(397)]), ((40 << 30) // PAGE, [bytes(PAGE), page(9)])]
    data = struct.pack('<8sQQQ', b'DBRDISK1', 0, 64 << 30, len(stretches))
    data += b''.join(struct.pack('<QQ', at * PAGE, len(pages) * PAGE) for at, pages in stretches) + b''.join(b''.join(pages) for _, pages in stretches)
    named = b'SHNGSEED2' + struct.pack('<Q', 64 << 30)
    named += b''.join(struct.pack('<Q', at + i) + p for at, pages in stretches for i, p in enumerate(pages) if p.strip(b'\0'))
    return data, hashlib.sha256(named).digest()


def digest(path, skip=(0, 0)):
    """The content of a file with holes, without the bytes from skip[0] to skip[1]. Holes and zeros are the same."""
    total = hashlib.sha256()
    with open(path, 'rb') as data:
        end, at = os.fstat(data.fileno()).st_size, 0
        while at < end:
            try:
                at = os.lseek(data.fileno(), at, os.SEEK_DATA) // PAGE * PAGE
            except OSError:
                break
            piece = bytearray(os.pread(data.fileno(), MIB - at % MIB, at))
            for i in range(0, len(piece), PAGE):
                if piece[i:i + PAGE].strip(b'\0') and not skip[0] <= at + i < skip[1]:
                    total.update(struct.pack('<Q', at + i) + piece[i:i + PAGE])
            at += len(piece)
    return total.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name in ('--menu', '--loader', '--format', '--work'):
        parser.add_argument(name, type=Path, required=True)
    parser.add_argument('--pack', type=Path, help='only write the small files that tools/test-install.ps1 needs in Windows to this folder')
    parser.add_argument('cases', nargs='*')
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True)
    model = args.format / 'tests/emulator/internal-image.py'

    # What the USB drive has: three volumes with their header, as tools/usb-root makes them, and the two firmware files.
    media, volumes = work / 'media', []
    media.mkdir()
    for name, size in (('OS', 3 * MIB + 512 * 7), ('SystemOS', MIB), ('App', 5 * MIB)):
        (work / f'{name}.dmg').write_bytes(hashlib.shake_128(name.encode()).digest(size))
        volumes.append(work / f'{name}.dmg')
    profile = work / 'profile.toml'
    profile.write_text('[root]\n' + ''.join(f'{v.stem.lower()}_image_sha256 = "{hashlib.sha256(v.read_bytes()).hexdigest()}"\n' for v in volumes))
    spec = importlib.util.spec_from_file_location('model', model)
    made = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(made)
    header, length, places = made.root_header(volumes, {f'{v.stem.lower()}_image_sha256': hashlib.sha256(v.read_bytes()).hexdigest() for v in volumes})
    with (media / 'root-windows.img').open('wb') as root:
        root.truncate(length)
        root.write(header)
        for offset, path in places:
            root.seek(offset)
            root.write(path.read_bytes())
    code = hashlib.shake_128(b'adsp').digest(5 * PAGE)
    adsp = struct.pack('<8sIIII', b'A14ADSP1', 2 * PAGE, 3 * PAGE, zlib.crc32(code), 1).ljust(32, b'\0') + b'\1' * 60 + bytes(PAGE - 92) + code    # marks, settings, and where the USB drive has another file
    zap = (b'\x7fELF\1' + bytes(5000)).ljust(16380, b'\0') + struct.pack('<I', 5005)

    def bundle(name, kernel=b'', change=None):
        folder = work / name
        payloads = folder / 'esp/EFI/UniXNU/Payloads'
        payloads.mkdir(parents=True)
        files = {n: n.encode() for n in ('kernel.macho.adt', 'kernel.macho.trustcache', 'kernel.macho.crypto-hmac.json', 'kernel.macho.vroot',
                                         'scratch-data.img', 'kernel.macho.gpuaddon')}
        files['scratch-data.img'] = first_disk_file()[0]
        # The marker lies across the end of the script's first buffer of 1 MiB.
        files |= {'DarwinBoot.efi': args.loader.read_bytes(), 'kernel.macho': bytes(MIB - 9) + kernel + bytes(99)}
        files |= change or {}
        for n, data in files.items():
            (payloads / n).write_bytes(data)
        (folder / 'manifest.json').write_text(json.dumps(
            {'boot_args': '-v serial=3 yoga-usb-root=1', 'sha256': {f'esp/EFI/UniXNU/Payloads/{n}': hashlib.sha256(d).hexdigest() for n, d in files.items()}}))
        return folder
    good = bundle('bundle', b'A14-NVME-WRITE-EMULATOR-ONLY')
    old = bundle('old-bundle')
    both = bundle('both-bundle', b'A14-NVME-WRITE-EMULATOR-ONLY A14-NVME-WRITE-LAPTOP')

    def make_model(image, *more):
        subprocess.run(['python3', model, 'make', image, *more], check=True, stdout=subprocess.DEVNULL)

    def laptop_image(path):
        """The A14's drive with something to lose in every partition."""
        with path.open('wb') as image:
            image.truncate(SECTORS * 512)
        command, at, places = ['sgdisk', '-a', '1'], 2048, []
        for i, (kind, size, name) in enumerate(LAPTOP, 1):
            command += ['-n', f'{i}:{at}:{at + size * 2048 - 1}', '-t', f'{i}:{kind}', '-c', f'{i}:{name}']
            places.append((at * 512, size * MIB))
            at += size * 2048
        subprocess.run([*command, path], check=True, stdout=subprocess.DEVNULL)
        noise = hashlib.shake_128(b'not ours').digest(PAGE)
        with path.open('r+b') as image:
            for first, size in places:
                for offset in {0, size - PAGE} if name != 'C' else {0}:
                    image.seek(first + offset)
                    image.write(noise)
        subprocess.run(['dd', f'if={work}/windows.fat', f'of={path}', 'bs=1M', f'seek={places[EFI][0] // MIB}', 'conv=notrunc,sparse'], check=True,
                       stderr=subprocess.DEVNULL)
        return places

    spec = importlib.util.spec_from_file_location('menu', HERE / 'run.py')
    menu = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(menu)
    menu.compile_efi(HERE / 'windows-stand-in.c', work / 'probe.efi')
    menu.compile_efi(HERE / 'boot-options.c', work / 'setup.efi')
    menu.fat(work / 'windows.fat', 260, {'EFI/Microsoft/Boot/bootmgfw.efi': work / 'probe.efi', 'EFI/Boot/bootaa64.efi': work / 'probe.efi'})
    places = laptop_image(work / 'laptop.img')
    c_start, recovery = places[C][0], places[RECOVERY][0]
    counter = itertools.count()
    full = work / 'media-full'
    shutil.copytree(media, full)
    (full / 'a14-adsp.bin').write_bytes(adsp)
    (full / 'a14-zap.bin').write_bytes(zap)

    def saved_files():
        '''A small mac-data.bin with one whole save.'''
        saved = bytearray((hashlib.shake_128(b'saved').digest(PAGE) * 4000))
        saved[:3 * PAGE] = bytes(3 * PAGE)
        struct.pack_into('<8sQQ', saved, 0, b'YOGASTR1', 12345, len(saved) // PAGE)
        struct.pack_into('<8sQQQ32sI', saved, PAGE, b'YOGASUP1', 6, 1 << 24, len(saved) // PAGE, first_disk_file()[1], 1)
        struct.pack_into('<I', saved, PAGE + 4076, zlib.crc32(saved[PAGE:PAGE + 4076]))
        return saved

    if args.pack:
        # Made-up files in the real forms. The kernels are no kernels: they only have the text that the installer asks for on a real laptop.
        args.pack.mkdir(parents=True)
        shutil.copytree(full, args.pack / 'media')
        (args.pack / 'media/mac-data.bin').write_bytes(saved_files())
        for number in ('1', '2'):
            shutil.copytree(bundle(f'test-{number}', b'A14-NVME-WRITE-LAPTOP version ' + number.encode()), args.pack / f'bundle-{number}')
        shutil.copy(args.menu, args.pack / 'menu.efi')
        (args.pack / 'firmware').mkdir()
        menu.PARTS = [None] * EFI + [(LAPTOP[EFI][0], uuid.UUID(int=14), places[EFI][0] // MIB, 260, '')]
        (args.pack / 'firmware/Boot0000').write_bytes(menu.option(EFI, menu.WINDOWS, 'Windows Boot Manager'))
        (args.pack / 'firmware/BootOrder').write_bytes(b'\0\0')
        for name in ('install-internal.ps1', 'move-table.ps1', 'boot-menu.toml', 'test-install.ps1'):
            shutil.copy(SCRIPT.with_name(name), args.pack / name)
        return

    class Laptop:
        """One laptop: its drive, its firmware's variables and Windows' folder for programs' data."""

        def __init__(self, name):
            self.folder = work / f'laptop-{name}'
            self.image, self.firmware = self.folder / 'drive.img', self.folder / 'firmware'
            self.firmware.mkdir(parents=True)
            subprocess.run(['cp', '--sparse=always', work / 'laptop.img', self.image], check=True)
            info = subprocess.run(['sgdisk', '-i', str(EFI + 1), self.image], check=True, capture_output=True, text=True).stdout
            menu.PARTS = [None] * EFI + [(LAPTOP[EFI][0], uuid.UUID(re.search(r'unique GUID: (\S+)', info)[1]), places[EFI][0] // MIB, 260, '')]
            (self.firmware / 'Boot0000').write_bytes(menu.option(EFI, menu.WINDOWS, 'Windows Boot Manager'))
            (self.firmware / 'BootOrder').write_bytes(b'\0\0')

        def run(self, laptop=None, broken=None, locked=False, **arguments):
            seam = {} if locked else dict(Image=str(self.image), Firmware=str(self.firmware))
            if 'Do' in arguments:
                arguments.setdefault('WindowsCanBeReplaced', True)
            return dict(Image=str(self.image), Folder=str(self.folder), Laptop=laptop, Break=broken, Arguments=seam | arguments)

        def look(self, laptop=None, **arguments):
            seam = dict(Image=str(self.image), Firmware=str(self.firmware))
            return dict(Image=str(self.image), Folder=str(self.folder), Laptop=laptop, Break=None, Arguments=seam | arguments)

        def files(self, media=full, bundle=good, menu_file=args.menu, **more):
            return self.run(Do='Files', Media=str(media), Bundle=str(bundle), Menu=str(menu_file), **more)

        def variables(self):
            return {p.name: p.read_bytes() for p in self.firmware.iterdir()}

        def all(self):
            return [self.run(Do='Shrink'), self.run(Do='Partitions'), self.files(), self.run(Do='SaveFiles'), self.run(Do='TryMenu'), self.run(Do='MenuFirst')]

    def play(*runs, script=SCRIPT):
        path = work / f'runs-{next(counter)}.json'
        path.write_text(json.dumps(runs))
        done = json.loads(pwsh(HERE / 'fake-windows.ps1', script, path))
        return done if isinstance(done, list) else [done]

    def first_disk(name, wanted):
        data = bytearray((work / 'setup.efi').read_bytes())
        blob = b''.join(n.encode().ljust(10, b'\0') + struct.pack('<H', len(v)) + v for n, v in wanted.items()) + b'\0'
        at = data.index(b'BOOT-OPTIONS-GO-HERE')
        data[at:at + len(blob)] = blob
        (work / f'{name}.efi').write_bytes(data)
        menu.fat(work / f'{name}.img', 64, {'EFI/BOOT/BOOTAA64.EFI': work / f'{name}.efi'})
        return work / f'{name}.img'

    def put_boot_files(laptop, boot):
        folder, fat = next(laptop.folder.glob('volume-*')), laptop.folder / 'boot.fat'
        menu.fat(fat, 1024, {p.relative_to(folder).as_posix(): p for p in folder.rglob('*') if p.is_file()})
        subprocess.run(['dd', f'if={fat}', f'of={laptop.image}', 'bs=1M', f'seek={boot // MIB}', 'conv=notrunc,sparse'], check=True, stderr=subprocess.DEVNULL)

    def works(results):
        for result in results:
            assert not result['Failed'], result['Said']
        return results

    def planned(text):
        size, boot, boot_size, mac, mac_size = map(int, re.search(
            r'new size (\d+) bytes\n.*at byte (\d+), size (\d+)\n.*at byte (\d+), size (\d+)', text).groups())
        assert c_start + size == boot and boot + boot_size == mac and mac + mac_size == recovery and boot_size == GIB and not mac % MIB and not size % MIB
        return size, boot, mac, mac_size

    def way_to_shrink(name, script):
        '''Restore points, the page file, the table of files and C:, in their order and back, each also broken off. A stand-in takes the place of
        move-table.ps1, which needs a real NTFS volume.'''
        folder = work / f'steps-{name}'
        folder.mkdir()
        (folder / 'script.ps1').write_text(script.read_text())
        (folder / 'move-table.ps1').write_text('''param([string]$Drive, [double]$LimitGB, [switch]$Do)
$moved = "$($fake.Folder)/moved"
if ($Do) { $fake.Calls += 'move-table'; Set-Content $moved $LimitGB; "moved $Drive $LimitGB" } elseif (-not (Test-Path $moved)) { 'BEHIND 93 MB' }
''')
        go = lambda *runs: play(*runs, script=folder / 'script.ps1')
        for kind, more in dict(automatic={}, fixed=dict(Automatic=False, PageFiles=[dict(Name=r'c:\pagefile.sys', InitialSize=4096, MaximumSize=8192)])).items():
            def settings(laptop):
                files, auto = laptop.folder / 'windows-files.json', laptop.folder / 'windows-automatic.json'
                return json.loads(auto.read_text())[0] if auto.exists() else not more, json.loads(files.read_text()) if files.exists() else more.get('PageFiles', [])
            was = (not more, more.get('PageFiles', []))
            laptop = Laptop(f'{name}-{kind}')
            stuck = more | dict(Points=['C', 'D', 'C'], Smallest=400 * GIB, Blocker=r'\System Volume Information\{1}::$DATA')
            before, variables = digest(laptop.image), laptop.variables()
            said = works(go(laptop.look(stuck), laptop.run(stuck, Do='RestorePoints'), laptop.run(stuck, Do='PageFile'), laptop.look(stuck | dict(PagesInUse=True)),
                            laptop.look(stuck), laptop.run(stuck, Do='Table'), laptop.look(stuck)))
            assert 'enough: -Do RestorePoints (2 of them), then -Do PageFile and a restart, then -Do Table, then -Do Shrink' in said[0]['Said'], said[0]
            assert not any(said[i]['Calls'] for i in (0, 3, 4, 6)), said
            assert '/for=C: /all /quiet' in said[1]['Said'] and '2 restore points are deleted' in said[1]['Said']
            assert json.loads((laptop.folder / 'windows-points.json').read_text()) == ['D'] and settings(laptop) == (False, [])
            assert 'enough: a restart, which ends' in said[3]['Said'] and 'enough: -Do Table, then' in said[4]['Said'] and 'To make C:' not in said[6]['Said'], said
            limit = float((laptop.folder / 'moved').read_text())
            assert digest(laptop.image) == before
            said = go(laptop.run(stuck, Do='RestorePoints'), laptop.run(stuck, Do='PageFile'), laptop.run(stuck, Do='Shrink'), laptop.run(more, Do='Shrink'))
            assert [r['Failed'] for r in said] == [True] * 3 + [False] and not any(r['Calls'] for r in said[:3]) and 'page file is still off' in said[3]['Said'], said
            size = json.loads((laptop.folder / 'A14 macOS/install.json').read_text())['WindowsSize']
            assert abs(size / GIB - 1 - limit) < 0.01, (size, limit)
            info = subprocess.run(['sgdisk', '-i', str(C + 1), laptop.image], check=True, capture_output=True, text=True).stdout
            assert int(re.search(r'Partition size: (\d+)', info)[1]) * 512 == size
            said = go(laptop.look(more), laptop.run(more, Undo='PageFile'), laptop.run(more, Undo='PageFile'), laptop.run(more, Undo='Shrink'))
            assert [r['Failed'] for r in said] == [False, False, True, False] and settings(laptop) == was, said
            assert digest(laptop.image) == before and laptop.variables() == variables
            # Each command broken off, before and after it worked: taking it back always gives what was there.
            for command in ['Set-CimInstance'] + ['Remove-CimInstance'] * bool(more):
                for when in ('before', 'after'):
                    half = Laptop(f'{name}-{kind}-{command}-{when}')
                    said = go(half.run(stuck, broken=dict(Command=command, Call=1, When=when), Do='PageFile'), half.run(stuck, Undo='PageFile'))
                    assert [r['Failed'] for r in said] == [True, False] and settings(half) == was, said
        return folder / 'script.ps1'

    def checks():
        """The checks on simulated laptops. Without a step the script changes nothing, and in Windows no step runs."""
        laptop = Laptop('checks')
        before, variables = digest(laptop.image), laptop.variables()
        fine = dict(good={}, protected=dict(Protection='On'), unknown_secure=dict(Secure=None), no_battery=dict(Battery=None))
        wrong = dict(other_model=(dict(Model='Vivobook'), 'not a Zenbook'), usb_disk=(dict(Bus='USB'), 'does not know'), mbr=(dict(Style='MBR'), 'does not know'),
                     sick=(dict(Health='Warning'), 'reports a problem'), refs=(dict(Fs='ReFS'), 'not NTFS'), blocks=(dict(Block=4096), 'not 512'),
                     encrypting=(dict(Lock='EncryptionInProgress'), 'still working'), secure=(dict(Secure=True), 'Secure Boot is on'),
                     battery=(dict(Battery=1), 'on its battery'), full=(dict(Used=316 * GIB), 'clear 124 GB'),
                     journal=(dict(Smallest=400 * GIB, Blocker=r'\$Extend\$UsnJrnl:$J:$DATA'), '-Do Journal'),
                     hibernation=(dict(Smallest=400 * GIB, Blocker=r'\hiberfil.sys::$DATA'), '-Do Hibernation'),
                     pages=(dict(Smallest=400 * GIB, Blocker=r'\pagefile.sys::$DATA'), '-Do PageFile'),
                     restore=(dict(Smallest=400 * GIB, Blocker=r'\System Volume Information\{1}::$DATA'), '-Do RestorePoints'),
                     table=(dict(Smallest=400 * GIB, Blocker=r'\$Mft::$DATA'), '-Do Table'),
                     other=(dict(Smallest=400 * GIB, Blocker=r'\Games\big file.bin::$DATA'), r'way: \\Games\\big file.bin'),
                     unknown=(dict(Smallest=400 * GIB), 'does not say which'))
        said = play(*[laptop.look(change) for change in fine.values()], laptop.look(MacGB=120), *[laptop.look(change) for change, _ in wrong.values()])
        for result, size in zip(works(said), [235] * len(fine) + [120]):
            assert 'NO  ' not in result['Said'] and result['Said'].endswith('Nothing on this computer was changed.'), result['Said']
            assert planned(result['Said'])[3] == size * GIB
        assert 'recovery key somewhere' in said[1]['Said'] and 'does not say whether Secure Boot' in said[2]['Said']
        for (name, (_, reason)), result in zip(wrong.items(), said[len(fine) + 1:]):
            assert re.search(f'^NO .*{reason}', result['Said'], re.M) and 'would not start' in result['Said'], (name, result['Said'])
        other, lost = Laptop('checks-table'), Laptop('checks-entry')
        with other.image.open('r+b') as data:
            data.seek(1024 + 40)
            data.write(b'\7')
        (lost.firmware / 'Boot0000').write_bytes(menu.option(EFI, menu.WINDOWS, 'Windows Boot Manager', 0))
        for bad, reason in ((other, 'table is damaged'), (lost, 'no entry for Windows')):
            result = play(bad.look())[0]
            assert re.search(f'^NO .*{reason}', result['Said'], re.M), result
        refused = play(laptop.run(Do='Shrink', WindowsCanBeReplaced=False), laptop.run(dict(Battery=1), Do='Shrink'), laptop.run(dict(Protection='On'), Do='Shrink'),
                       laptop.run(locked=True, Do='Shrink'), laptop.run(locked=True, Undo='All'), laptop.look(EraseMacData=True),
                       laptop.run(Do='Partitions'), laptop.files(), laptop.run(Do='TryMenu'), laptop.run(Do='SaveFiles'), laptop.run(Do='MenuFirst'), laptop.run(Do='Journal'), laptop.run(Do='Hibernation'),
                       *[laptop.run(Undo=step) for step in ('Shrink', 'Partitions', 'Files', 'TryMenu', 'SaveFiles', 'MenuFirst')],
                       *[laptop.run(Do='Shrink') | dict(Arguments=dict(Do='Shrink', WindowsCanBeReplaced=True, Image=name, Firmware=str(laptop.firmware)))
                         for name in (r'\\.\PhysicalDrive0', '/dev/zero', '//?/GLOBALROOT/Device/Harddisk0')])
        for result in refused:
            assert result['Failed'] and not result['Calls'], result
        # Every one of these leaves everything as it was.
        assert digest(laptop.image) == before and laptop.variables() == variables and not (laptop.folder / 'A14 macOS').exists()

        # The lock itself: it is the first thing before any step, and Windows' answer to its question is never "Unix".
        text = SCRIPT.read_text()
        lock = text[text.index('function Assert-Allowed'):]
        lock = lock[:lock.index('\n}\n')]
        # In Windows it asks what the drive is by the command's full name, which test-install.ps1 cannot take over, and wants the firmware's stand-in.
        assert "if ([Environment]::OSVersion.Platform -eq 'Unix') {" in lock and "$disk = if ($Firmware) { Storage\\Get-Disk -Number" in lock
        assert "if (-not $disk -or \"$($disk.BusType)\" -ne 'File Backed Virtual' -or $disk.IsBoot -or $disk.IsSystem) {\n        throw" in lock
        assert 'function Open-Drive($Table, [bool]$Write) {\n    if ($Write) { Assert-Allowed }\n' in text
        main_part = text[text.index('if ($Do -and $Undo)'):]
        assert main_part.index('if ($Do -or $Undo) { Assert-Allowed }') < main_part.index('$state = Get-State')
        for command in CHANGES + ['SetVariable(', 'Open-Drive $Table $true', 'WriteAllBytes']:
            for hit in re.finditer(re.escape(command), text):
                start = text.rfind('\nfunction ', 0, hit.start())
                name = text[start:].split()[1].split('(')[0]
                assert name.startswith(('Step-', 'Undo-', 'Set-FirmwareVariable', 'Install', 'Save-Table', 'Reset-Marks')) or text[text.rfind('\n', 0, hit.start()) + 1] in '#n' or \
                    'public static' in text[text.rfind('\n', 0, hit.start()):hit.end()], (command, name)
        assert not re.search(r'Invoke-|Start-Process|New-Service', text)
        return f'{len(fine) + 1} plans right, {len(wrong) + 2} problems named, {len(refused)} steps refused without a change'

    def laptop_scripts():
        """The scripts for the first looks at a real laptop: what they can call at all, what they say, and that the check changes nothing."""
        subprocess.run(['python3', HERE.parents[2] / 'tools/make-laptop-scripts.py', work / 'scripts'], check=True)
        check, once = work / 'scripts/check-internal.ps1', work / 'scripts/once-windows.ps1'
        (work / 'calls.ps1').write_text(CALLS)
        calls = {script: set(pwsh(work / 'calls.ps1', script).split()) for script in (check, once)}
        helper = {script: set(re.findall(r'static extern \S+ (\w+)\(', script.read_text())) for script in (check, once)}
        # Every command and every method by name. Whatever is new here has to be looked at.
        plain = set('''Get-BitLockerVolume Get-CimInstance Get-Disk Get-Item Get-Partition Get-PartitionSupportedSize Get-Volume Get-WinEvent
            Confirm-SecureBootUEFI Join-Path Test-Path ForEach-Object Where-Object Select-Object Sort-Object Compare-Object Group-Object New-Object Write-Output Add-Type
            .Ceiling .Clear .Contains .Copy .Crc32 .Dispose .GetBytes .GetString .GetVariable .Max .new .OpenToRead .Read .ReadAllBytes .Round .Seek
            .ToInt32 .ToInt64 .ToLowerInvariant .ToString .ToUInt16 .ToUInt32 .Trim .TrimEnd'''.split())
        assert not calls[check] - plain, calls[check] - plain
        assert calls[once] - plain == {'.SetNext', '.WriteAllBytes', '.Delete', '.ToBase64String', 'Storage\\Get-Disk'}, calls[once] - plain
        reading = {'GetFirmwareEnvironmentVariableExW', 'GetCurrentProcess', 'CloseHandle', 'OpenProcessToken', 'LookupPrivilegeValueW', 'AdjustTokenPrivileges'}
        assert helper[check] == reading | {'CreateFile'} and \
            helper[once] == reading | {'SetFirmwareEnvironmentVariableExW'}, helper
        text = check.read_text()
        assert text.count('CreateFile(') == 2 and 'PhysicalDrive" + disk, 0x80000000u, 3,' in text and not re.search(r'Access\]::(?!Read,)|Mode\]::(?!Open,)', text)
        assert once.read_text().count('SetFirmwareEnvironmentVariableExW("BootNext",') == 1
        assert text.isascii() and once.read_text().isascii()    # Windows PowerShell 5 reads files without a mark in the old code page

        # The one that brings macOS's log out reads the drive and writes two files next to itself.
        reader = HERE.parents[2] / 'tools/read-internal-log.ps1'
        now = set(pwsh(work / 'calls.ps1', reader).split()) - plain
        assert now == {'.Open', '.GetFiles', '.WriteAllBytes', '.Copy'} - plain and reader.read_text().isascii(), now
        assert reader.read_text().count('CreateFile(') == 2 and 'PhysicalDrive" + disk, 0x80000000u, 3,' in reader.read_text()

        laptop = Laptop('scripts')
        stick = bytes([1, 0, 0, 0, 10, 0]) + 'A stick\0'.encode('utf-16-le') + bytes([3, 5, 6, 0, 0, 0, 0x7f, 0xff, 4, 0])
        for name, data in dict(Boot0003=stick, BootOrder=b'\0\0\3\0', BootCurrent=b'\0\0').items():
            (laptop.firmware / name).write_bytes(data)
        before, variables = digest(laptop.image), laptop.variables()
        said = play(laptop.look(), laptop.look(dict(Used=316 * GIB)), laptop.look(dict(Secure=True, Battery=1)),
                    laptop.look(dict(Smallest=400 * GIB, Blocker=r'\$Extend\$UsnJrnl:$J:$DATA')), script=check)
        assert not any(r['Failed'] or r['Calls'] for r in said), said
        good, full, bad, table = [r['Said'] for r in said]
        for line in (f'ok    Windows and the drive agree about its {len(LAPTOP)} partitions', 'note  Firmware entry 0000: Windows Boot Manager\n',
                     'note  Firmware entry 0003: A stick, on USB', 'note  This start came from entry 0000', 'note  No entry is set for the next start only',
                     'note  macOS would get 235 GB', '\n0 of the checks say NO.'):
            assert line in good, (line, good)
        assert 'clear 124 GB' in full and bad.count('NO  ') == 2 and 'list of changed files is in the way' in table, said
        assert digest(laptop.image) == before and laptop.variables() == variables and not (laptop.folder / 'A14 macOS').exists()

        ask = lambda **arguments: laptop.look(None, **arguments)
        said = play(ask(), ask(Undo=True), ask(Do=True), ask(), ask(Do=True), ask(Undo=True), ask(), dict(ask(), Arguments=dict(Do=True)), script=once)
        assert [r['Failed'] for r in said] == [False] * 4 + [True] + [False] * 2 + [True], said
        for result, words in zip(said, ('came from entry 0000, Windows', 'Nothing was set', 'set to entry 0000', 'set to entry 0000', 'already', 'as it was before',
                                        'No entry is set', 'Tests need')):
            assert words in result['Said'], (words, result)
        assert laptop.variables() == variables and digest(laptop.image) == before
        works(play(ask(Do=True), script=once))
        assert laptop.variables() == variables | {'BootNext': b'\0\0'}
        # What somebody else set stays, and without an entry for Windows nothing is set.
        (laptop.firmware / 'BootNext').write_bytes(b'\3\0')
        assert play(ask(Undo=True), script=once)[0]['Failed'] and laptop.variables()['BootNext'] == b'\3\0'
        (laptop.firmware / 'BootNext').unlink()
        (laptop.firmware / 'BootOrder').write_bytes(b'\3\0')
        assert play(ask(Do=True), script=once)[0]['Failed'] and 'BootNext' not in laptop.variables()
        # Without its lock, for the laptop whose owner agreed: the same script otherwise.
        subprocess.run(['python3', HERE.parents[2] / 'tools/make-laptop-scripts.py', work / 'agreed', '--owner-agreed-to-once'], check=True)
        agreed = work / 'agreed/once-windows.ps1'
        assert (work / 'agreed/check-internal.ps1').read_text() == text
        assert set(pwsh(work / 'calls.ps1', agreed).split()) == calls[once] - {'Storage\\Get-Disk', 'Get-Partition'}
        cut = lambda script: re.sub(r'(?s)# THE LOCK.*?\n}\n|# The owner of the laptop has agreed.*?\{ }\n', '', re.sub(r'#   once-windows.ps1 -Do .*', '', script.read_text()))
        assert cut(agreed) == cut(once) and 'function Assert-Allowed { }' in agreed.read_text()
        (laptop.firmware / 'BootOrder').write_bytes(b'\0\0\3\0')
        works(play(ask(Do=True), ask(Undo=True), script=agreed))
        assert laptop.variables() == variables

        # The script that makes C: smaller, with its lock and for the laptop whose owner agreed.
        for folder in ('scripts', 'agreed'):
            assert (work / folder / 'move-table.ps1').read_text() == (HERE.parents[2] / 'tools/move-table.ps1').read_text()
        assert (work / 'agreed/shrink-c.ps1').read_text() == (work / 'scripts/shrink-c.ps1').read_text()
        subprocess.run(['python3', HERE.parents[2] / 'tools/make-laptop-scripts.py', work / 'shrink', '--owner-agreed-to-shrink'], check=True)
        locked, free = work / 'scripts/shrink-c.ps1', work / 'shrink/shrink-c.ps1'
        assert (work / 'shrink/once-windows.ps1').read_text() == once.read_text() and (work / 'shrink/check-internal.ps1').read_text() == text
        cut = lambda script: re.sub(r'(?s)# THE LOCK.*?\n}\n|# The owner of the laptop has agreed.*?\{ }\n', '', script.read_text().replace('   LOCKED: see Assert-Allowed', ''))
        assert cut(free) == cut(locked) and 'function Assert-Allowed { }' in free.read_text() and 'function Assert-Allowed { }' not in locked.read_text()
        for script in (locked, free):
            now = set(pwsh(work / 'calls.ps1', script).split())
            assert now & set(CHANGES) == {'Resize-Partition', 'vssadmin.exe', 'Set-CimInstance', 'Remove-CimInstance', 'New-CimInstance'}, now
            assert set(re.findall(r'static extern \S+ (\w+)\(', script.read_text())) == reading | {'CreateFile'}
            extra = {n for n in now - plain - set(CHANGES) - {'Storage\\Get-Disk'} if not n.startswith('UNKNOWN:')}
            assert extra == {'Get-Content', 'ConvertFrom-Json', 'ConvertTo-Json', '.CreateDirectory', '.WriteAllBytes', '.Write', '.Flush', '.Replace', '.Move', '.Delete'}, extra
        # The installer itself: the option takes only the lock out, and no other option does.
        assert not (work / 'agreed/install-internal.ps1').exists() and not (work / 'shrink/install-internal.ps1').exists()
        subprocess.run(['python3', HERE.parents[2] / 'tools/make-laptop-scripts.py', work / 'install', '--owner-agreed-to-install'], check=True)
        made_script = work / 'install/install-internal.ps1'
        assert cut(made_script) == cut(SCRIPT) and 'function Assert-Allowed { }' in made_script.read_text()
        assert (work / 'install/shrink-c.ps1').read_text() == locked.read_text() and (work / 'install/once-windows.ps1').read_text() == once.read_text()
        refused = play(dict(laptop.look(), Arguments=dict(Do='Shrink', WindowsCanBeReplaced=True)), script=locked)[0]
        assert refused['Failed'] and 'Tests need' in refused['Said'] and not refused['Calls']
        way_to_shrink('laptop', free)
        return 'the check has only parts that read; the one start of Windows is set, seen and taken back, nothing else is touched, and it is locked; C: gets smaller and its size back'

    def blockers():
        """The two steps for what keeps C: from getting smaller run only when Windows names that file."""
        laptop = Laptop('blockers')
        journal, sleep = dict(Smallest=400 * GIB, Blocker=r'\$Extend\$UsnJrnl:$J:$DATA'), dict(Smallest=400 * GIB, Blocker=r'\hiberfil.sys::$DATA')
        said = play(laptop.run(journal, Do='Journal'), laptop.run(sleep, Do='Hibernation'), laptop.run(sleep, Undo='Hibernation'), laptop.run(journal, Undo='Journal'),
                    laptop.run(journal, Do='Hibernation'), laptop.run(sleep, Do='Journal'), laptop.run(journal, Do='Shrink'))
        works(said[:4])
        assert 'usn deletejournal /d C:' in said[0]['Said'] and '/hibernate off' in said[1]['Said'] and '/hibernate on' in said[2]['Said']
        assert all(r['Failed'] and not r['Calls'] for r in said[4:])
        way_to_shrink('installer', SCRIPT)
        return 'Journal, Hibernation, RestorePoints, PageFile and Table, with their undo'

    def same_as_model():
        """The filled partition has the areas, byte for byte, that macOS has started from in the emulator."""
        want = work / 'model.img'
        subprocess.run(['python3', model, 'make', want, '--root', *volumes, '--profile', profile], check=True, stdout=subprocess.DEVNULL)
        laptop = Laptop('model')
        works(play(laptop.run(Do='Shrink'), laptop.run(Do='Partitions'), laptop.files(media=media)))
        with want.open('rb') as a, laptop.image.open('rb') as b:
            areas, mine = made.layout(a), made.layout(b)
            assert list(areas) == list(mine)
            for name, (first, size) in areas.items():
                a.seek(first)
                b.seek(mine[name][0])
                one, two = bytearray(a.read(min(size, 16 * MIB))), bytearray(b.read(min(size, 16 * MIB)))
                # What says where they are differs: the partition's ID, the start, and the length of the store.
                for data, (at, count) in ((one, areas[name]), (two, mine[name])):
                    if name in ('store', 'reads'):
                        assert struct.unpack_from('<Q', data, 8)[0] == at // 512
                        data[8:16] = bytes(8)
                    if name == 'store':
                        assert struct.unpack_from('<Q', data, 16)[0] == count // PAGE
                        data[16:24] = bytes(8)
                    if name == 'log':
                        data[8:24] = bytes(16)
                assert one == two, name
        return 'root, log, reads and store as internal-image.py makes them'

    def whole_way():
        """All steps on the A14's partition table. The kernel's own code reads the result, the menu starts from it, and Windows still starts."""
        laptop = Laptop('whole')
        image = laptop.image
        saved = saved_files()
        (full / 'mac-data.bin').write_bytes(saved)
        plan = planned(play(laptop.look())[0]['Said'])
        size, boot, mac, mac_size = plan
        old = laptop.variables()
        outside = digest(image, (c_start + size, recovery))
        works(play(laptop.run(Do='Shrink'), laptop.run(Do='Partitions'), laptop.files(KeepMacFiles=True), laptop.run(Do='TryMenu')))

        info = subprocess.run(['sgdisk', '-v', '-i', str(len(LAPTOP) + 2), image], check=True, capture_output=True, text=True).stdout
        assert 'No problems found' in info, info
        guid = re.search(r'unique GUID: (\S+)', info)[1]
        folder = next(laptop.folder.glob('volume-*'))
        config = (folder / 'EFI/UniXNU/unixnu.toml').read_text()
        assert f'args = "-v serial=3 yoga-usb-root=1 a14-internal={guid},trial"' in config and 'title = "macOS, trial (saves nothing)"' in config and 'ARGUMENTS"' not in config and 'VERSION/' not in config
        (work / 'reader.cpp').write_text(READER)
        subprocess.run(['c++', '-std=c++17', '-I', args.format / 'package/a14-nvme', work / 'reader.cpp', '-o', work / 'reader'], check=True)
        step, *numbers = map(int, subprocess.run([work / 'reader', image, guid], check=True, capture_output=True, text=True).stdout.split())
        assert step == 0, f'the kernel would refuse the partition, step {step}'
        root, store, log, reads, sound, graphics = [numbers[i:i + 3] for i in range(0, 18, 3)]
        assert root[1] == length and store[1] > 234 * GIB and store[0] + store[1] == mac + mac_size and graphics[2] == 5005
        with image.open('rb') as data:
            read = lambda at, count: (data.seek(at), data.read(count))[1]
            assert read(sound[0], sound[1]) == adsp[:20] + bytes(4) + adsp[24:32] + b'\0' + adsp[33:36] + bytes(3) + adsp[39:64] + bytes(8) + adsp[72:] and read(graphics[0], graphics[1]) == zap
            assert read(store[0], 24) == struct.pack('<8sQQ', b'YOGASTR1', store[0] // 512, store[1] // PAGE)
            assert read(store[0] + PAGE, len(saved) - PAGE) == saved[PAGE:]    # as they were: the kernel takes a file that has grown

        # The table differs, as it has to; every other byte outside the new partitions is as it was.
        with image.open('rb') as now, (work / 'laptop.img').open('rb') as then:
            for first, count in [(0, 512), *places[:C], (c_start, PAGE), *places[C + 1:]]:
                now.seek(first)
                then.seek(first)
                assert now.read(min(count, 8 * MIB)) == then.read(min(count, 8 * MIB)), first

        put_boot_files(laptop, boot)
        now = laptop.variables()
        assert set(now) - set(old) == {'Boot0001', 'BootNext'} and now['BootOrder'] == b'\0\0\1\0'
        box = menu.Machine(work / 'machine', first_disk('try', now))
        box.start('OPTIONS written')
        text = box.start(r'UNIXNU-XNU-TEST: .* args .*\n', first_disk=image)    # the stand-in loader prints what it was given
        assert f'a14-internal={guid},trial' in text and 'timeout, booting default 0' in text, text[-3000:]
        text = box.start('PROBE done', first_disk=image)
        assert 'menu: shown' not in text, 'the menu came a second time'
        (laptop.firmware / 'BootNext').unlink()    # the firmware does that at the start
        # The trial ends: macOS's part of the drive stays as it is, and the firmware shows the menu once more.
        filled = digest(image)
        said = play(laptop.run(Do='MenuFirst'), laptop.run(Undo='SaveFiles'), laptop.run(Do='SaveFiles'), laptop.run(Do='SaveFiles'), laptop.run(Undo='SaveFiles'),
                    laptop.run(Do='SaveFiles'), laptop.run(Do='TryMenu'))
        assert [r['Failed'] for r in said] == [True, True, False, True, False, False, False] and 'saves nothing' in said[0]['Said'], said
        assert '-Do MenuFirst' in said[-1]['Said'] and digest(image) == filled and laptop.variables() == now
        assert (folder / 'EFI/UniXNU/unixnu.toml').read_text() == config.replace(',trial"', '"').replace('macOS, trial (saves nothing)', 'macOS')
        put_boot_files(laptop, boot)
        box.start('OPTIONS written', first_disk=first_disk('try-again', laptop.variables()))
        text = box.start(r'UNIXNU-XNU-TEST: .* args .*\n', first_disk=image)
        assert f'a14-internal={guid}' in text and ',trial' not in text, text[-2000:]
        (laptop.firmware / 'BootNext').unlink()
        works(play(laptop.run(Do='MenuFirst')))
        assert laptop.variables()['BootOrder'] == b'\1\0\0\0'
        box.start('OPTIONS written', first_disk=first_disk('first', laptop.variables()))
        text = box.start('PROBE done', [('menu: shown 4 entries', '2')], first_disk=image)
        assert 'boot-next: Boot0000' in text
        # Broken files on "A14 boot": Windows without a key.
        with image.open('r+b') as data:
            data.seek(boot)
            data.write(bytes(4 * MIB))
        assert 'menu: shown' not in box.start('PROBE done', first_disk=image)

        said = play(laptop.run(Undo='All'), laptop.run(Undo='All', EraseMacData=True))
        assert said[0]['Failed'] and 'files would be lost' in said[0]['Said'] or 'loses macOS' in said[0]['Said'], said[0]['Said']
        works(said[1:])
        assert laptop.variables() == {k: v for k, v in old.items()} and digest(image, (c_start + size, recovery)) == outside
        return 'menu once, then Windows, then the menu first and Windows by key; everything taken back, table and firmware as before'

    def updates():
        """A new version keeps macOS's files and the version before, which starts from the menu and by going back. A cut leaves one that starts."""
        laptop = Laptop('updates')
        mark = b'A14-NVME-WRITE-EMULATOR-ONLY\0'
        one, two, three = good, bundle('two', mark + b'two'), bundle('three', mark + b'three' + bytes(80 * MIB))
        newer = bundle('newer', mark + b'A14-STORE-FORMAT-1\0')
        ids = {b: hashlib.sha256((b / 'manifest.json').read_bytes()).hexdigest()[:8] for b in (one, two, three, newer)}
        _, boot, mac, _ = planned(play(laptop.look())[0]['Said'])
        update = lambda b, **more: laptop.run(Do='Update', Bundle=str(b), WindowsCanBeReplaced=False, **more)
        refused = play(update(two), laptop.run(Undo='Update'))
        assert all(r['Failed'] and not r['Calls'] for r in refused)
        works(play(*laptop.all()[:5]))
        folder = next(laptop.folder.glob('volume-*')) / 'EFI/UniXNU'
        with laptop.image.open('rb') as data:
            areas = made.layout(data)
        sound = areas['adsp'][0]

        def scribble():    # as macOS does: files it saved, and marks
            with laptop.image.open('r+b') as data:
                data.seek(areas['store'][0] + PAGE)
                data.write(b'\x5a' * 9 * PAGE)
                data.seek(sound + 20)
                data.write(b'\1\0\0\0')
        def installed():
            text = (folder / 'unixnu.toml').read_text()
            entries = re.findall(r'(?m)^id = "(?:macos|before)-(\w+)"', text)
            assert re.findall(r'(?m)^id = "(\w+)-\w+"', text) == re.findall(r'(?m)^entry = "(\w+)-\w+"', text) == ['macos', 'before'][:len(entries)]
            assert re.search(r'(?m)^default = "macos-(\w+)"', text)[1] == entries[0]
            # Every entry's files are whole.
            for ident in entries:
                source = next(b for b, i in ids.items() if i == ident) / 'esp/EFI/UniXNU/Payloads'
                for path in source.iterdir():
                    assert (folder / 'Payloads' / ident / path.name).read_bytes() == path.read_bytes(), (ident, path.name)
            return entries
        assert installed() == [ids[one]]
        # This version is chosen by hand, so the menu remembers it, as on a laptop in use.
        put_boot_files(laptop, boot)
        box = menu.Machine(work / 'machine-updates', first_disk('updates', laptop.variables()))
        box.start('OPTIONS written')
        works(play(laptop.run(Do='MenuFirst')))
        (laptop.firmware / 'BootNext').unlink()
        box.start('OPTIONS written', first_disk=first_disk('updates-first', laptop.variables()))
        started = r"UNIXNU-XNU-TEST: .* path '[^']*' args .*\n"
        box.start('PROBE done', [('menu: shown 4 entries', '2')], first_disk=laptop.image)
        text = box.start(started, [('menu: shown 4 entries', '1')], first_disk=laptop.image)
        assert f"menu: remember 'macos-{ids[one]}': Success" in text, text[-2000:]
        scribble()
        before = digest(laptop.image, (sound, sound + PAGE))
        works(play(update(two)))
        assert installed() == [ids[two], ids[one]] and digest(laptop.image, (sound, sound + PAGE)) == before, 'an update changed something else on the drive'
        with laptop.image.open('rb') as data:
            data.seek(sound)
            assert data.read(PAGE) == (adsp[:20] + bytes(4) + adsp[24:32] + b'\0' + adsp[33:36] + bytes(3) + adsp[39:64] + bytes(8) + adsp[72:])[:PAGE]

        put_boot_files(laptop, boot)
        text = box.start(started, first_disk=laptop.image)
        assert f"Payloads\\{ids[two]}\\kernel.macho" in text and 'timeout, booting default 0' in text, text[-2000:]
        text = box.start(started, [('menu: shown 5 entries', '3')], first_disk=laptop.image)
        assert f"Payloads\\{ids[one]}\\kernel.macho" in text, text[-2000:]
        text = box.start(started, first_disk=laptop.image)
        assert f"Payloads\\{ids[one]}\\kernel.macho" in text, 'the version before did not stay the default'

        same = lambda changed, name: bundle(name, mark, changed)
        cases = [(one, 'the version before'), (two, 'installed already'), (same({'scratch-data.img': b'x'}, 'other-seed'), 'another macOS system'),
                 (same({'kernel.macho.vroot': b'x'}, 'other-root'), 'another macOS system'), (newer, 'no way back'), (old, 'NO')]
        for (_, reason), result in zip(cases, play(*[update(b) for b, _ in cases])):
            assert result['Failed'] and reason in result['Said'], (reason, result)
        assert installed() == [ids[two], ids[one]]
        # The new version is bad: back, with a menu that changed too. After that a second time back has nowhere to go.
        said = play(laptop.run(Undo='Update'), laptop.run(Undo='Update'))
        works(said[:1])
        assert said[1]['Failed'] and installed() == [ids[one]] and not (folder / 'Payloads' / ids[two]).exists()
        put_boot_files(laptop, boot)
        text = box.start(started, first_disk=laptop.image)
        assert f"Payloads\\{ids[one]}\\kernel.macho" in text and 'timeout, booting default 0' in text, text[-2000:]
        other_menu = work / 'other-menu.efi'
        other_menu.write_bytes(args.menu.read_bytes() + b'\0')
        works(play(update(two, Menu=str(other_menu))))
        assert (folder / 'menu.efi').read_bytes() == other_menu.read_bytes()
        works(play(laptop.run(Undo='Update')))
        assert (folder / 'menu.efi').read_bytes() == args.menu.read_bytes()
        works(play(update(two)))

        # The power goes at some moment of the next update. What the menu names is whole each time, and the current version is the old or the new one.
        path, cuts = work / 'runs-cut.json', []
        path.write_text(json.dumps([update(three)]))
        saved = work / 'boot-before-cut'
        shutil.copytree(folder, saved)
        begun = time.time()
        works(play(update(three)))
        whole = time.time() - begun
        shutil.rmtree(folder)
        shutil.copytree(saved, folder)
        for wait in [whole * (0.4 + 0.05 * i) for i in range(13)]:
            running = subprocess.Popen(['pwsh', '-NoProfile', '-File', HERE / 'fake-windows.ps1', SCRIPT, path], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(wait)
            finished = running.poll() is not None
            running.kill()
            running.wait()
            now = installed()
            assert now in ([ids[two], ids[one]], [ids[two]], [ids[three], ids[two]]), now
            cuts.append(('after' if finished else 'new') if now[0] == ids[three] else 'gone' if len(now) == 1 else 'before')
            if now[0] != ids[three]:
                works(play(update(three)))    # the same command again finishes it
                assert installed() == [ids[three], ids[two]] and len(list((folder / 'Payloads').iterdir())) == 2
            shutil.rmtree(folder)
            shutil.copytree(saved, folder)
        assert 'gone' in cuts, f'no cut fell into the copying: {cuts}'
        works(play(update(newer, NoWayBack=True)))
        assert installed() == [ids[newer]]
        said = play(laptop.run(Undo='Update'), update(two))
        assert all(r['Failed'] for r in said) and 'cannot open the files' in said[1]['Said']
        return f'update, start of both versions, way back, {len(cases) + 4} refusals, {len(cuts)} cuts ({", ".join(cuts)})'

    def breaks():
        """Every command that changes something breaks off, before and right after its work. The same step again finishes it, and so does taking all back."""
        points = [(c, n, w) for c, n in (('Resize-Partition', 1), ('New-Partition', 1), ('New-Partition', 2), ('Format-Volume', 1)) for w in ('before', 'after')]

        def one(point):
            command, call, when = point
            name = f'{command}-{call}-{when}'
            step = {'Resize-Partition': 0, 'New-Partition': 1}.get(command, 2)
            broken = dict(Command=command, Call=call, When=when)
            forward, back = Laptop(name + '-on'), Laptop(name + '-back')
            before, variables = digest(back.image, (c_start + 200 * GIB, recovery)), back.variables()
            steps = forward.all()
            again = [forward.run(Undo='Shrink'), *steps] if step == 0 else steps[step:]
            on = play(*steps[:step], steps[step] | dict(Break=broken), *again)
            steps = back.all()
            off = play(*steps[:step], steps[step] | dict(Break=broken), back.run(Undo='All', EraseMacData=True))
            for results in (on, off):
                assert results[step]['Failed'] and 'BROKE OFF' in results[step]['Said'], (name, results[step])
                works(results[:step] + results[step + 1:])
            table = subprocess.run(['sgdisk', '-v', '-p', forward.image], check=True, capture_output=True, text=True).stdout
            assert 'No problems found' in table and len(re.findall(r'(?m)^ +\d+ ', table)) == len(LAPTOP) + 2 and forward.variables()['BootOrder'] == b'\1\0\0\0', (name, table)
            assert digest(back.image, (c_start + 200 * GIB, recovery)) == before and back.variables() == variables, name
            shutil.rmtree(forward.folder)
            shutil.rmtree(back.folder)
        with ThreadPoolExecutor(4) as pool:
            list(pool.map(one, points))
        return f'{len(points)} places, each finished by a second try and each taken back completely'

    def refuses():
        """What has to be right before anything is copied, and what the undo does not touch."""
        laptop = Laptop('refuses')
        works(play(laptop.run(Do='Shrink'), laptop.run(Do='Partitions')))
        before = digest(laptop.image)

        def differs(name, file, at, source=full):
            folder = work / name
            shutil.copytree(source, folder)
            data = bytearray((folder / file).read_bytes())
            data[at] ^= 1
            (folder / file).write_bytes(data)
            return folder
        short = work / 'media-short'
        short.mkdir()
        (short / 'root-windows.img').write_bytes((media / 'root-windows.img').read_bytes()[:-PAGE])
        keep = work / 'media-foreign'
        shutil.copytree(media, keep)
        foreign = bytearray(8 * PAGE)
        struct.pack_into('<8sQQ', foreign, 0, b'YOGASTR1', 1, 8)
        struct.pack_into('<8sQQQ32sI', foreign, PAGE, b'YOGASUP1', 6, 1 << 24, 8, b'x' * 32, 1)
        struct.pack_into('<I', foreign, PAGE + 4076, zlib.crc32(foreign[PAGE:PAGE + 4076]))
        (keep / 'mac-data.bin').write_bytes(foreign)
        cases = [('is damaged', dict(media=differs('bad-header', 'root-windows.img', 40))), ('not complete', dict(media=short)),
                 ('adsp.bin is damaged', dict(media=differs('bad-adsp', 'a14-adsp.bin', PAGE + 7))), ('zap.bin is damaged', dict(media=differs('bad-zap', 'a14-zap.bin', 16383))),
                 ('it only reads there', dict(bundle=old)), ('cannot be right', dict(bundle=both)),
                 ('damaged', dict(bundle=differs('bad-bundle', 'esp/EFI/UniXNU/Payloads/kernel.macho', 5, good))),
                 ('is not the boot menu', dict(menu_file=args.loader)), ('another version', dict(media=keep, KeepMacFiles=True)),
                 ('no files that macOS saved', dict(media=differs('bad-saves', 'mac-data.bin', PAGE + 40, keep), KeepMacFiles=True))]
        for (reason, change), result in zip(cases, play(*[laptop.files(**change) for _, change in cases])):
            assert result['Failed'] and reason in result['Said'] and not result['Calls'], (reason, result)
        assert digest(laptop.image) == before, 'a refusal changed the drive'
        # A volume that arrives damaged leaves no header behind, so the kernel does not take it, and the menu is not added.
        said = play(laptop.files(media=differs('bad-volume', 'root-windows.img', 2 * MIB)), laptop.run(Do='TryMenu'), laptop.files(), laptop.files(),
                    laptop.run(Undo='Partitions'), laptop.files(EraseMacData=True), laptop.run(Do='TryMenu'), laptop.run(Undo='Partitions', EraseMacData=True),
                    laptop.run(Undo='Shrink'), laptop.run(Do='Shrink'))
        wanted = ['did not arrive', '-Do Files comes first', None, 'macOS is there already', 'files would be lost', None, None, '-Undo TryMenu comes first',
                  '-Undo Partitions comes first', 'smaller already']
        for reason, result in zip(wanted, said):
            assert (reason in result['Said'] and result['Failed']) if reason else not result['Failed'], (reason, result)
        # Someone else's entry in place of ours, and someone else's partition in our space.
        (laptop.firmware / 'Boot0001').write_bytes((laptop.firmware / 'Boot0000').read_bytes())
        assert 'belongs to something else' in play(laptop.run(Undo='TryMenu'))[0]['Said']
        other = Laptop('refuses-2')
        works(play(other.run(Do='Shrink')))
        _, boot, _, _ = planned(play(Laptop('refuses-3').look())[0]['Said'])
        subprocess.run(['sgdisk', '-a', '1', '-n', f'0:{boot // 512 + 2048}:{boot // 512 + 4095}', other.image], check=True, stdout=subprocess.DEVNULL)
        before = digest(other.image)
        said = play(other.run(Do='Partitions'), other.run(Undo='Partitions'), other.run(Undo='Shrink'))
        assert all(r['Failed'] and not r['Calls'] for r in said) and digest(other.image) == before, said
        return f'{len(cases) + 12} refusals'

    cases = [checks, laptop_scripts, blockers, same_as_model, whole_way, updates, breaks, refuses]
    chosen = [c for c in cases if not args.cases or c.__name__ in args.cases]
    failed = 0
    with ThreadPoolExecutor(4) as pool:
        for case, result in [(c, pool.submit(c)) for c in chosen]:
            try:
                print(f'PASS {case.__name__}: {result.result()}', flush=True)
            except (AssertionError, subprocess.CalledProcessError) as error:
                failed += 1
                print(f'FAIL {case.__name__}: {error}', flush=True)
    print(f'install: {"FAIL" if failed else "PASS"}, {len(chosen)} cases')
    raise SystemExit(bool(failed))


if __name__ == '__main__':
    main()
