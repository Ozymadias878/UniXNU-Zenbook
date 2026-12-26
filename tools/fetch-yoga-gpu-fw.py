#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fetch SHA-pinned Adreno X1-45 (gen71500) firmware from upstream linux-firmware
and emit a temporary C header for the Zenbook A14 EL1 bring-up build.
Proprietary firmware blobs are never committed to the device repository.
"""
import hashlib
import os
from pathlib import Path
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

COMMIT = '15fadb6da305801f74233d07602d174e58c4a611'
SOURCES = [
    f'https://raw.githubusercontent.com/endlessm/linux-firmware/{COMMIT}/',
    'https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/',
]

FIRMWARE = (
    (
        'qcom/gen71500_gmu.bin',
        'kYogaGen71500GmuFw',
        80268,
        '5e655569c21bf964e0af1cb8a06e710b360fadba238d7d9d0dd1167a8395022c',
        '4814e4805903254c96c96c868c7a3be47f9ed7ca',
    ),
    (
        'qcom/gen71500_sqe.fw',
        'kYogaGen71500SqeFw',
        67348,
        'eee95622aa1e487e96de55469a65c5642ce9b8c724f9da768c79fe54df760eff',
        '944a6af3647c1e99b39d7bc12d870a559fe3f14f',
    ),
)


def download(rel_path):
    token = os.environ.get('GITHUB_TOKEN') or os.environ.get('GH_TOKEN')
    last_err = None
    for base in SOURCES:
        url = base + rel_path
        headers = {'User-Agent': 'unixnu-yoga-gpu-fw'}
        if token and urllib.parse.urlsplit(url).hostname == 'raw.githubusercontent.com':
            headers['Authorization'] = f'Bearer {token}'
        for attempt in range(3):
            try:
                req = urllib.request.Request(url, headers=headers)
                with urllib.request.urlopen(req, timeout=45) as resp:
                    return resp.read()
            except (OSError, urllib.error.URLError) as err:
                last_err = err
                if attempt < 2:
                    time.sleep(attempt + 1)
    raise RuntimeError(f'Failed to download {rel_path}: {last_err}')


def verify(rel_path, data, expected_len, expected_sha256, expected_blob):
    if len(data) != expected_len:
        raise ValueError(f'{rel_path}: size {len(data)} != expected {expected_len}')
    got_sha256 = hashlib.sha256(data).hexdigest()
    if got_sha256 != expected_sha256:
        raise ValueError(f'{rel_path}: sha256 {got_sha256} != expected {expected_sha256}')
    got_blob = hashlib.sha1(f'blob {len(data)}\0'.encode('ascii') + data).hexdigest()
    if got_blob != expected_blob:
        raise ValueError(f'{rel_path}: git blob {got_blob} != expected {expected_blob}')


def format_array(symbol, data):
    lines = [f'static const uint8_t {symbol}[{len(data)}] = {{']
    for i in range(0, len(data), 16):
        chunk = ', '.join(f'0x{b:02x}' for b in data[i:i + 16])
        lines.append(f'    {chunk},')
    lines.append('};')
    lines.append(f'static constexpr uint32_t {symbol}Len = {len(data)}u;')
    return '\n'.join(lines)


def main():
    if len(sys.argv) != 2:
        raise SystemExit('usage: fetch-yoga-gpu-fw.py <output-header>')
    out_path = Path(sys.argv[1])
    out_path.parent.mkdir(parents=True, exist_ok=True)
    parts = [
        '// Generated from SHA-pinned upstream linux-firmware; do not commit.',
        '#pragma once',
        '#include <stdint.h>',
        '',
    ]
    for rel_path, symbol, expected_len, expected_sha256, expected_blob in FIRMWARE:
        data = download(rel_path)
        verify(rel_path, data, expected_len, expected_sha256, expected_blob)
        parts.append(format_array(symbol, data))
        parts.append('')
        print(f'Verified {rel_path}: {len(data)} bytes sha256={expected_sha256}')
    out_path.write_text('\n'.join(parts), encoding='utf-8')
    print(f'Wrote {out_path} ({out_path.stat().st_size} bytes)')


if __name__ == '__main__':
    main()
