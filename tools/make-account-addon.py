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
REPORT_PATH = 'Library/Application Support/UniXNU/report.sh'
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
# Jobs of macOS that can never do their work here, and that launchd starts again and again. seputil has nothing to take a new seed from without
# a Secure Enclave, leaves the request open, and ran every 10 seconds from about 15 minutes after the start on. Off for good from the next start.
quiet() {
    for job in com.apple.prngseedd; do
        /bin/launchctl print-disabled system 2>/dev/null | /usr/bin/grep -qE "$job. => (disabled|true)" && continue
        /bin/launchctl disable "system/$job" 2>&1
        now=$?
        /bin/launchctl bootout "system/$job" >/dev/null 2>&1
        say "job $job off, status $now, stopped now $?"
    done
}
# What report.sh collected, into this log. The file is the user's: only a plain one is read, and it is taken once.
relay() {
    while /bin/sleep 30; do
        [ -f '@BOX@.txt' ] && [ ! -L '@BOX@.txt' ] || continue
        /bin/mv '@BOX@.txt' /private/var/db/.a14-report && /usr/bin/sed 's/^/A14 report: /' /private/var/db/.a14-report &&
            /bin/rm -f '@BOX@.wait' '@BOX@.sent'
    done
}
# A program that the check above did not get from the driver, for a look outside.
lost() {
    kept="$(/bin/ls -t /private/var/tmp/NativeAdrenoMetal.cache/lost-a14-gpu-check-*.metallib 2>/dev/null | /usr/bin/head -n 1)"
    [ -n "$kept" ] || return
    say "library $(/usr/bin/basename "$kept") $(/usr/bin/stat -f %z "$kept")"
    /usr/bin/gzip -9 < "$kept" | /usr/bin/base64 -b 400 | /usr/bin/head -n 500 | /usr/bin/sed 's/^/A14 account: gz /'
}
/bin/rm -f /private/var/tmp/NativeAdrenoMetal.cache/lost-*.metallib
# The checks load the graphics chip for 10 seconds, and reading macOS's logs costs as much again, both just when the desktop has come up. So
# they run in the first start with a new kernel or graphics driver, until they are through once.
checked=/private/var/db/.a14-checked
version="$({ /usr/bin/uname -v; /bin/cat "$tool" /Library/GPUBundles/*/Contents/MacOS/*; } 2>/dev/null | /usr/bin/cksum)"
fresh=
[ "$(/bin/cat "$checked" 2>/dev/null)" = "$version" ] || fresh=1
say "checks in this start: ${fresh:-0}"
relay &
quiet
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
    [ "$wait" = 30 ] && fit
    [ -n "$fresh" ] || continue
    [ "$wait" = 30 ] && { sound; modes; check; lost; echo "$version" > "$checked"; }
    refused "${wait}s"
done
# The sizes that macOS works out for a screen on the HDMI port, or why it has none.
sizes() { messages 95s 'process == "WindowServer" AND eventMessage CONTAINS "Display:Mode"'; }
# What the driver refuses after that is in report.sh.
[ -n "$fresh" ] && for turn in 1 2 3; do /bin/sleep 90; refused 90s; sizes; done
wait

'''


# For the end of a test, from Terminal: sh '/Library/Application Support/UniXNU/report.sh'. It collects what the test left in macOS's own
# logs, and session.sh, whose output is the kernel's log, puts it there. The USB drive keeps that log, so nothing has to be copied by hand.
# No file or network names, and the account's name is replaced. MAILBOX is how the two meet.
MAILBOX = '/Users/Shared/a14-report'
# JavaScript for osascript, because macOS has no other program of its own that reads these files. No paths, and messages only from the
# libraries that say why they stopped a program.
STACKS = r'''function crash(text) {
    const at = text.indexOf('\n'), head = JSON.parse(text.slice(0, at)), body = JSON.parse(text.slice(at + 1));
    if (!body.threads) return null;
    const images = body.usedImages || [], end = body.termination || {}, why = body.exception || {};
    const thread = body.threads.find(t => t.triggered) || body.threads[body.faultingThread] || body.threads[0];
    const calls = (thread.frames || []).slice(0, 28).map(f =>
        ((images[f.imageIndex] || {}).name || '?') + '+' + (f.imageOffset || 0).toString(16) + (f.symbol ? '(' + f.symbol.slice(0, 40) + ')' : ''));
    const said = Object.keys(body.asi || {}).filter(k => /^lib(system|dispatch|c\+\+)/.test(k)).map(k => body.asi[k].join(' ').slice(0, 120));
    return {name: head.app_name || body.procName, time: (body.captureTime || '').slice(5, 19), calls: calls,
            why: [why.type, why.signal, why.subtype, end.namespace, end.indicator || end.code, thread.queue || thread.name].concat(said).filter(x => x).join(' | ')};
}
function report(files, read) {
    const seen = new Map(), out = [];
    for (const file of files) {
        try {
            const c = crash(read(file));
            if (!c) continue;
            const key = c.name + c.calls.slice(0, 12).join();
            if (seen.has(key)) { seen.get(key).times.push(c.time); continue; }
            c.times = [c.time];
            seen.set(key, c);
        } catch (e) { out.push('unread ' + String(e).slice(0, 80)); }
    }
    for (const c of seen.values()) {
        out.push(c.name + ' ' + c.times.length + ' times, ' + c.times[0] + (c.times.length > 1 ? ' to ' + c.times[c.times.length - 1] : '') + ': ' + c.why);
        let line = ' ';
        for (const call of c.calls) {
            if (line.length + call.length > 380) { out.push(line); line = ' '; }
            line += ' ' + call;
        }
        out.push(line);
    }
    return out.join('\n') || 'none';
}
function run(argv) {
    ObjC.import('Foundation');
    return report(argv[0].split('\n').filter(f => f), f => ObjC.unwrap($.NSString.stringWithContentsOfFileEncodingError(f, 4, null)));
}
'''
REPORT = r'''#!/bin/sh
box=@BOX@
hours="${1:-3}"
echo "Collecting what macOS noted in the last $hours hours. This can take 6 minutes, please leave the window open..."
echo "If macOS asks whether Terminal may read another app's data, click Allow."
part() { /usr/bin/tail -n "$2" | /usr/bin/cut -c1-420 | /usr/bin/sed "s/$(/usr/bin/id -un)/user/g; s/^/$1 /" >> "$box.new"; }
shown() { /usr/bin/log show --last "${hours}h" --info --style compact --predicate "$1" 2>/dev/null | /usr/bin/grep -a '^20' | /usr/bin/cut -c12-; }
/bin/rm -f "$box.new" "$box.txt"
/bin/date | part begin 1
# What the graphics driver refused, each message once, with how often it came.
/usr/bin/grep -a NMV2ERR /private/var/tmp/NativeAdrenoMetal.cache/nmv2-err.log 2>/dev/null | /usr/bin/tail -n 20000 |
    /usr/bin/sed 's/.*pid=[0-9]* seq=[^:]*: //' | /usr/bin/grep -avE '^(target|iosurface)' | /usr/bin/sort | /usr/bin/uniq -c | /usr/bin/sort -n | part driver 60
shown 'process == "Photo Booth" AND subsystem == "org.unixnu.nativemetal"' | /usr/bin/grep -avE 'err #[0-9]*: (target|iosurface)|pass-emit|air-cache' | part photos 80
shown 'process == "Photo Booth" AND subsystem == "com.apple.coreimage" AND messageType == error' | /usr/bin/grep -avE 'NODE|KERNEL' | part images 30
# A program that Core Image did not get, for a look outside. The log keeps only its last megabyte, so one, and no large one.
for kept in "$HOME"/Library/Containers/com.apple.PhotoBooth/Data/tmp/lost-*.metallib /private/var/tmp/NativeAdrenoMetal.cache/lost-*.metallib; do
    [ -f "$kept" ] || continue
    /usr/bin/gzip -9 < "$kept" > "$box.gz"
    echo "$(/usr/bin/basename "$kept") $(/usr/bin/stat -f %z "$kept" "$box.gz" | /usr/bin/tr '\n' ' ')" | part library 1
    [ -z "$sent" ] && [ "$(/usr/bin/stat -f %z "$box.gz")" -lt 120000 ] && { /usr/bin/base64 -b 400 < "$box.gz" | /usr/bin/sed 's/^/gz /' >> "$box.new"; sent=1; }
done
/bin/rm -f "$box.gz"
shown 'subsystem == "org.unixnu.a14.camera"' | part camera 120
/bin/ls -t /Library/Logs/DiagnosticReports "$HOME/Library/Logs/DiagnosticReports" 2>/dev/null | /usr/bin/grep -E '\.(ips|panic|diag)$' | /usr/bin/head -n 30 | part crashes 30
# Where each program crashed: the names and offsets of its last calls, equal ones once.
/usr/bin/osascript -l JavaScript - "$(/usr/bin/find /Library/Logs/DiagnosticReports "$HOME/Library/Logs/DiagnosticReports" -maxdepth 1 -name '*.ips' -mmin "-$((hours * 60))" 2>/dev/null | /usr/bin/sort | /usr/bin/tail -n 60)" <<'STACKS' 2>&1 | part stack 90
@STACKS@STACKS
# Spotlight's search for mail, messages and Siri, which crashes: what it says about its database.
shown 'process == "hybridsearchd" AND (messageType == error OR messageType == fault OR subsystem CONTAINS[c] "hybrid")' | part search 40
# The sizes that macOS works out for a second screen.
shown 'process == "WindowServer" AND eventMessage CONTAINS "Display:Mode"' | part sizes 30
/usr/bin/defaults read com.apple.AppleMultitouchTrackpad Clicking 2>&1 | part tapping 1
/usr/sbin/sysctl kern.a14_rest | part rest 1
/usr/bin/pmset -g | part pmset 40
/usr/bin/pmset -g batt | part battery 4
/usr/bin/pmset -g log 2>/dev/null | /usr/bin/grep -aE 'Sleep|Wake' | part sleep 80
echo end | part end 1
# session.sh takes this away once the log has the report. It runs as root, and a file that it made here could not be deleted by the next run.
: > "$box.wait"
/bin/mv "$box.new" "$box.txt"
for wait in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24; do
    /bin/sleep 5
    [ -e "$box.wait" ] || { /bin/sleep 10; echo 'Done. Everything is in the log on the USB drive. You can restart into Windows.'; exit 0; }
done
echo "The log did not take it. Please send this file: $box.txt"
'''


def report():
    return REPORT.replace('@BOX@', MAILBOX).replace('@STACKS@', STACKS).encode()


def session(name):
    return SESSION.replace('@NAME@', name).replace('@BOX@', MAILBOX).encode()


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


# The built-in camera for apps: a camera extension that the system starts like its own one for USB cameras, when an app asks for cameras
# (com.apple.cmio.registerassistantservice sends the event). It reads the pictures from the kernel's A14CameraService.
CAMERA_FOLDER = 'Library/Application Support/UniXNU/Camera/A14Camera.systemextension/Contents/'
CAMERA_NAME = 'org.unixnu.a14.camera'
CAMERA_JOB = {
    'Label': CAMERA_NAME, 'UserName': '_cmiodalassistants', 'GroupName': '_cmiodalassistants', 'POSIXSpawnType': 'Interactive',
    'EnablePressuredExit': True, 'MachServices': {CAMERA_NAME: True}, 'ProgramArguments': ['/' + CAMERA_FOLDER + 'MacOS/A14CameraExtension'],
    'LaunchEvents': {'com.apple.cmio.registerassistantservice.system-extensions.matching': {
        CAMERA_NAME: {'CMIOExtensionBundleIdentifier': CAMERA_NAME}}}}


def camera_files(built):
    bundle = built / 'A14Camera.systemextension/Contents'
    return [(CAMERA_FOLDER + 'Info.plist', 0o644, (bundle / 'Info.plist').read_bytes()),
            (CAMERA_FOLDER + 'MacOS/A14CameraExtension', 0o755, (bundle / 'MacOS/A14CameraExtension').read_bytes()),
            (f'Library/LaunchDaemons/{CAMERA_NAME}.plist', 0o644, plistlib.dumps(CAMERA_JOB))]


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
        (SUPPORT + 'session.sh', 0o700, session(name)),
        (REPORT_PATH, 0o755, report()),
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
    parser.add_argument('--camera-extension', type=Path, help='made by scripts/build-a14-camera-extension.py; its CDHash has to be in the trust cache')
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
    if args.camera_extension:
        added = camera_files(args.camera_extension) + added
    if args.stand_in:
        # The kernel runs it for the daemons it does not start (deny-exec), so that their clients get an answer.
        added = [('bin/unixnu-absentd', 0o755, args.stand_in.read_bytes())] + added
    names = {entry[0] for entry in added}
    write_addon(args.output, [entry for entry in read_addon(args.input) if entry[0] not in names] + added)
    print(f'{args.output}: {len(read_addon(args.output))} files, account {name}')


if __name__ == '__main__':
    main()
