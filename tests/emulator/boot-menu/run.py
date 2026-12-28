#!/usr/bin/env python3
"""Test the boot menu for Windows and macOS in QEMU: a disk laid out like the laptop's, a TPM, and a USB rescue drive.

    run.py --menu UniXNU.efi --loader XnuTest.efi [--old-menu BOOTAA64.EFI] --work DIR [CASE ...]

Windows itself is not in it. A program that prints the TPM's registers stands in for its boot manager, in the same place and
behind the same kind of boot option. BitLocker's key is bound to registers 0, 2, 4 and 11 while Secure Boot is off, or to 7 and
11 while it is on. If they are the same through the menu as straight from the firmware, BitLocker sees no difference.

Needs qemu-system-arm, qemu-efi-aarch64, swtpm, mtools, dosfstools, clang and lld.
"""
import argparse, json, re, shutil, socket, struct, subprocess, sys, time, uuid, zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
MIB = 1024 * 1024
FIRMWARE = Path('/usr/share/AAVMF')
ESP = 'c12a7328-f81f-11d2-ba4b-00a0c93ec93b'
BASIC = 'ebd0a0a2-b9e5-4433-87c0-68b6b72699c7'
WINDOWS = r'\EFI\Microsoft\Boot\bootmgfw.efi'
MENU = r'\EFI\UniXNU\menu.efi'
# type, unique ID, first MiB, MiB, name. The A14's order: Windows' EFI, reserved, C:, ours, recovery.
PARTS = [(ESP, uuid.UUID(int=0xA1), 1, 64, 'EFI system partition'),
         ('e3c9e316-0b5c-4db8-817d-f92df00215ae', uuid.UUID(int=0xA2), 65, 16, 'Microsoft reserved partition'),
         (BASIC, uuid.UUID(int=0xA3), 81, 32, 'Basic data partition'),
         (ESP, uuid.UUID(int=0xA4), 113, 1024, 'A14 boot'),
         ('41313443-4d41-434f-8053-556e69584e55', uuid.UUID(int=0xA5), 1137, 32, 'A14 macOS'),
         ('de94bba4-06d1-4d40-a16a-bfd50179d6ac', uuid.UUID(int=0xA6), 1169, 16, 'Basic data partition')]
DISK_MIB = 1200

CONFIG = '''version = 1
[boot]
timeout = %(timeout)d
default = "macos"
remember = true
[kits]
autoload = false
[ui]
title = "Zenbook A14"
details = false
[[driver]]
path = "Payloads/loader.efi"
entry = "macos"
[[entry]]
id = "macos"
title = "macOS"
type = "%(type)s"
path = "Payloads/%(payload)s"
args = "a14-internal=00000000-0000-0000-0000-0000000000a5"
[[entry]]
id = "windows"
title = "Windows"
type = "action"
action = "boot-next"
path = "/EFI/Microsoft/Boot/bootmgfw.efi"
[[entry]]
id = "rescue"
title = "macOS from the USB drive"
type = "efi"
volume = "usb"
path = "/EFI/BOOT/BOOTAA64.EFI"
[[entry]]
id = "chain"
title = "Test only: start Windows' file directly"
type = "efi"
path = "/EFI/test/bootmgfw.efi"
[[entry]]
id = "shutdown"
title = "Shut down"
type = "action"
action = "shutdown"
'''


def fat(path, size, files):
    with open(path, 'wb') as f:
        f.truncate(size * MIB)
    subprocess.run(['mkfs.vfat', '-F32', '-s1' if size < 512 else '-s8', path], check=True, stdout=subprocess.DEVNULL)
    made = set()
    for name, source in files.items():
        folder = ''
        for part in name.split('/')[:-1]:
            folder += '/' + part
            if folder not in made:
                subprocess.run(['mmd', '-i', path, '::' + folder], check=True)
                made.add(folder)
        subprocess.run(['mcopy', '-i', path, source, '::/' + name], check=True)


def make_disk(path, volumes):
    sectors = DISK_MIB * 2048
    entries = bytearray(128 * 128)
    for i, (kind, ident, first, size, name) in enumerate(PARTS):
        struct.pack_into('<16s16sQQQ72s', entries, i * 128, uuid.UUID(kind).bytes_le, ident.bytes_le, first * 2048,
                         (first + size) * 2048 - 1, 0, name.encode('utf-16-le'))
    guid = uuid.UUID(int=0xA0).bytes_le

    def header(here, other, table):
        data = bytearray(512)
        struct.pack_into('<8sIIIIQQQQ16sQIII', data, 0, b'EFI PART', 0x10000, 92, 0, 0, here, other, 34, sectors - 34, guid,
                         table, 128, 128, zlib.crc32(entries))
        struct.pack_into('<I', data, 16, zlib.crc32(data[:92]))
        return data
    mbr = bytearray(512)
    struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\0\2\0', 0xEE, b'\xff' * 3, 1, sectors - 1)
    mbr[510:] = b'\x55\xaa'
    with open(path, 'wb') as disk:
        disk.truncate(sectors * 512)
        disk.write(mbr + header(1, sectors - 1, 2) + entries)
        disk.seek((sectors - 33) * 512)
        disk.write(entries + header(sectors - 1, 1, sectors - 33))
        disk.seek(PARTS[2][2] * MIB)
        disk.write(b'\xeb\x58\x90-FVE-FS-')
    for index, volume in volumes.items():
        subprocess.run(['dd', f'if={volume}', f'of={path}', 'bs=1M', f'seek={PARTS[index][2]}', 'conv=notrunc,sparse'],
                       check=True, stderr=subprocess.DEVNULL)


def option(part, file, title, active=1, whole=True):
    kind, ident, first, size, _ = PARTS[part]
    disk = struct.pack('<BBHIQQ16sBB', 4, 1, 42, part + 1, first * 2048, size * 2048, ident.bytes_le, 2, 2)
    name = (file + '\0').encode('utf-16-le')
    path = (disk if whole else b'') + struct.pack('<BBH', 4, 4, 4 + len(name)) + name + b'\x7f\xff\4\0'
    return struct.pack('<IH', active, len(path)) + (title + '\0').encode('utf-16-le') + path


def compile_efi(source, out):
    subprocess.run(['clang', '--target=aarch64-unknown-windows', '-ffreestanding', '-fshort-wchar', '-O1', '-c', source, '-o',
                    f'{out}.o'], check=True)
    subprocess.run(['lld-link', '/subsystem:efi_application', '/entry:efi_main', '/nodefaultlib', f'/out:{out}', f'{out}.o'], check=True)


class Machine:
    """One laptop: its disk, its firmware's memory and its TPM. start() is a press of the power button."""

    def __init__(self, folder, disk, usb=None):
        self.folder, self.usb, self.count = folder, usb, 0
        folder.mkdir(parents=True)
        shutil.copy(FIRMWARE / 'AAVMF_VARS.fd', folder / 'vars.fd')
        subprocess.run(['cp', '--sparse=always', disk, folder / 'disk.img'], check=True)
        (folder / 'tpm').mkdir()

    def start(self, until, keys=(), timeout=75, plug=None, usb=True, picture=None, first_disk=None):
        """Run until the log matches UNTIL. KEYS are (pattern, key): press the key when the pattern shows up after the last one."""
        self.count += 1
        base = self.folder / str(self.count)
        log, qmp, sock = Path(f'{base}.log'), self.folder / 'qmp', self.folder / 'tpm.sock'
        for old in (qmp, sock):
            old.unlink(missing_ok=True)
        tpm = subprocess.Popen(['swtpm', 'socket', '--tpm2', '--tpmstate', f'dir={self.folder}/tpm', '--ctrl',
                                f'type=unixio,path={sock}'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        while not sock.exists():
            time.sleep(.05)
        args = ['qemu-system-aarch64', '-M', 'virt,gic-version=3', '-cpu', 'cortex-a57', '-m', '1G', '-smp', '1',
                '-drive', f'if=pflash,format=raw,readonly=on,file={FIRMWARE}/AAVMF_CODE.secboot.fd',
                '-drive', f'if=pflash,format=raw,file={self.folder}/vars.fd',
                '-chardev', f'socket,id=t,path={sock}', '-tpmdev', 'emulator,id=tpm0,chardev=t', '-device', 'tpm-tis-device,tpmdev=tpm0',
                '-drive', f'if=none,id=d,format=raw,file={first_disk or self.folder / "disk.img"}', '-device', 'nvme,drive=d,serial=a14',
                '-device', 'virtio-gpu-pci,xres=1920,yres=1200', '-device', 'qemu-xhci,id=x', '-device', 'usb-kbd,bus=x.0',
                '-nic', 'none', '-display', 'none', '-serial', f'file:{log}', '-qmp', f'unix:{qmp},server,nowait']
        if self.usb:
            args += ['-drive', f'if=none,id=u,format=raw,readonly=on,file={self.usb}']
            if usb:
                args += ['-device', 'usb-storage,bus=x.0,drive=u,id=stick']
        qemu = subprocess.Popen(args, stdout=open(f'{base}.qemu', 'w'), stderr=subprocess.STDOUT)
        text, seen, keys = '', 0, list(keys)
        try:
            while not qmp.exists() and qemu.poll() is None:
                time.sleep(.05)
            link = socket.socket(socket.AF_UNIX)
            link.connect(str(qmp))
            stream = link.makefile('rw')
            stream.readline()

            def ask(command, **arguments):
                stream.write(json.dumps({'execute': command, 'arguments': arguments}) + '\n')
                stream.flush()
                while True:
                    answer = json.loads(stream.readline())
                    if 'return' in answer or 'error' in answer:
                        return answer
            ask('qmp_capabilities')
            end = time.time() + timeout
            while time.time() < end:
                text = re.sub(r'\x1b\[[0-9;?]*[A-Za-z]', '', log.read_text(errors='replace')) if log.exists() else ''
                if keys and (hit := re.search(keys[0][0], text[seen:])):
                    seen += hit.end()
                    key = keys.pop(0)[1]
                    time.sleep(1)
                    if key == 'PICTURE':
                        ask('screendump', filename=str(picture))
                    elif key == 'PLUG':
                        ask('device_add', driver='usb-storage', bus='x.0', drive='u', id='stick')
                        time.sleep(2)
                    else:
                        for code in key.split():
                            ask('send-key', keys=[{'type': 'qcode', 'data': code}])
                            time.sleep(.3)
                    continue
                if not keys and re.search(until, text[seen:], re.S):
                    return text
                if qemu.poll() is not None:
                    break
                time.sleep(.2)
            raise AssertionError(f'{until!r} not in {log} (keys left: {keys})')
        finally:
            qemu.kill()
            qemu.wait()
            tpm.terminate()
            tpm.wait()


def registers(text):
    """The TPM's registers as the last start of the stand-in printed them."""
    last = text[text.rindex('PROBE start'):]
    found = dict(re.findall(r'PROBE pcr (\w\w) (\w{64})', last))
    assert len(found) == 12, 'the TPM did not answer'
    return {int(k, 16): v for k, v in found.items()}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--menu', type=Path, required=True, help='UniXNU.efi with patches/boot-menu/unixnu-boot-menu.patch')
    parser.add_argument('--loader', type=Path, required=True, help="XnuTest.efi of the same build, the stand-in for DarwinBoot")
    parser.add_argument('--old-menu', type=Path, help='UniXNU.efi without the patch, as on an older rescue drive')
    parser.add_argument('--work', type=Path, required=True, help='a folder for images and logs; must not exist')
    parser.add_argument('cases', nargs='*')
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True)
    probe, setup = work / 'probe.efi', work / 'setup.efi'
    compile_efi(HERE / 'windows-stand-in.c', probe)
    compile_efi(HERE / 'boot-options.c', setup)

    def table(options):
        data = bytearray(setup.read_bytes())
        at = data.index(b'BOOT-OPTIONS-GO-HERE')
        blob = b''.join(n.encode().ljust(10, b'\0') + struct.pack('<H', len(v)) + v for n, v in options.items()) + b'\0'
        assert len(blob) <= 4096
        data[at:at + len(blob)] = blob
        if len(blob) < 20:
            data[at + len(blob):at + 20] = bytes(20 - len(blob))
        return bytes(data)

    (work / 'kernel').write_bytes(b'not a kernel')
    (work / 'toml').write_text(CONFIG % dict(timeout=5, type='xnu', payload='kernel.macho'))
    fat(work / 'win.fat', 64, {'EFI/Microsoft/Boot/bootmgfw.efi': probe, 'EFI/Boot/bootaa64.efi': probe})
    ours = {'EFI/UniXNU/menu.efi': args.menu, 'EFI/UniXNU/unixnu.toml': work / 'toml', 'EFI/UniXNU/Payloads/loader.efi': args.loader,
            'EFI/UniXNU/Payloads/kernel.macho': work / 'kernel', 'EFI/test/bootmgfw.efi': probe}
    fat(work / 'ours.fat', 1024, ours)
    make_disk(work / 'disk.img', {0: work / 'win.fat', 3: work / 'ours.fat'})
    # The rescue drive as the port makes it: its own menu, configuration and loader.
    (work / 'usb.toml').write_text('version = 1\n[boot]\ntimeout = 2\n[[driver]]\npath = "Payloads/loader.efi"\nargs = "v1"\n[[entry]]\nid = "xnu"\n'
                                   'title = "UniXNU macOS from USB"\ntype = "xnu"\npath = "Payloads/kernel.macho"\nargs = "from-usb"\n')
    fat(work / 'usb.img', 64, {'EFI/BOOT/BOOTAA64.EFI': args.old_menu or args.menu, 'EFI/UniXNU/unixnu.toml': work / 'usb.toml',
                               'EFI/UniXNU/Payloads/loader.efi': args.loader, 'EFI/UniXNU/Payloads/kernel.macho': work / 'kernel'})

    windows, menu = option(0, WINDOWS, 'Windows Boot Manager'), option(3, MENU, 'macOS and Windows')
    gone = bytearray(windows)
    gone[gone.index(PARTS[0][1].bytes_le)] ^= 1    # the same file on a partition that does not exist any more

    def machine(name, options, usb=None):
        box = Machine(work / name, work / 'disk.img', usb)
        first = work / f'{name}.setup.img'
        (work / f'{name}.efi').write_bytes(table(options))
        fat(first, 64, {'EFI/BOOT/BOOTAA64.EFI': work / f'{name}.efi'})
        box.start('OPTIONS written', first_disk=first)
        first.unlink()
        return box

    order = lambda *n: struct.pack(f'<{len(n)}H', *n)
    normal = {'Boot0010': windows, 'Boot0011': menu, 'BootOrder': order(0x11, 0x10)}
    shown = r'menu: shown 5 entries'

    def windows_same():
        """Windows through the menu gives the TPM the same registers as Windows straight from the firmware, and Windows' file
        started by a menu does not."""
        direct = machine('direct', {'Boot0010': windows, 'BootOrder': order(0x10)})
        a = registers(direct.start('PROBE done'))
        again = registers(direct.start('PROBE done'))
        assert a == again, 'two plain starts differ, so this test shows nothing'
        box = machine('menu', normal)
        text = box.start('PROBE done', [(shown, '2')])
        assert 'boot-next: Boot0010' in text and text.count('PROBE start') == 1
        b = registers(text)
        for bound in ((0, 2, 4, 11), (7, 11)):
            assert all(a[i] == b[i] for i in bound), f'registers {bound} differ'
        others = [i for i in a if a[i] != b[i]]
        chained = registers(box.start('PROBE done', [(shown, '4')]))
        assert chained[4] != a[4], 'starting the file directly should change register 4'
        return f'registers 0, 2, 4, 7 and 11 the same; others that differ: {others or "none"}; started directly, these differ: ' \
               f'{[i for i in a if a[i] != chained[i]]}'

    def remembers():
        """The last choice is the next default, and a start without a key follows it, for both systems."""
        box = machine('remember', normal)
        text = box.start('TEST: v2 handoff')
        assert "default 0 'macos'" in text and 'timeout, booting default 0' in text
        box.start('PROBE done', [(shown, '2')])
        text = box.start('PROBE done')
        assert "default 1 'windows'" in text and 'timeout, booting default 1' in text, 'Windows was not the default'
        box.start('TEST: v2 handoff', [(shown, '1')])
        assert "default 0 'macos'" in box.start(shown), 'macOS was not the default'
        return 'Windows and macOS both stay the default until the other is chosen'

    def rescue():
        """macOS fails, no USB drive, then plugged in while the menu shows: its own menu, kernel and loader start."""
        box = machine('rescue', normal, work / 'usb.img')
        text = box.start('TEST: v1 handoff', [
            (shown, '1'), ('TEST: v2 handoff[^$]*' + shown, '3'), ('entry 2 returned No Media[^$]*' + shown, 'PICTURE'), ('', 'PLUG'),
            ('', '3')], usb=False, picture=work / 'rescue.ppm')
        # The drive's loader is the one that calls itself v1. This drive's loader must not get the USB drive's kernel.
        assert text.count('starting as application') == 2 and "args 'from-usb'" in text[text.rindex('starting as application'):]
        assert "last booted 'rescue'" not in box.start(shown, usb=False)
        return 'found after plugging in, and not remembered as the default'

    def broken():
        """Without our partition's files the firmware goes on to Windows by itself."""
        box = machine('broken', normal)
        with open(box.folder / 'disk.img', 'r+b') as disk:
            disk.seek(PARTS[3][2] * MIB)
            disk.write(bytes(4 * MIB))
        assert 'menu: shown' not in box.start('PROBE done')
        return 'Windows started without a key'

    def picks_right():
        """Dead and inactive boot options, and one without a partition, for Windows' file are passed over, in and out of the boot order."""
        box = machine('options', {'Boot0001': bytes(gone), 'Boot0002': option(0, WINDOWS, 'off', 0), 'Boot0003': option(0, WINDOWS, 'no partition', whole=False),
                                  'Boot0004': option(0, r'\EFI\Other\x.efi', 'other'), 'Boot0020': windows, 'Boot0011': menu,
                                  'BootOrder': order(0x11, 1, 2, 3, 4)})
        assert 'boot-next: Boot0020' in box.start('PROBE done', [(shown, '2')])
        return 'the only good one was used'

    def none_left():
        """With no boot option for Windows the menu stays, says so, and does not restart."""
        box = machine('none', {'Boot0001': bytes(gone), 'Boot0011': menu, 'BootOrder': order(0x11)})
        text = box.start('menu: shown', [(shown, '2'), ('entry 1 returned Not Found', 'PICTURE')], picture=work / 'none.ppm')
        assert text.count('starting as') == 1
        return 'stayed in the menu'

    def looks():
        box = machine('looks', normal)
        box.start('timeout, booting', [(shown, 'PICTURE')], picture=work / 'menu.ppm')
        return str(work / 'menu.ppm')

    cases = dict(windows_same=windows_same, remembers=remembers, rescue=rescue, broken=broken, picks_right=picks_right,
                 none_left=none_left, looks=looks)
    chosen = args.cases or list(cases)
    bad = 0
    with ThreadPoolExecutor(4) as pool:
        for name, job in [(n, pool.submit(cases[n])) for n in chosen]:
            try:
                print(f'PASS {name}: {job.result()}', flush=True)
            except Exception as error:
                bad += 1
                print(f'FAIL {name}: {type(error).__name__}: {error}', flush=True)
    print('boot menu:', f'{bad} of {len(chosen)} FAILED' if bad else f'PASS, {len(chosen)} cases')
    return bad > 0


if __name__ == '__main__':
    sys.exit(main())
