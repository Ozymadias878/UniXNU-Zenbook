#!/bin/bash
# Make the two pieces of the Zenbook A14 USB build that need Apple's own disk tools:
#   yoga-data.dbr   the first-install macOS Data volume, from the system image's own template
#   yoga-isc/       an empty security partition
#
#   bash make-seeds.sh check     report what is missing; changes nothing
#   bash make-seeds.sh           download Apple's system image, then make both pieces
#   bash make-seeds.sh IMAGE     use a decrypted 141-22233-021.dmg you already have
#
# The image comes from Apple's own server (11.4 GB, 14.5 GB decrypted) and is attached read-only.
# Everything is written to "work" and "out" next to this script, so the folder can sit on an external drive.
# No macOS setting, disk or volume of this Mac is changed. The Mac's password is needed because the template
# keeps its file owners.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
OS_SHA=40d8282eb8650da9b4d7437a981764c48d47ee4bdc5b8b362248f25ecbce0e70
DATA_UUID=D6B9737F-DDF2-4D54-B58C-0C465914AA11
IPSW_URL='https://updates.cdn-apple.com/2026FallSeed/53df7654-4865-4259-8dae-30177b76f104/UniversalMac_27.3_26C5035r_Restore.ipsw'
# 141-22233-021.dmg.aea is stored uncompressed at this place in the restore file.
AEA_START=4790822099
AEA_BYTES=11408506880
AEA_SHA=b7dbb5c6c3ee18ba43fcccb2e865aee008e4388f634bcfbd611b93bf9907d434
CHUNK=$((256 << 20))
# The image's key, which tools/pack-mac-seeds.py gets from Apple and puts next to this script.
KEY_FILE="$HERE/image-key.txt"
MIN_FREE_GB=20

check() {
  local bad=0 free need=$MIN_FREE_GB
  [[ "$(uname -s)" == Darwin ]] || { echo 'MISSING: this script only runs on macOS'; return 1; }
  echo "macOS $(sw_vers -productVersion)"
  if ! xcode-select -p >/dev/null 2>&1 && [[ "$(command -v python3)" == /usr/bin/python3 ]]; then
    echo 'MISSING: Python 3, from https://www.python.org/downloads/macos/'
    bad=1
  elif ! python3 -c 'import sys; sys.exit(sys.version_info < (3, 9))' 2>/dev/null; then
    echo 'MISSING: Python 3.9 or later'
    bad=1
  else
    python3 --version
  fi
  free=$(( $(df -k "$HERE" | awk 'NR == 2 { print $4 }') >> 20 ))
  echo "$free GB free for $HERE"
  if [[ ! -x /usr/bin/aea ]]; then
    echo 'MISSING: /usr/bin/aea, the macOS tool that decrypts the system image'
    bad=1
  elif ! aea_reads_pipes; then
    need=30
  fi
  (( free >= need )) || { echo "MISSING: about $need GB of free space. An external drive works too: move this folder there."; bad=1; }
  (( bad == 0 )) && echo 'Ready.'
  return "$bad"
}

range() {  # range FILE START COUNT: part of the encrypted image, retried until it is whole
  local file=$1 first=$((AEA_START + $2)) last=$((AEA_START + $2 + $3 - 1)) attempt
  for attempt in 1 2 3 4 5 6; do
    if curl --fail --silent --show-error --retry 3 --connect-timeout 30 -r "$first-$last" -o "$file" "$IPSW_URL" &&
       [[ "$(wc -c < "$file" | tr -d ' ')" == "$3" ]]; then
      return 0
    fi
    echo "Retrying a download part (attempt $attempt)" >&2
    sleep $((attempt * 5))
  done
  return 1
}

stream() {  # the whole encrypted image on standard output, one checked part at a time
  local at=0 count part="$HERE/work/part"
  while (( at < AEA_BYTES )); do
    count=$(( AEA_BYTES - at < CHUNK ? AEA_BYTES - at : CHUNK ))
    range "$part" "$at" "$count" || return 1
    cat "$part" || return 1
    at=$((at + count))
    printf '\r%d%% of the system image downloaded' $((at * 100 / AEA_BYTES)) >&2
  done
  rm -f "$part"
  echo >&2
}

aea_reads_pipes() {  # whether this macOS can decrypt while downloading; a small round trip in a temporary folder
  local dir result=1 key='base64:AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8='
  dir="$(mktemp -d)"
  echo a14 > "$dir/plain"
  if /usr/bin/aea encrypt -profile hkdf_sha256_aesctr_hmac__symmetric__none -key-value "$key" \
       -i "$dir/plain" -o "$dir/sealed" >/dev/null 2>&1 &&
     cat "$dir/sealed" | /usr/bin/aea decrypt -key-value "$key" -o "$dir/again" >/dev/null 2>&1 &&
     cmp -s "$dir/plain" "$dir/again"; then
    result=0
  fi
  rm -rf "$dir"
  return "$result"
}

fetch_image() {
  local work="$HERE/work" image="$HERE/work/141-22233-021.dmg" key
  [[ ! -f "$image" ]] || return 0
  [[ -s "$KEY_FILE" ]] || { echo "No $KEY_FILE. Make the kit again with tools/pack-mac-seeds.py."; return 1; }
  key="$(cat "$KEY_FILE")"
  mkdir -p "$work"
  if aea_reads_pipes; then
    stream | /usr/bin/aea decrypt -o "$image.partial" -key-value "$key"
  else
    stream > "$work/image.aea"
    echo "$AEA_SHA  $work/image.aea" | shasum -a 256 -c -
    /usr/bin/aea decrypt -i "$work/image.aea" -o "$image.partial" -key-value "$key"
    rm -f "$work/image.aea"
  fi
  mv "$image.partial" "$image"
}

make_seeds() {
  local image=${1:-} python out="$HERE/out"
  [[ ! -e "$out" ]] || { echo "$out exists already. Move it away and retry."; return 1; }
  check
  if [[ -z "$image" ]]; then
    fetch_image
    image="$HERE/work/141-22233-021.dmg"
  fi
  [[ -f "$image" ]] || { echo "No file at $image"; return 1; }
  python="$(command -v python3)"
  echo 'Checking the system image. This reads all 14.5 GB.'
  echo "$OS_SHA  $image" | shasum -a 256 -c -
  mkdir "$out"
  sudo "$python" "$HERE/scripts/prepare_qemu_isc.py" --output "$out/yoga-isc"
  sudo "$python" "$HERE/scripts/make-yoga-data-seed.py" "$image" "$out/yoga-data.dbr" \
    --gib 64 --volume-uuid "$DATA_UUID"
  sudo chown -R "$(id -u):$(id -g)" "$out"
  tar -C "$out" -czf "$HERE/a14-seeds.tar.gz" yoga-data.dbr yoga-isc
  shasum -a 256 "$HERE/a14-seeds.tar.gz"
  echo "Done. Send back $HERE/a14-seeds.tar.gz. The work and out folders can be deleted afterwards."
}

case "${1:-}" in
  check) check ;;
  *) make_seeds "${1:-}" ;;
esac
