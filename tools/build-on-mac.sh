#!/usr/bin/env bash
# Build the Zenbook A14 boot files, and optionally the USB root image, on an Apple silicon Mac.
# It follows .github/workflows/stage1-kernel.yml step by step, so keep the two in sync.
#
#   tools/build-on-mac.sh check    report what is missing; installs and changes nothing
#   tools/build-on-mac.sh esp      build zenbook-a14-usb-root-esp.zip
#   tools/build-on-mac.sh root     build root-windows.img from Apple's restore file
#
# Everything is written under A14_WORK (default ~/zenbook-a14-build), except Homebrew and rustup installs.
# "esp" uses sudo for two steps that create disk images with root-owned files.
set -euo pipefail

UNIXNU_REV=6f346bb4616a5e04e97f7d8fbc5d6a301fb2e7f4
STORAGE_REV=00ba90984e831e4c6ce30ec3d8a56e6434e9f1af
DISPLAY_REV=632d260efe314b07a481d260367b4d4984a2c4b2
ISC_REV=ca57db73c066162323e77156a9f0f1d72b1de4ff
ISC_SHA=2c74e18057449e92e51afa670dfd84e73ba6e1e5f99eedf9985f50807cc44410
RUST=1.98.0
FORMULAE=(llvm lld mtools dtc openssl@3 glslang shaderc spirv-tools bison pkgconf ninja rustup unifdef python@3.13 blacktop/tap/ipsw)
MIN_FREE_GB=100

DEVICE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
WORK="${A14_WORK:-$HOME/zenbook-a14-build}"

check() {
  local bad=0 parent="$WORK" free
  [[ "$(uname -s)" == Darwin ]] || { echo 'MISSING: this script only runs on macOS'; return 1; }
  [[ "$(uname -m)" == arm64 ]] || { echo 'MISSING: an Apple silicon Mac'; bad=1; }
  echo "macOS $(sw_vers -productVersion), $(( $(sysctl -n hw.memsize) >> 30 )) GB memory"
  while [[ ! -d "$parent" ]]; do parent="$(dirname "$parent")"; done
  free=$(( $(df -k "$parent" | awk 'NR == 2 { print $4 }') >> 20 ))
  echo "$free GB free for $WORK"
  (( free >= MIN_FREE_GB )) || { echo "MISSING: about $MIN_FREE_GB GB of free space (an estimate)"; bad=1; }
  if xcodebuild -version 2>/dev/null; then
    xcrun --sdk iphoneos --show-sdk-version >/dev/null 2>&1 ||
      { echo 'MISSING: the iOS SDK (Xcode > Settings > Components)'; bad=1; }
  else
    echo 'MISSING: full Xcode, opened once and selected with: sudo xcode-select -s /Applications/Xcode.app'
    bad=1
  fi
  command -v brew >/dev/null || { echo 'MISSING: Homebrew, from https://brew.sh'; bad=1; }
  (( bad == 0 )) && echo 'Ready.'
  return "$bad"
}

checkout() {
  local url=$1 rev=$2 dir=$3
  if [[ ! -d "$dir/.git" ]]; then
    git init -q "$dir"
    git -C "$dir" remote add origin "$url"
  fi
  if [[ "$(git -C "$dir" rev-parse -q --verify HEAD || true)" != "$rev" ]]; then
    git -C "$dir" fetch -q --depth 1 origin "$rev"
    git -C "$dir" checkout -q --detach "$rev"
  fi
}

prepare() {
  check
  mkdir -p "$WORK/tmp"
  brew install "${FORMULAE[@]}"
  local name
  for name in rustup llvm lld bison unifdef; do PATH="$(brew --prefix "$name")/bin:$PATH"; done
  PATH="$(brew --prefix python@3.13)/libexec/bin:$HOME/.cargo/bin:$PATH"
  export PATH
  rustup toolchain install "$RUST" --profile minimal --component rust-src
  checkout https://github.com/ccmd16/UniXNU "$UNIXNU_REV" "$WORK/UniXNU"
  checkout https://github.com/UniXNU/UniXNU-sheng "$STORAGE_REV" "$WORK/storage-reference"
  checkout https://github.com/UniXNU/UniXNU-sheng "$DISPLAY_REV" "$WORK/display-reference"
  cd "$WORK/UniXNU"
  ./unixnu defconfig zenbook_a14_macos_defconfig -D "$DEVICE"
}

build_esp() {
  prepare
  local tmp="$WORK/tmp" out arm_cpu
  python3 scripts/porting-record.py check --device "$DEVICE"
  ./unixnu fetch
  ./unixnu ipsw info
  ./unixnu ipsw fetch
  ./unixnu tree
  out="$(./unixnu status --json | python3 -c 'import json, sys; print(json.load(sys.stdin)["output"])')"

  curl --fail --silent --show-error --retry 3 -o "$tmp/prepare_qemu_isc.py" \
    "https://raw.githubusercontent.com/CrossDarwin/macOS-ForSheng/$ISC_REV/scripts/prepare_qemu_isc.py"
  echo "$ISC_SHA  $tmp/prepare_qemu_isc.py" | shasum -a 256 -c -
  if [[ ! -f "$tmp/YogaIscSeed.h" ]]; then
    [[ ! -e "$tmp/yoga-isc" ]] || { echo "Remove $tmp/yoga-isc, left by an interrupted run, and retry."; return 1; }
    sudo "$(command -v python3)" "$tmp/prepare_qemu_isc.py" --output "$tmp/yoga-isc"
    python3 "$DEVICE/tools/pack-yoga-isc.py" "$tmp/yoga-isc" "$tmp/YogaIscSeed.h"
  fi
  clang++ -std=c++17 -Wall -Werror -I"$DEVICE/package/yoga-usb" -I"$tmp" "$DEVICE/tests/yoga-isc.cpp" -o "$tmp/test-isc"
  "$tmp/test-isc" "$tmp/yoga-isc/isc.raw"
  python3 "$DEVICE/tools/fetch-yoga-gpu-fw.py" "$tmp/YogaGen71500Fw.h"

  export YOGA_ISC_HEADER="$tmp/YogaIscSeed.h"
  export YOGA_GPU_FW_HEADER="$tmp/YogaGen71500Fw.h"
  export YOGA_DISPLAY_REFERENCE="$WORK/display-reference"
  export YOGA_STORAGE_REFERENCE="$WORK/storage-reference"
  export YOGA_ROOT_POLICIES="$tmp/yoga-root-policies"
  export UNIXNU_OUT_DIR="$out"
  python3 "$DEVICE/tools/prepare-usb-root-ci.py" "$out/tree" "$tmp"

  arm_cpu="$out/tree/drivers/ArmCpu"
  # Each patch changes lines of the one before, so only the last one says whether all are there.
  if ! git -C "$arm_cpu" apply --reverse --check "$DEVICE/patches/armcpu/a14-cpu-look.patch" 2>/dev/null; then
    git -C "$arm_cpu" apply "$DEVICE/patches/armcpu/purwa-8-cpu.patch" "$DEVICE/patches/armcpu/a14-platform-sleep.patch" \
      "$DEVICE/patches/armcpu/a14-cpu-power.patch" "$DEVICE/patches/armcpu/a14-cpu-counts.patch" \
      "$DEVICE/patches/armcpu/a14-cpu-look.patch"
  fi
  ./unixnu build kernel --skip-prelink
  ./unixnu build prelink
  python3 - "$out/kernel/kernel.json" <<'PY'
import json
import sys
with open(sys.argv[1]) as stream:
    report = json.load(stream)
needed = {'com.apple.iokit.IOStorageFamily', 'com.apple.filesystems.apfs',
          'com.apple.iokit.IOSurface', 'com.apple.iokit.IOMobileGraphicsFamily'}
if (not report.get('mapping_complete') or report.get('missing') or report.get('stubbed')
        or not needed.issubset(report['closure'])):
    raise SystemExit('Incomplete System/Data fileset prelink')
PY

  ./unixnu build package --target RELEASE
  python3 "$DEVICE/tools/patch-darwinboot-el2.py" --driver-dir "$out/tree/drivers/DarwinBoot"
  TARGET=RELEASE UNIXNU_EDK2="$out/tree/refer/edk2" CONF_PATH="$out/package/Build/Conf" \
    CLANG_BIN="$out/toolchain/" JOBS="$(sysctl -n hw.ncpu)" \
    bash "$out/tree/scripts/build-darwinboot.sh"

  cd "$WORK"
  python3 "$DEVICE/tools/pack-stage1-esp.py" \
    --unixnu-root "$WORK/UniXNU" \
    --device-root "$DEVICE" \
    --unixnu-efi "$out/package/Build/Out/AARCH64-RELEASE/UniXNU.efi" \
    --darwinboot-efi "$out/tree/build/DarwinBoot/RELEASE_CLANGPDB/AARCH64/DarwinBoot.efi" \
    --kernel "$out/kernel/kernel.macho" \
    --root-policies "$out/tree/build/sheng-source-storage/root-policies.bin" \
    --data-seed "$tmp/yoga-data.dbr" \
    --trust-cache "$tmp/yoga.trustcache" \
    --output-dir "$WORK/stage1-out"
  echo "Boot files: $WORK/stage1-out/zenbook-a14-usb-root-esp.zip"
}

build_root() {
  prepare
  local media="$WORK/root-media"
  mkdir -p "$media/plain" "$media/restore"
  # disk_image() downloads one member of the restore file and decrypts it when Apple ships it as AEA.
  # build-usb-root.py then checks each image against the digest pinned in the OS profile.
  python3 - "$media" <<'PY'
import os
from pathlib import Path
import sys

sys.path.insert(0, 'scripts')
from unixnu.cli import parser
from unixnu.config import Context
from unixnu.ipsw import Ipsw

media = Path(sys.argv[1])
source = Ipsw(Context(parser().parse_args(['ipsw', 'info'])))
for component, relative in (('OS', 'plain/141-22233-021.dmg'),
                            ('Cryptex1,SystemOS', 'plain/141-22145-021.dmg'),
                            ('Cryptex1,AppOS', 'restore/141-22106-021.dmg')):
    image, target = source.disk_image(component), media / relative
    if image.name != target.name:
        raise SystemExit(f'{component}: expected {target.name}, the restore file has {image.name}')
    if not target.exists():
        os.link(image, target)
PY
  python3 "$DEVICE/tools/build-usb-root.py" "$media" profiles/os/macos-27.3-26C5035r/profile.toml \
    --capacity-bytes "${A14_USB_BYTES:-$((1 << 40))}"
  echo "Root image: $media/root-windows.img"
}

case "${1:-check}" in
  check) check ;;
  esp) build_esp ;;
  root) build_root ;;
  *) sed -n '2,12s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
