#!/usr/bin/env python3
"""Add a local administrator to the runtime addon, so that macOS starts at its desktop instead of Setup Assistant.

The kernel writes the addon's files to that
volume before launchd starts, once if the volume is kept on the drive and at every start if it is in memory (a14-addon-private-files.patch lets it write below /private): the account, the setup marker, automatic
login, and additions to the user template, from which loginwindow makes the home. All of it has to be there when loginwindow starts for
the first time, because it logs in by itself only then: a boot job that set it up and restarted loginwindow ended at the login window.
The account is made as UniXNU's make-macos-data-seed.py makes it.

    echo '{"name": "...", "real_name": "...", "password": "..."}' | \\
        tools/make-account-addon.py IN OUT --groups DIR --user-template DIR

Both directories are copies from the system volume's /System/Library/Templates/Data: private/var/db/dslocal/nodes/Default/groups (its
admin.plist and staff.plist) and "Library/User Template" (its Non_localized and English.lproj). The addon holds the password in a form
that is easy to reverse (/etc/kcpassword), so use one that guards nothing else."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import struct
import sys
import uuid
import zlib

DSLOCAL = 'private/var/db/dslocal/nodes/Default/'
SUPPORT = 'Library/Application Support/UniXNU/Account/'
KCPASSWORD_KEY = bytes.fromhex('7d895223d2bcddeaa3b91f')
SETUP_SKIP_ITEMS = [
    'Accessibility', 'AdditionalPrivacySettings', 'Appearance', 'AppleID', 'AppStore', 'Biometric', 'Diagnostics', 'DisplayTone',
    'EnableLockdownMode', 'FileVault', 'iCloudDiagnostics', 'iCloudStorage', 'Intelligence', 'Location', 'OSShowcase', 'Privacy',
    'Restore', 'Safety', 'ScreenTime', 'Siri', 'SoftwareUpdate', 'TermsOfAddress', 'TextSize', 'TOS', 'TouchIDPrompt',
    'UnlockWithWatch', 'Wallpaper', 'Welcome']
# Product, vendor and country of the built-in keyboard, and 40 for an ANSI layout, so that macOS does not ask to identify it.
KEYBOARD = {'keyboardtype': {'544-2821-0': 40}}
# macOS offers text sizes between its two natural ones only without the double resolution, so they look soft. An override for this
# display adds them with it. Vendor and product are what macOS calls every built-in display that does not say more: Apple, "unkn"
# (`A14 modes:` in the log of a14-usb-12). The numbers are what a window sees.
DISPLAY = {'DisplayVendorID': 0x610, 'DisplayProductID': 0x756e6b6e}
SHARP_SIZES = [(1280, 798), (1440, 898), (1600, 998)]
OVERRIDE = 'Library/Displays/Contents/Resources/Overrides/DisplayVendorID-%x/DisplayProductID-%x' % tuple(DISPLAY.values())
# The new Siri's app draws the Dock's app drawer, and in a14-usb-8 nothing came up. With this feature off Spotlight draws it, and it opens.
FEATURES = {'Campo': {'Enabled': False}}

# What the first login finds in its new home besides Apple's template. Without .skipbuddy it gets Setup Assistant's per-user part, which
# never finishes with every pane skipped. A tap on the touchpad clicks, as it does on this laptop's own system.
USER_TEMPLATE = 'Library/User Template/'
HOME = {
    'Library/Preferences/com.apple.AppleMultitouchTrackpad.plist': {'Clicking': True, 'TrackpadRightClick': True},
    'Library/Preferences/com.apple.driver.AppleBluetoothMultitouch.trackpad.plist': {'Clicking': True, 'TrackpadRightClick': True},
    'Library/Preferences/.GlobalPreferences.plist': {'com.apple.mouse.tapBehavior': 1},
}

# Runs once macOS starts third-party jobs, usually after the login. Says in the boot log how the login and the touchpad went.
SESSION = '''#!/bin/sh
user='@NAME@'
say() { /bin/echo "A14 account: $*"; }
console() { /usr/bin/stat -f '%Su' /dev/console; }
messages() { /usr/bin/log show --last "$1" --info --style compact --predicate "$2" 2>/dev/null | /usr/bin/tail -n 40 | /usr/bin/cut -c1-240 | /usr/bin/sed 's/^/A14 account: log /'; }
tool="$(/usr/bin/dirname "$0")/a14-gpu-check"
# What the Metal bundle refused to do for apps. It names formats and sizes only.
# The Data volume says 64 GB, but the file on the USB drive that holds it is smaller. Shrink it, so that macOS knows when it is full.
fit() {
    saved="$(/usr/sbin/ioreg -r -c NativeRamBlock -d 1 | /usr/bin/awk -F' = ' '/"YogaDataFileBytes"/ { print $2 }')"
    if [ -z "$saved" ]; then
        say 'files are not saved'
        /bin/launchctl asuser "$(/usr/bin/id -u "$user")" /usr/bin/sudo -H -u "$user" /usr/bin/osascript -e 'display notification "Files and settings will be lost when you shut down." with title "Nothing is being saved"' 2>&1
        return
    fi
    container="$(/usr/sbin/diskutil info -plist /System/Volumes/Data | /usr/bin/plutil -extract APFSContainerReference raw -)"
    now="$(/usr/sbin/diskutil info -plist "$container" | /usr/bin/plutil -extract Size raw -)"
    wanted=$(((saved / 1073741824 - 2) * 1073741824))
    say "container $container holds $now bytes, its file $saved, wanted $wanted"
    if [ "$wanted" -gt 0 ] && [ "$now" -gt "$wanted" ]; then
        /usr/sbin/diskutil apfs resizeContainer "$container" "${wanted}B" 2>&1 | /usr/bin/sed 's/^/A14 account: resize /'
    fi
    /bin/df -k /System/Volumes/Data | /usr/bin/sed 's/^/A14 account: df /'
}
refused() { /usr/bin/log show --last "$1" --style compact --predicate 'subsystem == "org.unixnu.nativemetal" AND process != "WindowServer" AND process != "a14-gpu-check"' 2>/dev/null | /usr/bin/grep nmv2-err | /usr/bin/tail -n 40 | /usr/bin/cut -c1-280 | /usr/bin/sed 's/^/A14 driver: /'; }
modes() { /bin/launchctl asuser "$(/usr/bin/id -u "$user")" /usr/bin/sudo -H -u "$user" "$tool" modes 2>&1 || say "modes status $?"; }
# The GPU's work, checked pixel by pixel: as the driver runs now, and with compressed surfaces.
check() {
    for setting in '' 'NATIVE_METAL_DISABLE_UBWC=0'; do
        /usr/bin/sudo -H -u "$user" /usr/bin/env $setting "$tool" 2>&1 || say "GPU check status $?"
    done
    /usr/bin/sudo -H -u "$user" "$tool" gl 2>&1 || say "GL check status $?"
}
# macOS's store of drawn icons, once: 13 pictures of the first starts, Chess's too, are on the drive as zeros, and macOS neither shows nor
# replaces them. It draws every icon again after this.
icons() {
    mark=/private/var/db/.a14-icons-drawn-again
    [ -e "$mark" ] && return
    for turn in 1 2; do
        /bin/rm -rf /Library/Caches/com.apple.iconservices.store /private/var/folders/*/*/C/com.apple.iconservices /private/var/folders/*/*/C/com.apple.dock.iconcache 2>&1 | /usr/bin/head -n 3 | /usr/bin/sed 's/^/A14 account: icons /'
        /usr/bin/killall -9 iconservicesd iconservicesagent 2>/dev/null
    done
    /usr/bin/touch "$mark"
    /usr/bin/killall Dock Spotlight 2>/dev/null
    say "icons are drawn again, $(/bin/ls /Library/Caches/com.apple.iconservices.store 2>/dev/null | /usr/bin/wc -l | /usr/bin/tr -d ' ') kept"
}
# The sound outputs macOS has, and what coreaudiod said about the one from tools/silent-output.
sound() {
    /usr/sbin/system_profiler SPAudioDataType 2>/dev/null | /usr/bin/grep . | /usr/bin/head -n 20 | /usr/bin/sed 's/^/A14 account: sound /'
    messages 10m 'process CONTAINS "udio" AND eventMessage CONTAINS "14"' | /usr/bin/grep -iE 'a14-?output' | /usr/bin/tail -n 12
}
icons
waited=0
while [ "$(console)" != "$user" ] && [ "$waited" -lt 60 ]; do /bin/sleep 2; waited=$((waited + 2)); done
say "console $(console) after $waited s, home $(/usr/bin/stat -f '%Su %Lp' "/Users/$user"), $(/usr/bin/id "$user" | /usr/bin/cut -c1-60)"
if [ "$(console)" = "$user" ]; then
    /usr/bin/sudo -H -u "$user" /usr/bin/defaults -currentHost write com.apple.screensaver idleTime -int 0
else
    messages 3m 'process == "loginwindow" AND eventMessage CONTAINS[c] "auto"'
fi
for wait in 30 60 120; do
    /bin/sleep "$wait"
    say "console $(console)"
    /bin/ps -axo pid,etime,time,user,comm | /usr/bin/awk '/loginwindow|WindowServer|Finder|Dock$|Setup Assistant|SystemUIServer|ControlCenter/ { print "A14 account:", $1, $2, $3, $4, $NF }'
    [ "$wait" = 30 ] && { sound; fit; modes; check; }
    refused "${wait}s"
done
# The sizes that macOS works out for a screen on the HDMI port, or why it has none.
sizes() { messages 95s 'process == "WindowServer" AND eventMessage CONTAINS "Display:Mode"'; }
for turn in 1 2 3 4 5 6 7 8; do /bin/sleep 90; refused 90s; [ "$turn" -lt 4 ] && sizes; done
'''


# Wi-Fi: the driver in the kernel reads the radio's firmware from here, and wpa_supplicant handles passwords and encryption keys. The
# kernel puts names without a known top folder under /private/var/ngpu, where the driver and the job look (WifiFirmware.h).
WIFI_FIRMWARE = {'amss.bin': True, 'amss2.bin': False, 'amss3.bin': False, 'm3.bin': True, 'board-2.bin': True, 'regdb.bin': False}
WIFI_FOLDER = 'firmware/ath11k/WCN6855/hw2.1/'
SUPPLICANT_JOB = {
    'Label': 'org.unixnu.wifi.supplicant', 'RunAtLoad': True, 'KeepAlive': True, 'ThrottleInterval': 3, 'UserName': 'root', 'Umask': 0o77,
    'ProcessType': 'Interactive', 'ProgramArguments': [
        '/private/var/ngpu/bin/unixnu-wpa_supplicant', '-Dsheng', '-ien0', '-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf', '-q', '-s']}


def wifi_files(firmware, supplicant):
    files = [(WIFI_FOLDER + name, 0o644, (firmware / name).read_bytes()) for name, needed in WIFI_FIRMWARE.items()
             if needed or (firmware / name).is_file()]
    return files + [
        ('bin/unixnu-wpa_supplicant', 0o755, supplicant.read_bytes()),
        ('etc/wifi/wpa_supplicant.conf', 0o600, b'# Networks arrive from the driver in the kernel.\nap_scan=1\n'),
        ('Library/LaunchDaemons/org.unixnu.wifi.supplicant.plist', 0o644, plistlib.dumps(SUPPLICANT_JOB))]


# Bluetooth: the chip's firmware, and QcaBluetooth's tools/build-userland.py --os macos27: macOS's bluetoothd without the parts that only
# Apple's chips answer, the library it loads for that, and a stand-in for BlueTool. The kernel shows sbin and lib over /usr/sbin and /usr/lib.
def bluetooth_files(firmware, programs):
    files = [('firmware/qca/' + path.name, 0o644, path.read_bytes()) for path in sorted(firmware.iterdir())
             if re.fullmatch(r'(wcn)?hp(btfw21\.tlv|nv21g?\.(bin|b?[0-9a-f]{2,4}))', path.name)]
    if not {'firmware/qca/hpbtfw21.tlv', 'firmware/qca/hpnv21.bin'} <= {name for name, _, _ in files}:
        raise SystemExit(f'{firmware}: no hpbtfw21.tlv and hpnv21.bin')
    return files + [(name, 0o755, (programs / source).read_bytes()) for name, source in (
        ('sbin/bluetoothd', 'bin/bluetoothd'), ('sbin/BlueTool', 'bin/BlueTool'), ('lib/QcaBTType0.dylib', 'lib/QcaBTType0.dylib'))]


# Without an output device no video plays in Safari. coreaudiod loads this when it starts.
SOUND_FOLDER = 'Library/Audio/Plug-Ins/HAL/A14Output.driver/Contents/'


def sound_files(output):
    return [(SOUND_FOLDER + 'Info.plist', 0o644, (Path(__file__).parent / 'silent-output/Info.plist').read_bytes()),
            (SOUND_FOLDER + 'MacOS/A14Output', 0o755, output.read_bytes())]


def pad(data):
    return data + bytes(-len(data) % 8)


def read_addon(path):
    data = Path(path).read_bytes()
    if data[:8] != b'NGPUADD2':
        raise SystemExit(f'{path}: not an addon')
    at, files = 24, []
    for _ in range(struct.unpack_from('<I', data, 8)[0]):
        name_size, mode, size, packed = struct.unpack_from('<IIQQ', data, at)
        at += 24
        name = data[at:at + name_size - 1].decode()
        at += (name_size + 7) & ~7
        body = zlib.decompress(data[at:at + packed])
        if len(body) != size:
            raise SystemExit(f'{path}: {name} is damaged')
        at += (packed + 7) & ~7
        files.append((name, mode, body))
    return files


def write_addon(path, files):
    out = b''
    for name, mode, body in files:
        raw = name.encode() + b'\0'
        if len(raw) > 160 or not body:
            raise SystemExit(f'{name}: the kernel does not take this file')
        packed = zlib.compress(body, 9)
        out += struct.pack('<IIQQ', len(raw), mode, len(body), len(packed)) + pad(raw) + pad(packed)
    Path(path).write_bytes(b'NGPUADD2' + struct.pack('<IIQ', len(files), 0, 24 + len(out)) + out)


def binary(value):
    return plistlib.dumps(value, fmt=plistlib.FMT_BINARY)


def template_files(template):
    """The template's preferences with the additions of HOME. The Data seed only links to them (a14-addon-private-files.patch replaces the
    links), and a home that starts with links to the read-only system volume could not save its settings."""
    files = {'Non_localized/.skipbuddy': b'\n'}
    for part in ('Non_localized', 'English.lproj'):
        for path in sorted((template / part).rglob('*')):
            if path.is_file() and (path.suffix == '.plist' or path.name == '.CFUserTextEncoding'):
                files[path.relative_to(template).as_posix()] = path.read_bytes()
    if len(files) < 2:
        raise SystemExit(f'{template}: not a copy of the user template')
    for path, added in HOME.items():
        for part in ('Non_localized/', 'English.lproj/'):
            if part + path in files or part == 'Non_localized/':
                files[part + path] = binary({**(plistlib.loads(files[part + path]) if part + path in files else {}), **added})
    return [(USER_TEMPLATE + path, 0o644, body) for path, body in files.items()]


def account_files(name, real_name, password, groups, template, gpu_check):
    salt, iterations = os.urandom(32), 50000
    entropy = hashlib.pbkdf2_hmac('sha512', password.encode(), salt, iterations, 128)
    shadow = binary({'SALTED-SHA512-PBKDF2': {'entropy': entropy, 'iterations': iterations, 'salt': salt}})
    guid = str(uuid.uuid4()).upper()
    encoded = password.encode() + b'\0'
    encoded += bytes(-len(encoded) % 12)
    encoded = bytes(value ^ KCPASSWORD_KEY[index % len(KCPASSWORD_KEY)] for index, value in enumerate(encoded))
    job = {'Label': 'org.unixnu.a14-account', 'RunAtLoad': True, 'ProgramArguments': ['/bin/sh', '/' + SUPPORT + 'session.sh'],
           'StandardOutPath': '/dev/console', 'StandardErrorPath': '/dev/console'}
    # Screen and laptop go to sleep when nobody uses them. Set once: after that the owner's own choice in Settings counts. This file keeps the
    # name of the one that ran caffeinate, which it replaces in an account that is already there.
    idle = ('m=/private/var/db/.a14-idle-sleep; [ -e $m ] || { pmset -a displaysleep 10 sleep 1 && touch $m; }; '
            'echo "A14 sleep: idle settings:" $(pmset -g | grep -E "^ *(displaysleep|sleep) "); '
            'sleep 60; echo "A14 battery: macOS says" $(pmset -g batt)')
    awake = {'Label': 'org.unixnu.a14-awake', 'RunAtLoad': True, 'ProgramArguments': ['/bin/sh', '-c', idle],
             'StandardOutPath': '/dev/console', 'StandardErrorPath': '/dev/console'}
    files = [
        # Its presence is what counts. The kernel does not take an empty file.
        ('private/var/db/.AppleSetupDone', 0o644, b'\n'),
        ('Library/Managed Preferences/com.apple.SetupAssistant.managed.plist', 0o644, binary({'SkipSetupItems': SETUP_SKIP_ITEMS})),
        ('Library/Preferences/com.apple.keyboardtype.plist', 0o644, plistlib.dumps(KEYBOARD)),
        ('Library/Preferences/FeatureFlags/Domain/IntelligenceFlow.plist', 0o644, plistlib.dumps(FEATURES)),
        ('Library/Preferences/com.apple.windowserver.plist', 0o644, plistlib.dumps({'DisplayResolutionEnabled': True})),
        (OVERRIDE, 0o644, plistlib.dumps({**DISPLAY, 'scale-resolutions': [
            struct.pack('>%dI' % (2 + len(flags)), 2 * width, 2 * height, *flags)
            for width, height in SHARP_SIZES for flags in ((1,), (1, 0x200000))]})),
        (DSLOCAL + 'users/' + name + '.plist', 0o600, binary({
            'name': [name], 'realname': [real_name], 'uid': ['501'], 'gid': ['20'], 'home': ['/Users/' + name], 'shell': ['/bin/zsh'],
            'generateduid': [guid], 'passwd': ['********'],
            'authentication_authority': [';ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>'], 'ShadowHashData': [shadow],
            '_writers_passwd': [name], '_writers_realname': [name], '_writers_hint': [name]})),
        ('private/etc/kcpassword', 0o600, encoded),
        ('Library/Preferences/com.apple.loginwindow.plist', 0o644, binary({'autoLoginUser': name, 'autoLoginUserScreenLocked': False})),
        (SUPPORT + 'session.sh', 0o700, SESSION.replace('@NAME@', name).encode()),
        ('Library/LaunchDaemons/org.unixnu.a14-account.plist', 0o644, plistlib.dumps(job)),
        ('Library/LaunchDaemons/org.unixnu.a14-awake.plist', 0o644, plistlib.dumps(awake)),
    ]
    if gpu_check:
        files.append((SUPPORT + 'a14-gpu-check', 0o755, gpu_check.read_bytes()))
    files += template_files(template)
    for group in ('admin', 'staff'):
        record = plistlib.loads((groups / (group + '.plist')).read_bytes())
        record['users'] = record.get('users', []) + [name]
        record['groupmembers'] = record.get('groupmembers', []) + [guid]
        files.append((DSLOCAL + 'groups/' + group + '.plist', 0o600, binary(record)))
    # Last. With this one on the Data volume the kernel leaves the account's files alone (a14-keep-account.patch).
    return files + [('private/var/db/.a14-account', 0o600, b'1\n')]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('input', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--groups', type=Path, required=True)
    parser.add_argument('--user-template', type=Path, required=True)
    parser.add_argument('--gpu-check', type=Path, help='tools/gpu-check, built and signed; its CDHash has to be in the trust cache')
    parser.add_argument('--wifi-firmware', type=Path, help="linux-firmware's ath11k/WCN6855/hw2.0: amss.bin, m3.bin, board-2.bin, regdb.bin")
    parser.add_argument('--stand-in', type=Path, help="UniXNU's scripts/absent-service, built and signed; its CDHash has to be in the trust cache")
    parser.add_argument('--sound-output', type=Path, help='made by tools/silent-output/build.py; both of its CDHashes have to be in the trust cache')
    parser.add_argument('--supplicant', type=Path, help="Ath12kWifi's wpa_supplicant for macOS, signed; its CDHash has to be in the trust cache")
    parser.add_argument('--bluetooth-firmware', type=Path, help="linux-firmware's qca: hpbtfw21.tlv, hpnv21*, and the same with wcn in front")
    parser.add_argument('--bluetooth-programs', type=Path, help="QcaBluetooth's tools/build-userland.py --os macos27; its three CDHashes have to be in the trust cache")
    args = parser.parse_args()
    if bool(args.bluetooth_firmware) != bool(args.bluetooth_programs):
        parser.error('--bluetooth-firmware and --bluetooth-programs go together')
    if bool(args.wifi_firmware) != bool(args.supplicant):
        parser.error('--wifi-firmware and --supplicant go together')
    account = json.load(sys.stdin)
    name, password = account['name'], account['password']
    real_name = account.get('real_name') or name
    if not re.fullmatch(r'[a-z][a-z0-9_-]{0,30}', name) or name in ('root', 'daemon', 'nobody'):
        parser.error('invalid short account name')
    if not password or '\0' in password or any(ord(c) < 32 for c in real_name):
        parser.error('invalid password or display name')
    added = account_files(name, real_name, password, args.groups, args.user_template, args.gpu_check)
    if args.wifi_firmware:
        added = wifi_files(args.wifi_firmware, args.supplicant) + added
    if args.bluetooth_firmware:
        added = bluetooth_files(args.bluetooth_firmware, args.bluetooth_programs) + added
    if args.sound_output:
        added = sound_files(args.sound_output) + added
    if args.stand_in:
        # The kernel runs it for the daemons it does not start (deny-exec), so that their clients get an answer.
        added = [('bin/unixnu-absentd', 0o755, args.stand_in.read_bytes())] + added
    names = {entry[0] for entry in added}
    write_addon(args.output, [entry for entry in read_addon(args.input) if entry[0] not in names] + added)
    print(f'{args.output}: {len(read_addon(args.output))} files, account {name}')


if __name__ == '__main__':
    main()
