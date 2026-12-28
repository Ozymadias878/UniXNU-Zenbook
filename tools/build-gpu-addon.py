#!/usr/bin/env python3
"""Build standalone macOS 27.3 UniXNU/NativeMetal (NativeAdrenoMetalV2: AIR->NIR->IR3 + PM4, zero Vulkan/Turnip)
for Adreno X1-45 (0x43030c00) + NGPUADD2 gpuaddon + 4-module TrustCache."""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

# Exact, unchanged Static + System + App 3-module TrustCache bundle from 26C5035r Erase identity.
BASE_TRUST_SHA256 = '002db2e6ee9000c891bad43247bfa9c55ad6d3b2ee62e6c0b9e1965e78926da6'

# Pinned standalone UniXNU/NativeMetal (zero metal2vulkan, zero Vulkan/Turnip runtime, zero libLLVM).
NATIVEMETAL_PIN = {
    'repository': 'https://github.com/UniXNU/NativeMetal.git',
    'commit': 'aaaa1f9b3eea57bfb38d30433fcd37c8b524a5e9',
}

PM4_SOURCES = (
    'src/ib_writer.cpp',
    'src/emitter.cpp',
    'src/sysmem_3d.cpp',
    'src/gmem_a740.cpp',
    'src/ubwc_a740.cpp',
    'src/descriptors_a740.cpp',
)

AIR_SOURCES = (
    'mtlb_parser.cpp',
    'bitcode_reader.cpp',
    'air_metadata.cpp',
    'air_to_nir.cpp',
    'ir3_pipeline.cpp',
    'air_to_nir_cabi.cpp',
    'air_cache.cpp',
)

# Static Mesa NIR + freedreno IR3 compiler archives ONLY (no Vulkan/Turnip runtime).
MESA_COMPILER_LIBS = (
    'src/freedreno/ir3/libfreedreno_ir3.a',
    'src/freedreno/isa/libir3encode.a',
    'src/freedreno/isa/libir3decode.a',
    'src/freedreno/common/libfreedreno_common.a',
    'src/compiler/nir/libnir.a',
    'src/compiler/isaspec/libisaspec.a',
    'src/compiler/libcompiler.a',
    'src/util/libmesa_util.a',
    'src/c11/impl/libmesa_util_c11.a',
    'src/util/libmesa_util_simd.a',
    'src/util/blake3/libblake3.a',
)

PAC_RENAMES = {
    '_pthread_create': '_nmb_pac_pthread_create',
    '__tlv_atexit': '_nmb_pac_tlv_atexit',
    '_atexit': '_nmb_pac_atexit',
    '___cxa_atexit': '_nmb_pac_cxa_atexit',
    '__dyld_register_func_for_add_image': '_nmb_pac_dyld_register_func_for_add_image',
    '__Unwind_Backtrace': '_nmb_pac_Unwind_Backtrace',
    '_dlsym': '_nmb_pac_dlsym',
}


def run(*cmd, **kwargs):
    print('+', ' '.join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True, **kwargs)


def checkout(path: Path, pin: dict) -> bool:
    if not path.exists():
        path.mkdir(parents=True, exist_ok=True)
        run('git', 'init', '-q', path)
        run('git', '-C', path, 'fetch', '--depth=1', pin.get('mirror', pin['repository']), pin['commit'])
        run('git', '-C', path, 'checkout', '--detach', 'FETCH_HEAD')
        return True
    rev = subprocess.check_output(['git', '-C', str(path), 'rev-parse', 'HEAD'], text=True).strip()
    if rev != pin['commit']:
        raise SystemExit(f'{path}: revision {rev} differs from pin {pin["commit"]}')
    return False


def replace_once(path: Path, old: str, new: str) -> None:
    text = path.read_text()
    if new in text:
        return
    if text.count(old) != 1:
        raise SystemExit(f'Expected 1 match in {path} for:\n{old}')
    path.write_text(text.replace(old, new, 1))


def patch_nativemetal_for_x145(nm: Path) -> None:
    """Admit Adreno X1-45 (0x43030c00), an a7xx_gen2 part like A740 with half the CCUs and GMEM (Mesa 85fda3b36405)."""
    # 1. Rust schema chip allowlist
    replace_once(
        nm / 'schema/rust/src/resource.rs',
        'pub const ADRENO740_CHIP_ID: u32 = 0x4305_0A01;\n'
        'pub const ADRENO750_CHIP_ID: u32 = 0x4305_1401;\n\n'
        '#[inline]\n'
        'pub const fn is_supported_adreno_chip(chip_id: u32) -> bool {\n'
        '    chip_id == ADRENO740_CHIP_ID || chip_id == ADRENO750_CHIP_ID\n'
        '}',
        'pub const ADRENO740_CHIP_ID: u32 = 0x4305_0A01;\n'
        'pub const ADRENO750_CHIP_ID: u32 = 0x4305_1401;\n'
        'pub const ADRENO_X145_CHIP_ID: u32 = 0x4303_0C00;\n\n'
        '#[inline]\n'
        'pub const fn is_supported_adreno_chip(chip_id: u32) -> bool {\n'
        '    chip_id == ADRENO740_CHIP_ID || chip_id == ADRENO750_CHIP_ID || chip_id == ADRENO_X145_CHIP_ID\n'
        '}',
    )
    # 2. C schema header
    replace_once(
        nm / 'schema/include/native_metal/resource_contract.h',
        '#define NM_ADRENO740_CHIP_ID              UINT32_C(0x43050a01)\n'
        '#define NM_ADRENO750_CHIP_ID              UINT32_C(0x43051401)',
        '#define NM_ADRENO740_CHIP_ID              UINT32_C(0x43050a01)\n'
        '#define NM_ADRENO750_CHIP_ID              UINT32_C(0x43051401)\n'
        '#define NM_ADRENO_X145_CHIP_ID            UINT32_C(0x43030c00)',
    )
    # 3. air-to-nir C ABI header
    replace_once(
        nm / 'cpp/air-to-nir/include/air_to_nir/air_to_nir_cabi.h',
        '#define NM_AIR_CHIP_ADRENO_740      UINT32_C(0x43050a01)\n'
        '#define NM_AIR_CHIP_ADRENO_750      UINT32_C(0x43051401)',
        '#define NM_AIR_CHIP_ADRENO_740      UINT32_C(0x43050a01)\n'
        '#define NM_AIR_CHIP_ADRENO_750      UINT32_C(0x43051401)\n'
        '#define NM_AIR_CHIP_ADRENO_X145     UINT32_C(0x43030c00)',
    )
    # 4. air-to-nir compiler creation: Mesa freedreno_devices.py lists X1-45 as 0xffff43030c00 (a7xx_gen2).
    replace_once(
        nm / 'cpp/air-to-nir/src/air_to_nir_cabi.cpp',
        '    if (chip_id != NM_AIR_CHIP_ADRENO_740 && chip_id != NM_AIR_CHIP_ADRENO_750) {\n'
        '        return NM_AIR_ERR_UNSUPPORTED_CHIP;\n'
        '    }',
        '    const bool is_x145 = (chip_id == NM_AIR_CHIP_ADRENO_X145);\n'
        '    const bool is_a740_gen2 = (chip_id == NM_AIR_CHIP_ADRENO_740) || is_x145;\n'
        '    if (!is_a740_gen2 && chip_id != NM_AIR_CHIP_ADRENO_750) {\n'
        '        return NM_AIR_ERR_UNSUPPORTED_CHIP;\n'
        '    }',
    )
    replace_once(
        nm / 'cpp/air-to-nir/src/air_to_nir_cabi.cpp',
        '    ctx->dev_id.chip_id = chip_id;\n'
        '    const struct fd_dev_info *info = fd_dev_info_raw(&ctx->dev_id);',
        '    ctx->dev_id.chip_id = is_x145 ? (0xffff00000000ull | uint64_t(chip_id)) : uint64_t(chip_id);\n'
        '    const struct fd_dev_info *info = fd_dev_info_raw(&ctx->dev_id);',
    )
    replace_once(
        nm / 'cpp/air-to-nir/src/air_to_nir_cabi.cpp',
        '    if (chip_id == NM_AIR_CHIP_ADRENO_750 ||\n'
        '        (chip_id == NM_AIR_CHIP_ADRENO_740 && !a740_early_preamble_enabled())) {',
        '    if (chip_id == NM_AIR_CHIP_ADRENO_750 ||\n'
        '        (is_a740_gen2 && !a740_early_preamble_enabled())) {',
    )
    replace_once(
        nm / 'cpp/air-to-nir/src/air_to_nir_cabi.cpp',
        '    if (!preamble_consts_disabled() &&\n'
        '        (chip_id == NM_AIR_CHIP_ADRENO_750 ||\n'
        '         (chip_id == NM_AIR_CHIP_ADRENO_740 && a740_preamble_consts_enabled()))) {',
        '    if (!preamble_consts_disabled() &&\n'
        '        (chip_id == NM_AIR_CHIP_ADRENO_750 ||\n'
        '         (is_a740_gen2 && a740_preamble_consts_enabled()))) {',
    )
    # 5. pm4-a740 emitter: treat Adreno X1-45 (a7xx_gen2) identically to A740 for UBWC/SYSMEM/FastSync fast paths.
    emitter_path = nm / 'cpp/pm4-a740/src/emitter.cpp'
    em_text = emitter_path.read_text()
    em_old = 'limits.chip_id == NM_ADRENO740_CHIP_ID'
    em_new = '(limits.chip_id == NM_ADRENO740_CHIP_ID || limits.chip_id == NM_ADRENO_X145_CHIP_ID)'
    if em_new not in em_text:
        em_count = em_text.count(em_old)
        if em_count < 8:
            raise SystemExit(f'Expected >=8 chip_id checks in {emitter_path}, found {em_count}')
        emitter_path.write_text(em_text.replace(em_old, em_new))
        print(f'Patched {em_count} A740_GEN2 chip_id checks in emitter.cpp', flush=True)
    # 5b. X1-45 hardware numbers (Mesa freedreno_devices.py "Adreno X1-45", Linux a7xx_catalog.c): 3 CCUs and
    # 1.5 MiB GMEM. Colour CCU offset is 3 * 256 KiB in sysmem mode, and 1.5 MiB - 3 * 8 KiB in GMEM mode.
    replace_once(
        nm / 'cpp/pm4-a740/include/pm4_a740/gmem_a740.h',
        '#define NM_A750_SYSMEM_VPC_ATTR_SIZE ',
        '#define NM_X145_GMEM_COLOR_CCU_OFFSET   UINT32_C(0x0017A000)\n'
        '#define NM_X145_GMEM_USABLE_BYTES       UINT32_C(0x0017A000)\n'
        '#define NM_X145_SYSMEM_COLOR_CCU_OFFSET UINT32_C(0x000C0000)\n'
        '#define NM_A750_SYSMEM_VPC_ATTR_SIZE ',
    )
    replace_once(
        nm / 'cpp/pm4-a740/include/pm4_a740/ib_writer.hpp',
        '    [[nodiscard]] bool is_a750() const { return limits_.chip_id == NM_ADRENO750_CHIP_ID; }',
        '    [[nodiscard]] bool is_a750() const { return limits_.chip_id == NM_ADRENO750_CHIP_ID; }\n'
        '    [[nodiscard]] bool is_x145() const { return limits_.chip_id == NM_ADRENO_X145_CHIP_ID; }',
    )
    gmem_path = nm / 'cpp/pm4-a740/src/gmem_a740.cpp'
    replace_once(
        gmem_path,
        '(chip_id == NM_ADRENO750_CHIP_ID) ? NM_A750_GMEM_USABLE_BYTES : NM_A740_GMEM_USABLE_BYTES;',
        '(chip_id == NM_ADRENO750_CHIP_ID) ? NM_A750_GMEM_USABLE_BYTES :\n'
        '        (chip_id == NM_ADRENO_X145_CHIP_ID) ? NM_X145_GMEM_USABLE_BYTES : NM_A740_GMEM_USABLE_BYTES;',
    )
    replace_once(
        gmem_path,
        'writer.is_a750() ? NM_A750_GMEM_COLOR_CCU_OFFSET : NM_A740_GMEM_COLOR_CCU_OFFSET;',
        'writer.is_a750() ? NM_A750_GMEM_COLOR_CCU_OFFSET :\n'
        '            writer.is_x145() ? NM_X145_GMEM_COLOR_CCU_OFFSET : NM_A740_GMEM_COLOR_CCU_OFFSET;',
    )
    for path in sorted((nm / 'cpp/pm4-a740/src').glob('*.cpp')):
        text = path.read_text()
        old = '.color_offset = 0x180000u,'
        if old in text:
            writer = 'is_x145()' if path.name == 'ib_writer.cpp' else 'writer.is_x145()'
            path.write_text(text.replace(old, f'.color_offset = {writer} ? NM_X145_SYSMEM_COLOR_CCU_OFFSET : 0x180000u,'))
            print(f'Patched {text.count(old)} sysmem CCU offsets in {path.name}', flush=True)
    writer_path = nm / 'cpp/pm4-a740/src/ib_writer.cpp'
    replace_once(writer_path, '.dword = a750 ? 0x00000000u : 0x00040004u)',
                 '.dword = (a750 || is_x145()) ? 0x00000000u : 0x00040004u)')
    replace_once(writer_path, '.dword = a750 ? 0x01585600u : 0x21585600u)',
                 '.dword = (a750 || is_x145()) ? 0x01585600u : 0x21585600u)')
    replace_once(writer_path, 'A6XX_RB_DBG_ECO_CNTL(.dword = a750 ? 0x00000001u : 0u)',
                 'A6XX_RB_DBG_ECO_CNTL(.dword = (a750 || is_x145()) ? 0x00000001u : 0u)')
    replace_once(
        nm / 'rust/metal-plan/src/layout.rs',
        '    if chip_id == ADRENO750_CHIP_ID {\n        ADRENO750_GMEM_USABLE_BYTES\n    } else {',
        '    if chip_id == ADRENO750_CHIP_ID {\n        ADRENO750_GMEM_USABLE_BYTES\n'
        '    } else if chip_id == native_metal_schema::ADRENO_X145_CHIP_ID {\n        0x0017_A000\n    } else {',
    )
    # 6. Mirror nm_v2_oslog_err into plain ASCII inside the sandbox-writable shader cache dir so host analysis sees exact Metal errors without tracev3 LZBITMAP decoding.
    replace_once(
        nm / 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm',
        '    // Driver messages carry formats, sizes, selectors and error text only, so they are public.\n'
        '    os_log(nm_v2_os_log(), "nmv2-err #%u: %{public}s", seq, msg);\n'
        '}',
        '    // Driver messages carry formats, sizes, selectors and error text only, so they are public.\n'
        '    os_log(nm_v2_os_log(), "nmv2-err #%u: %{public}s", seq, msg);\n'
        '    (void)mkdir("/private/var/tmp/NativeAdrenoMetal.cache", 0777);\n'
        '    int fd = open("/private/var/tmp/NativeAdrenoMetal.cache/nmv2-err.log", O_WRONLY | O_CREAT | O_APPEND, 0666);\n'
        '    if (fd >= 0) {\n'
        '        char line[640];\n'
        '        int ln = snprintf(line, sizeof(line), "NMV2ERR pid=%d seq=%u: %s\\n", (int)getpid(), seq, msg);\n'
        '        if (ln > 0) { ssize_t nw = write(fd, line, (size_t)(ln < (int)sizeof(line) ? ln : (int)sizeof(line) - 1)); (void)nw; }\n'
        '        close(fd);\n'
        '    }\n'
        '}',
    )
    # 7. Withhold 10-bit/XR10 capabilities matching AdrenoMetal NativeMetalCapabilities.rs so macOS 27.3
    # WindowServer prefers 8-bit BGRA scanout, and ALSO map XR10 pixel formats (550..555) in
    # nm_v2_map_mtl_pixel_format() + plane-1 R8Unorm so if SkyLight still wraps an XR10 / 'b3a8'
    # composite destination IOSurface, it never receives nil / SIGABRT.
    replace_once(
        nm / 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm',
        '- (BOOL)supportsBGR10A2 { return YES; }\n'
        '- (BOOL)supportsExtendedXR10Formats { return YES; }',
        '- (BOOL)supportsBGR10A2 { return NO; }\n'
        '- (BOOL)supportsExtendedXR10Formats { return NO; }\n'
        '- (BOOL)isRGB10A2GammaSupported { return NO; }',
    )
    replace_once(
        nm / 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm',
        '    const uint16_t fmt = bindBiPlanarYCbCr ? ycbcrFmt : nm_v2_map_mtl_pixel_format(rawMtlFmt);',
        '    if (rawMtlFmt >= 550u && rawMtlFmt <= 555u) {\n'
        '        static std::atomic<uint32_t> sXrLogCount{0u};\n'
        '        if (sXrLogCount.fetch_add(1u, std::memory_order_relaxed) < 8u) {\n'
        '            nm_v2_oslog_err("iosurface_xr10_compat mtlFmt=%llu fourcc=0x%08x plane=%lu/%zu bpr=%zu alloc=%zu %lux%lu",\n'
        '                            (unsigned long long)rawMtlFmt, (unsigned)surfFourCC,\n'
        '                            (unsigned long)plane, planeCount, bpr, allocSize,\n'
        '                            (unsigned long)desc.width, (unsigned long)desc.height);\n'
        '        }\n'
        '    }\n'
        '    const uint16_t fmt = bindBiPlanarYCbCr\n'
        '        ? ycbcrFmt\n'
        '        : (((rawMtlFmt == 550u || rawMtlFmt == 551u) && plane == 1u)\n'
        '            ? nm_v2_map_mtl_pixel_format(10u)\n'
        '            : nm_v2_map_mtl_pixel_format(rawMtlFmt));',
    )
    replace_once(
        nm / 'rust/native-metal-v2-ffi/src/lib.rs',
        '        325 => PixelFormat::Rgba32Float as u16,         // MTLPixelFormatRGB32Float\n'
        '        _ => PixelFormat::None as u16,',
        '        325 => PixelFormat::Rgba32Float as u16,         // MTLPixelFormatRGB32Float\n'
        '        // Extended XR10 formats (550..555), so WindowServer never gets nil / SIGABRT for them. It renders its layers in\n'
        '        // RGB10A8_2P_XR10 and blends them, so they need 8 bits of alpha more than 10 of colour: BGRA8, which the display\n'
        '        // driver expects in b3a8 surfaces (scripts/build-yoga-display.py). With Bgr10A2Unorm a shadow had 4 levels.\n'
        '        550 => PixelFormat::Bgra8Unorm as u16,\n'
        '        551 => PixelFormat::Bgra8UnormSrgb as u16,\n'
        '        // BGR10_XR has no alpha; BGRA10_XR has 64 bits.\n'
        '        554 | 555 => PixelFormat::Bgr10A2Unorm as u16,\n'
        '        552 | 553 => PixelFormat::Rgba16Float as u16,\n'
        '        _ => PixelFormat::None as u16,',
    )
    # 8. Mesa gives X1-45 enable_tp_ubwc_flag_hint = True and A740 not (TPL1_DBG_ECO_CNTL1 bit 18: how the texture units read the
    # flags of compressed surfaces). The variables exist for tools/gpu-check, which compares the settings on the laptop.
    replace_once(
        writer_path,
        'A6XX_TPL1_DBG_ECO_CNTL1(.dword = a750 ? 0x000c0700u : 0x00000724u)',
        'A6XX_TPL1_DBG_ECO_CNTL1(.dword = a750 ? 0x000c0700u : (is_x145() && x145_tp_ubwc_flag_hint()) ? 0x00040724u : 0x00000724u)',
    )
    replace_once(
        writer_path,
        '// 2. Adreno 740 (0x43050a01) / Adreno 750 (0x43051401) static non-context & magic registers\n',
        '// 2. Adreno 740 (0x43050a01) / Adreno 750 (0x43051401) static non-context & magic registers\n'
        '    const auto x145_tp_ubwc_flag_hint = [] {\n'
        '        static const bool on = [] { const char *e = getenv("NATIVE_METAL_X145_TP_FLAG_HINT"); return !(e && e[0] == \'0\'); }();\n'
        '        return on;\n'
        '    };\n',
    )
    # 9. No UBWC on X1-45 until tools/gpu-check has passed with it on the laptop (a14-usb-8 showed blocky gradients and shadows). Colour
    # textures are tiled instead, as the driver already does for heaps; NATIVE_METAL_DISABLE_UBWC=0 turns compression on.
    mm = nm / 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm'
    replace_once(
        mm,
        'static inline uint16_t nm_v2_heap_color_layout_for_desc(MTLTextureDescriptor *desc,\n',
        'static inline BOOL nm_v2_ubwc_disabled(uint32_t chipId) {\n'
        '    const char *e = getenv("NATIVE_METAL_DISABLE_UBWC");\n'
        '    if (e && e[0] != \'\\0\') return (e[0] != \'0\') ? YES : NO;\n'
        '    return (chipId == NM_ADRENO_X145_CHIP_ID) ? YES : NO;\n'
        '}\n'
        '// Which formats and layouts a process renders with, once each: the boot log then shows how a wrong picture was made.\n'
        'static void nm_v2_note_texture(MTLTextureDescriptor *desc, uint16_t fmt, uint16_t layout, const char *from) {\n'
        '    static std::atomic<uint64_t> seen[32];\n'
        '    if (!(desc.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite))) return;\n'
        '    const uint64_t key = 1ULL << 63 | (uint64_t)desc.pixelFormat << 32 | (uint64_t)(desc.usage & 0xffffu) << 16 |\n'
        '        (uint64_t)(desc.sampleCount & 0xfu) << 12 | (uint64_t)((desc.mipmapLevelCount > 1) ? 1u : 0u) << 11 |\n'
        '        (uint64_t)(desc.textureType & 0xfu) << 7 | (uint64_t)(desc.storageMode & 3u) << 5 | (uint64_t)(from[0] == \'h\') << 4 | layout;\n'
        '    for (auto &slot : seen) {\n'
        '        uint64_t was = slot.load(std::memory_order_relaxed);\n'
        '        if (was == key) return;\n'
        '        if (was != 0ULL || !slot.compare_exchange_strong(was, key)) { if (was == key) return; continue; }\n'
        '        nm_v2_oslog_err("target %s mtlFmt=%lu fmt=%u layout=%u usage=0x%lx store=%lu type=%lu samples=%lu mips=%lu %lux%lu", from,\n'
        '                        (unsigned long)desc.pixelFormat, (unsigned)fmt, (unsigned)layout, (unsigned long)desc.usage,\n'
        '                        (unsigned long)desc.storageMode, (unsigned long)desc.textureType, (unsigned long)desc.sampleCount,\n'
        '                        (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.width, (unsigned long)desc.height);\n'
        '        return;\n'
        '    }\n'
        '}\n\n'
        'static inline uint16_t nm_v2_heap_color_layout_for_desc(MTLTextureDescriptor *desc,\n',
    )
    replace_once(mm, '        !sDisableHeapUbwc &&\n', '        !sDisableHeapUbwc && !nm_v2_ubwc_disabled(chipId) &&\n')
    replace_once(
        mm,
        '        : nm_v2_heap_color_layout_for_desc(desc, fmt, sampleCount, mips, is3D, slices, chipId);\n\n    if (is3D && mips > 1) {',
        '        : nm_v2_heap_color_layout_for_desc(desc, fmt, sampleCount, mips, is3D, slices, chipId);\n'
        '    nm_v2_note_texture(desc, fmt, heapColorLayout, "heap");\n\n    if (is3D && mips > 1) {',
    )
    replace_once(
        mm,
        '        sDisableUbwc = (env != nullptr && env[0] == \'1\');\n',
        '        sDisableUbwc = (env != nullptr && env[0] == \'1\') || nm_v2_ubwc_disabled(nm_v2_state_chip_id(st));\n',
    )
    replace_once(
        mm,
        '    if (isDepthStencil) {\n        // D1-P0.3: Tiled 6_3 depth/stencil mip pyramids',
        '    NmA740Tiled63Layout colorTiled{};\n'
        '    const BOOL tiledColor = sDisableUbwc && !isDepthStencil && isPrivOrMem && desc.textureType == MTLTextureType2D &&\n'
        '        sampleCount == 1 && mips == 1 && layers == 1 && desc.width >= NM_A740_UBWC_MIN_WIDTH &&\n'
        '        (uint64_t)desc.width * (uint64_t)desc.height >= 16384ULL && nm_v2_is_bc_format(fmt) == 0u &&\n'
        '        nm_v2_state_chip_id(st) == NM_ADRENO_X145_CHIP_ID &&\n'
        '        nm_a740_compute_tiled63_layout((uint32_t)desc.width, (uint32_t)desc.height, fmt, 1u, 1u, &colorTiled) == NM_EMIT_OK;\n'
        '    nm_v2_note_texture(desc, fmt, (isDepthStencil || tiledColor) ? NM_LAYOUT_TILED_6_3 : NM_LAYOUT_LINEAR, "own");\n'
        '    if (isDepthStencil || tiledColor) {\n        // D1-P0.3: Tiled 6_3 depth/stencil mip pyramids',
    )
    # 10. Colour passes with a few large draws go through tile memory. The driver draws passes of more than 4 tiles straight into memory,
    # because each tile repeats the draws. On X1-45 see-through layers over a whole picture then wait for memory: 9.9 GPixel/s against 26.2
    # through tile memory, and 6.2 against 9.9 for one layer (a14-usb-49). With depth or many vertices
    # the repeats cost more than they save (triangles 678 against 82 M/s), so those stay as they are. A pass that loads its picture stays too:
    # tile memory would have to read all of it for a small change. NATIVE_METAL_X145_TILES=0 or the boot argument a14-gpu-tiles=0 turn it off.
    replace_once(emitter_path, '#include <unistd.h>\n',
                 '#include <unistd.h>\n#if defined(__APPLE__)\n#include <sys/sysctl.h>\n#endif\n')
    replace_once(
        emitter_path,
        'bool vsc_gmem_tiled_1x_enabled() {\n',
        'bool x145_tiles_enabled() {\n'
        '    static const bool enabled = []() {\n'
        '        const char *env = std::getenv("NATIVE_METAL_X145_TILES");\n'
        '        if (env && env[0] != \'\\0\') return env[0] != \'0\';\n'
        '#if defined(__APPLE__)\n'
        '        char args[1024] = {};\n'
        '        size_t size = sizeof(args) - 1u;\n'
        '        if (sysctlbyname("kern.bootargs", args, &size, nullptr, 0) == 0 && std::strstr(args, "a14-gpu-tiles=0")) return false;\n'
        '#endif\n'
        '        return true;\n'
        '    }();\n'
        '    return enabled;\n'
        '}\n\n'
        '// Whether the pass at `begin` is one colour picture, made anew by a few draws with few vertices.\n'
        'bool x145_pass_wants_tiles(uint32_t chip_id, const NmRenderPassBeginPayload &rp, const NmCommandRecord *commands, uint32_t begin, uint32_t end) {\n'
        '    if (chip_id != NM_ADRENO_X145_CHIP_ID || !x145_tiles_enabled()) return false;\n'
        '    if (rp.sample_count > 1u || rp.has_depth_stencil || rp.color_count != 1u) return false;\n'
        '    const auto &color = rp.colors[0];\n'
        '    if (color.pixel_format == NM_FMT_NONE || color.va == 0ULL || color.load_action == NM_LOAD_ACTION_LOAD ||\n'
        '        color.store_action != NM_STORE_ACTION_STORE) return false;\n'
        '    uint32_t draws = 0u;\n'
        '    uint64_t vertices = 0ULL;\n'
        '    for (uint32_t j = begin + 1u; j < end; ++j) {\n'
        '        const auto &c = commands[j];\n'
        '        switch (c.opcode) {\n'
        '            case NM_CMD_DRAW_PRIMITIVES:\n'
        '            case NM_CMD_DRAW_INDEXED_PRIMITIVES: {\n'
        '                const bool indexed = c.opcode == NM_CMD_DRAW_INDEXED_PRIMITIVES;\n'
        '                const uint64_t count = indexed ? (c.inline_args[2] & 0xFFFFFFFFu) : c.inline_args[1] >> 32;\n'
        '                const uint64_t instances = indexed ? (c.inline_args[2] >> 32) : c.inline_args[2] & 0xFFFFFFFFu;\n'
        '                vertices += count * (instances ? instances : 1u);\n'
        '                if (++draws > 256u || vertices > 1024ULL) return false;\n'
        '                break;\n'
        '            }\n'
        '            case NM_CMD_BARRIER:\n'
        '            case NM_CMD_SET_VISIBILITY_RESULT:\n'
        '            case NM_CMD_DRAW_PRIMITIVES_INDIRECT:\n'
        '            case NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT: return false;\n'
        '            default: break;\n'
        '        }\n'
        '    }\n'
        '    return draws != 0u;\n'
        '}\n\n'
        'bool vsc_gmem_tiled_1x_enabled() {\n',
    )
    text = emitter_path.read_text()
    for name, end in (('sPreferGmemTiled1xEarly', 'gmem_end_ci'), ('sPreferGmemTiled1x', 'cur_end_ci')):
        old = (f'static const bool {name} = []() {{\n'
               '                            const char *e = getenv("NATIVE_METAL_PREFER_GMEM_1X");\n'
               "                            return e && e[0] != '\\0' && e[0] != '0';\n"
               '                        }();\n')
        new = (old.replace(name, 'envPreferTiles' + ('Early' if name.endswith('Early') else '')) +
               f'                        const bool {name} = envPreferTiles{"Early" if name.endswith("Early") else ""} ||\n'
               f'                            x145_pass_wants_tiles(limits.chip_id, rp, commands, ci, {end});\n')
        if new in text:
            continue
        if text.count(old) != 1:
            raise SystemExit(f'Expected 1 match in {emitter_path} for {name}')
        text = text.replace(old, new)
    emitter_path.write_text(text)
    sysmem = nm / 'cpp/pm4-a740/src/sysmem_3d.cpp'
    # OpenGL's depths reach the viewport as macOS's OpenGL renderer wants them mapped: a depth of 0.25 came back as 0.625 = 0.25 / 2 + 0.5
    # (tools/gpu-check gl, a14-usb-12), so the viewport's near and far already hold the step from -1...1 to 0...1.
    # Its shaders do the same step for z: a quad in front of the near plane was drawn, at depth 0 (a14-usb-13). So none of the driver's own
    # -1...1 handling applies, for clipping neither.
    for condition, places in (('ext2 && ((ext2->ext2_flags & NM_EXT2_FLAG_DEPTH_CLIP_NEG1_TO_1) != 0u)', 2),
                              ('((pl.flags & NM_VIEWPORT_FLAG_DEPTH_CLIP_NEG1_TO_1) != 0u)', 1),
                              ('((flags & NM_DEPTH_BIAS_FLAG_DEPTH_CLIP_NEG1_TO_1) != 0u)', 1)):
        source = sysmem.read_text()
        found = f'const bool neg1_to_1 = {condition};'
        if source.count(found) != places:
            raise SystemExit(f'{sysmem}: expected {places} of {found!r}')
        sysmem.write_text(source.replace(found, 'constexpr bool neg1_to_1 = false;'))

    # Multisampled textures have one sample here (nm_v2_single_sample_enabled), so they copy like any other. Chess reads a depth through such
    # copies for every click, and got "MSAA textures are unsupported" (a14-usb-12).
    for name, texture in (('copyFromBuffer:toTexture:', 'd'), ('copyFromTexture:toBuffer:', 's')):
        old = (f'    if ({texture}->_desc && {texture}->_desc.sampleCount > 1) {{\n        NMV2_LOCK(_cmdBuf) {{\n'
               f'            _cmdBuf->_error = nm_make_error(NM_V2_ERR_UNSUPPORTED,\n'
               f'                                            @"{name} MSAA textures are unsupported");\n')
        replace_once(mm, old, old.replace(f'{texture}->_desc && {texture}->_desc.sampleCount > 1', f'nm_v2_tex_hw_sample_count({texture}) > 1u'))
    replace_once(
        mm,
        '        (s->_desc && (s->_desc.sampleCount > 1 || s->_desc.textureType == MTLTextureType3D)) ||\n'
        '        (d->_desc && (d->_desc.sampleCount > 1 || d->_desc.textureType == MTLTextureType3D))) {',
        '        nm_v2_tex_hw_sample_count(s) > 1u || (s->_desc && s->_desc.textureType == MTLTextureType3D) ||\n'
        '        nm_v2_tex_hw_sample_count(d) > 1u || (d->_desc && d->_desc.textureType == MTLTextureType3D)) {',
    )
    # Which copy it was, should one still be out of bounds.
    for name, texture, origin in (('copyFromBuffer:toTexture: destination', 'd', 'destinationOrigin'), ('copyFromTexture:toBuffer: source', 's', 'sourceOrigin')):
        replace_once(
            mm,
            f'_cmdBuf->_error = nm_make_error(NM_V2_ERR_INVALID_ARG, @"{name} rect out of bounds");',
            f'_cmdBuf->_error = nm_make_error(NM_V2_ERR_INVALID_ARG, [NSString stringWithFormat:@"{name} rect out of bounds: %lux%lu at %lu,%lu of %lux%lu format %lu samples %lu",\n'
            f'                (unsigned long)sourceSize.width, (unsigned long)sourceSize.height, (unsigned long){origin}.x, (unsigned long){origin}.y,\n'
            f'                (unsigned long)lw, (unsigned long)lh, (unsigned long){texture}->_desc.pixelFormat, (unsigned long){texture}->_desc.sampleCount]);',
        )
    # 10. Weather's sky (VFX) renders into a shared Depth32Float_Stencil8 texture with mip levels, and stops the app with "Unable to allocate
    # render target" without one (a14-usb-22). The driver shared only textures of one level and made no depth texture with more.
    # Depth levels follow Mesa's fdl6_layout_image: all of them TILE6_3, each a depth surface of its own at a 4 KiB boundary. The stencil
    # half is a second texture, since the sampler wants the depth levels next to each other; the driver has separate stencil attachments.
    replace_once(mm, '    BOOL _hasMipLayout;\n    uint16_t _nmPixelFormat;\n',
                 '    BOOL _hasMipLayout;\n    NMV2Texture *_mipStencil; // Stencil levels of a Depth32Float_Stencil8 texture with mip levels; _res is its depth\n'
                 '    uint16_t _nmPixelFormat;\n')
    replace_once(
        mm,
        '    NmV2Device *dev = nm_v2_dev_ptr(_device, _backendBox);\n    if (!dev || !_desc) {\n'
        '        nm_v2_oslog_err("newTextureView:%lu -> nil (invalid_parent)", (unsigned long)pixelFormat);\n',
        '    if (_mipStencil && (uint64_t)pixelFormat == 261ULL /* MTLPixelFormatX32_Stencil8 */) {\n'
        '        NMV2Texture *stencil = (NMV2Texture *)[_mipStencil newTextureViewWithPixelFormat:MTLPixelFormatStencil8 textureType:textureType\n'
        '                                                                                  levels:levelRange slices:sliceRange swizzle:swizzle];\n'
        '        if (stencil) stencil->_desc.pixelFormat = pixelFormat;\n'
        '        return stencil;\n'
        '    }\n'
        '    NmV2Device *dev = nm_v2_dev_ptr(_device, _backendBox);\n    if (!dev || !_desc) {\n'
        '        nm_v2_oslog_err("newTextureView:%lu -> nil (invalid_parent)", (unsigned long)pixelFormat);\n',
    )
    replace_once(
        mm,
        '    const uint16_t viewFmt = isX32Stencil8View\n        ? (uint16_t)NM_FMT_STENCIL8\n        : (isD32PlaneView ?',
        '    const BOOL isMipDepthStencilView = (_mipStencil != nil && pixelFormat == MTLPixelFormatDepth32Float_Stencil8);\n'
        '    const uint16_t viewFmt = isX32Stencil8View\n        ? (uint16_t)NM_FMT_STENCIL8\n        : ((isD32PlaneView || isMipDepthStencilView) ?',
    )
    replace_once(mm, '    } else if (_layout == NM_LAYOUT_TILED_6_3) {\n        // TILE6_3 allows full-surface',
                 '    } else if (_layout == NM_LAYOUT_TILED_6_3 && !_hasMipLayout) {\n        // TILE6_3 allows full-surface')
    replace_once(
        mm,
        '    view->_nmPixelFormat = viewFmt;\n    view->_layout = _layout;\n    view->_hwSampleCount = nm_v2_tex_hw_sample_count(self);\n',
        '    if (isMipDepthStencilView) {\n'
        '        view->_mipStencil = (NMV2Texture *)[_mipStencil newTextureViewWithPixelFormat:MTLPixelFormatStencil8 textureType:textureType\n'
        '                                                                               levels:levelRange slices:sliceRange];\n'
        '        if (!view->_mipStencil) return nil;\n'
        '    }\n'
        '    view->_nmPixelFormat = viewFmt;\n    view->_layout = _layout;\n    view->_hwSampleCount = nm_v2_tex_hw_sample_count(self);\n',
    )
    replace_once(
        mm,
        '            stex = (NMV2Texture *)subS;\n        }\n',
        '            stex = (NMV2Texture *)subS;\n        }\n        if (stex->_mipStencil) stex = stex->_mipStencil;\n',
    )
    replace_once(
        mm,
        '    if (nt->_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8) {\n        if (!wantDepth && !wantStencil) return tex;\n',
        '    if (nt->_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8 || nt->_mipStencil) {\n        if (!wantDepth && !wantStencil) return tex;\n',
    )
    # Copies take one level at a time, and both halves when both sides have them.
    replace_once(
        mm,
        '                                            @"copyFromTexture:toTexture: cannot write immutable read-only destination texture");\n'
        '        }\n        return;\n    }\n',
        '                                            @"copyFromTexture:toTexture: cannot write immutable read-only destination texture");\n'
        '        }\n        return;\n    }\n'
        '    if ((s->_layout == NM_LAYOUT_TILED_6_3 && (s->_hasMipLayout || s->_mipStencil)) ||\n'
        '        (d->_layout == NM_LAYOUT_TILED_6_3 && (d->_hasMipLayout || d->_mipStencil))) {\n'
        '        const BOOL both = (s->_mipStencil || s->_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8) &&\n'
        '                          (d->_mipStencil || d->_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8);\n'
        '        for (int plane = 0; plane < (both ? 2 : 1); ++plane) {\n'
        '            id<MTLTexture> side[2] = {s, d};\n'
        '            const NSUInteger level[2] = {sourceLevel, destinationLevel}, slice[2] = {sourceSlice, destinationSlice};\n'
        '            NSUInteger newLevel[2] = {sourceLevel, destinationLevel}, newSlice[2] = {sourceSlice, destinationSlice};\n'
        '            for (int k = 0; k < 2; ++k) {\n'
        '                NMV2Texture *t = (NMV2Texture *)side[k];\n'
        '                const BOOL split = t->_mipStencil || (both && t->_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8);\n'
        '                if (!split && !(t->_layout == NM_LAYOUT_TILED_6_3 && t->_hasMipLayout)) continue;\n'
        '                const MTLPixelFormat format = !split ? t->_desc.pixelFormat\n'
        '                                                     : (plane ? MTLPixelFormatX32_Stencil8 : MTLPixelFormatDepth32Float);\n'
        '                side[k] = [t newTextureViewWithPixelFormat:format textureType:MTLTextureType2D\n'
        '                                                    levels:NSMakeRange(level[k], 1) slices:NSMakeRange(slice[k], 1)];\n'
        '                if (!side[k]) {\n'
        '                    NMV2_LOCK(_cmdBuf) {\n'
        '                        _cmdBuf->_error = nm_make_error(NM_V2_ERR_INVALID_ARG, @"copyFromTexture: no such depth level or slice");\n'
        '                    }\n'
        '                    return;\n'
        '                }\n'
        '                newLevel[k] = newSlice[k] = 0;\n'
        '            }\n'
        '            [self copyFromTexture:side[0] sourceSlice:newSlice[0] sourceLevel:newLevel[0] sourceOrigin:sourceOrigin sourceSize:sourceSize\n'
        '                        toTexture:side[1] destinationSlice:newSlice[1] destinationLevel:newLevel[1] destinationOrigin:destinationOrigin];\n'
        '        }\n'
        '        return;\n'
        '    }\n',
    )
    replace_once(
        mm,
        '- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {\n    NMV2DeviceState *st = nm_v2_state(self);\n',
        '// Mesa fd6_layout.c: a level\'s pitch is the first level\'s, halved and aligned again, and its rows are aligned to the tile height.\n'
        'static BOOL nm_v2_compute_depth_mip_layout(MTLTextureDescriptor *desc, uint16_t fmt, uint32_t mips, uint32_t layers,\n'
        '                                           NmV2LinearMipLayout *out) {\n'
        '    NmA740Tiled63Layout level0{};\n'
        '    if (mips == 0u || mips > 15u || layers == 0u ||\n'
        '        nm_a740_compute_tiled63_layout((uint32_t)desc.width, (uint32_t)desc.height, fmt, 1u, 1u, &level0) != NM_EMIT_OK) {\n'
        '        return NO;\n'
        '    }\n'
        '    uint64_t at = 0;\n'
        '    for (uint32_t level = 0; level < mips; ++level) {\n'
        '        const uint32_t height = MAX((uint32_t)desc.height >> level, 1u);\n'
        '        const uint32_t pitch = (MAX(level0.pixel_pitch >> level, 1u) + level0.pitch_align_bytes - 1u) & ~(level0.pitch_align_bytes - 1u);\n'
        '        const uint32_t rows = (height + level0.height_align - 1u) & ~(level0.height_align - 1u);\n'
        '        const uint64_t size = (uint64_t)pitch * rows;\n'
        '        if ((size & 4095ULL) != 0ULL || at + size > UINT32_MAX) return NO;\n'
        '        out->level_offset[level] = (uint32_t)at;\n'
        '        out->level_pitch[level] = pitch;\n'
        '        out->level_size[level] = (uint32_t)size;\n'
        '        at += size;\n'
        '    }\n'
        '    out->width0 = (uint32_t)desc.width;\n'
        '    out->height0 = (uint32_t)desc.height;\n'
        '    out->mip_levels = mips;\n'
        '    out->array_layers = layers;\n'
        '    out->cpp = level0.cpp;\n'
        '    out->pitchalign_shift = level0.pitchalign_rel + 6u;\n'
        '    out->layer_size_bytes = (uint32_t)at;\n'
        '    out->total_bo_bytes = at * layers;\n'
        '    return YES;\n'
        '}\n\n'
        '- (id<MTLTexture>)newDepthMipTextureWithDescriptor:(MTLTextureDescriptor *)desc format:(uint16_t)fmt {\n'
        '    NMV2DeviceState *st = nm_v2_state(self);\n'
        '    const BOOL hasStencil = (fmt == NM_FMT_DEPTH32_FLOAT_STENCIL8);\n'
        '    const uint16_t plane = hasStencil ? (uint16_t)NM_FMT_DEPTH32_FLOAT : fmt;\n'
        '    NmV2LinearMipLayout layout{};\n'
        '    if (!nm_v2_compute_depth_mip_layout(desc, plane, (uint32_t)desc.mipmapLevelCount, (uint32_t)nm_v2_total_slices_for_desc(desc), &layout)) {\n'
        '        nm_v2_log_nil_tex("newTextureWithDescriptor:", "depth_mips_layout_err", desc, fmt, 0);\n'
        '        return nil;\n'
        '    }\n'
        '    NMV2Texture *stencil = nil;\n'
        '    if (hasStencil) {\n'
        '        MTLTextureDescriptor *half = [desc copy];\n'
        '        half.pixelFormat = MTLPixelFormatStencil8;\n'
        '        stencil = (NMV2Texture *)[self newDepthMipTextureWithDescriptor:half format:NM_FMT_STENCIL8];\n'
        '        if (!stencil) return nil;\n'
        '    }\n'
        '    NmV2ResourceInfo info{};\n'
        '    int32_t rc = NM_V2_OK;\n'
        '    for (int attempt = 0; attempt < 2; ++attempt) {\n'
        '        info = NmV2ResourceInfo{};\n'
        '        rc = nm_v2_resource_alloc_with_layout(st->_dev, NM_RES_TEXTURE_2D, layout.total_bo_bytes, 4096, plane, NM_LAYOUT_TILED_6_3,\n'
        '                                              (uint32_t)desc.width, (uint32_t)desc.height, layout.level_pitch[0], 0, &info);\n'
        '        if (rc == NM_V2_OK) break;\n'
        '        if (attempt == 0) [st _reclaimGpuMemoryForAllocFailure];\n'
        '    }\n'
        '    if (rc != NM_V2_OK) {\n'
        '        nm_v2_log_nil_tex("newTextureWithDescriptor:", "depth_mips_alloc_err", desc, fmt, rc, st->_dev);\n'
        '        return nil;\n'
        '    }\n'
        '    NMV2Texture *tex = [[NMV2Texture alloc] init];\n'
        '    tex->_device = (id<MTLDevice>)self;\n'
        '    tex->_backendBox = st->_backendBox;\n'
        '    tex->_res = info;\n'
        '    tex->_desc = [desc copy];\n'
        '    tex->_bytesPerRow = layout.level_pitch[0];\n'
        '    tex->_bytesPerImage = (NSUInteger)layout.layer_size_bytes;\n'
        '    tex->_layerSizeBytes = layout.layer_size_bytes;\n'
        '    tex->_mipLayout = layout;\n'
        '    tex->_hasMipLayout = YES;\n'
        '    tex->_mipStencil = stencil;\n'
        '    tex->_nmPixelFormat = plane;\n'
        '    tex->_layout = NM_LAYOUT_TILED_6_3;\n'
        '    tex->_hwSampleCount = 1u;\n'
        '    nm_v2_init_swizzle_from_channels(desc.swizzle, tex->_swizzle);\n'
        '    return tex;\n'
        '}\n\n'
        '// _MTLDevice makes a shared texture over an IOSurface, which holds one linear level. Any other shared texture works in the process that\n'
        '// makes it; it has no handle to give to another one.\n'
        '- (id<MTLTexture>)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)desc {\n'
        '    typedef NS_RETURNS_RETAINED id<MTLTexture> (*Create)(id, SEL, MTLTextureDescriptor *);\n'
        '    static const Create create = (Create)class_getMethodImplementation(objc_getClass("_MTLDevice"), @selector(newSharedTextureWithDescriptor:));\n'
        '    id<MTLTexture> shared = create(self, _cmd, desc);\n'
        '    if (shared || !desc) return shared;\n'
        '    static std::atomic<uint32_t> told{0u};\n'
        '    if (told.fetch_add(1u, std::memory_order_relaxed) < 4u) {\n'
        '        nm_v2_oslog_err("newSharedTextureWithDescriptor: private to this process (mtlFmt=%lu type=%lu %lux%lu mips=%lu arr=%lu samp=%lu usage=0x%lx)",\n'
        '                        (unsigned long)desc.pixelFormat, (unsigned long)desc.textureType, (unsigned long)desc.width, (unsigned long)desc.height,\n'
        '                        (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.arrayLength, (unsigned long)desc.sampleCount,\n'
        '                        (unsigned long)desc.usage);\n'
        '    }\n'
        '    return [self newTextureWithDescriptor:desc];\n'
        '}\n\n'
        '- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {\n    NMV2DeviceState *st = nm_v2_state(self);\n',
    )
    replace_once(
        mm,
        '        // D1-P0.3: Tiled 6_3 depth/stencil mip pyramids are not yet implemented; reject mips > 1 honestly.\n',
        '        if (isDepthStencil && mips > 1 && !is3D && sampleCount == 1) return [self newDepthMipTextureWithDescriptor:desc format:fmt];\n'
        '        // D1-P0.3: Tiled 6_3 depth/stencil mip pyramids are not yet implemented; reject mips > 1 honestly.\n',
    )
    # A depth attachment has to be tiled, so a linear surface is no use for one.
    replace_once(mm, '    if (fmt == NM_FMT_NONE || nm_v2_is_bc_format(fmt) != 0u) {\n        return nil;\n    }\n    const uint32_t bpp = nm_v2_bytes_per_pixel(fmt);\n    const NSUInteger bpr = [self requiredLinearTextureBytesPerRowForDescriptor:desc];\n    const uint64_t rows',
                 '    if (fmt == NM_FMT_NONE || nm_v2_is_bc_format(fmt) != 0u || nm_v2_is_depth_stencil_format(fmt)) {\n        return nil;\n    }\n    const uint32_t bpp = nm_v2_bytes_per_pixel(fmt);\n    const NSUInteger bpr = [self requiredLinearTextureBytesPerRowForDescriptor:desc];\n    const uint64_t rows')
    # An app's shader source goes to Apple's compiler service first, as on a Mac. The driver ran Apple's compiler inside the app, and when that
    # crashes (libGPUCompilerImplLazy, address 8) the app is gone with it. The driver's own way stays for WindowServer, for programs whose
    # sandbox keeps them from the service, and with NATIVE_METAL_COMPILE_INSIDE=1.
    replace_once(
        mm,
        '- (id<MTLLibrary>)_nmV2WrapAppleLibrary:(id)mtlLib sourceName:(const char *)srcName error:(NSError **)error {\n',
        '// What the answer of Apple\'s compiler service means.\n'
        'enum class NMV2ServiceAnswer { SourceIsWrong, Unreachable, Died };\n'
        'static NMV2ServiceAnswer nm_v2_service_answer(const char *text) {\n'
        '    if (!text) return NMV2ServiceAnswer::Unreachable;\n'
        '    // Apple\'s compiler names the line of a mistake: "program_source:3:5: error: ...".\n'
        '    if (strstr(text, "program_source")) return NMV2ServiceAnswer::SourceIsWrong;\n'
        '    // It was there and went away over this source, also when tried again. Inside the app the same source would take the app along.\n'
        '    if (strstr(text, "XPC_ERROR_CONNECTION_INTERRUPTED")) return NMV2ServiceAnswer::Died;\n'
        '    if (strstr(text, "XPC_ERROR") || strstr(text, "service") || !strstr(text, "error: ")) return NMV2ServiceAnswer::Unreachable;\n'
        '    return NMV2ServiceAnswer::SourceIsWrong;\n'
        '}\n'
        'static std::atomic<bool> sNMV2ServiceUsable{true};\n'
        'static bool nm_v2_use_compiler_service(void) {\n'
        '    static const bool wanted = []() {\n'
        '        const char *inside = getenv("NATIVE_METAL_COMPILE_INSIDE"), *prog = getprogname();\n'
        '        return !(inside && inside[0] == \'1\') && !(prog && strcmp(prog, "WindowServer") == 0);\n'
        '    }();\n'
        '    return wanted && sNMV2ServiceUsable.load(std::memory_order_relaxed);\n'
        '}\n\n'
        '- (id<MTLLibrary>)_nmV2WrapAppleLibrary:(id)mtlLib sourceName:(const char *)srcName error:(NSError **)error {\n',
    )
    replace_once(
        mm,
        '        NSString *warnings = nil;\n        NSString *failure = nil;\n        const char *optStr = compileArgs.UTF8String ?: "";\n',
        '        NSString *warnings = nil;\n        NSString *failure = nil;\n'
        '        NSData *metallib = nil;\n'
        '        Class serviceCls = nm_v2_use_compiler_service() ? nm_v2_device_superclass() : Nil;\n'
        '        if (serviceCls && class_respondsToSelector(serviceCls, @selector(newLibraryWithSource:options:error:))) {\n'
        '            MTLCompileOptions *serviceOptions = options;\n'
        '            if (!serviceOptions) {\n'
        '                // The language that nm_v2_msl_compile_args takes for a caller without options.\n'
        '                serviceOptions = [MTLCompileOptions new];\n'
        '                serviceOptions.languageVersion = MTLLanguageVersion3_1;\n'
        '            }\n'
        '            NSError *serviceError = nil;\n'
        '            struct objc_super serviceSup = { self, serviceCls };\n'
        '            id appleLib = CFBridgingRelease(\n'
        '                ((void *(*)(struct objc_super *, SEL, NSString *, MTLCompileOptions *, NSError **))objc_msgSendSuper)(\n'
        '                    &serviceSup, @selector(newLibraryWithSource:options:error:), source, serviceOptions, &serviceError));\n'
        '            if (appleLib) {\n'
        '                NSError *wrapError = nil;\n'
        '                if (id<MTLLibrary> wrapped = [self _nmV2WrapAppleLibrary:appleLib sourceName:"newLibraryWithSource:" error:&wrapError]) {\n'
        '                    if ([wrapped isKindOfClass:[NMV2Library class]]) metallib = ((NMV2Library *)wrapped)->_metallibData;\n'
        '                }\n'
        '            } else {\n'
        '                const NMV2ServiceAnswer answer = nm_v2_service_answer(serviceError.localizedDescription.UTF8String);\n'
        '                if (answer != NMV2ServiceAnswer::Unreachable) {\n'
        '                    nm_v2_oslog_err("newLibraryWithSource failed (compiler service): %.240s", serviceError.localizedDescription.UTF8String ?: "");\n'
        '                    if (error) *error = serviceError;\n'
        '                    return nil;\n'
        '                }\n'
        '                sNMV2ServiceUsable.store(false, std::memory_order_relaxed);\n'
        '                nm_v2_diag_logf("compiler service not reachable, compiling inside: %.200s", serviceError.localizedDescription.UTF8String ?: "nil");\n'
        '            }\n'
        '        }\n'
        '        const char *optStr = compileArgs.UTF8String ?: "";\n',
    )
    replace_once(
        mm,
        '        static std::mutex sPcmInitLock;\n        NSData *metallib = nil;\n        if (!sPcmReady.load(std::memory_order_acquire)) {\n',
        '        static std::mutex sPcmInitLock;\n        if (metallib) {\n            // The service has done it.\n        } else if (!sPcmReady.load(std::memory_order_acquire)) {\n',
    )
    descriptors = nm / 'cpp/pm4-a740/src/descriptors_a740.cpp'
    replace_once(
        descriptors,
        '            params->tex_type == NM_A740_TEX_BUFFER || mips > 1u) {\n            return NM_EMIT_FAIL(NM_EMIT_ERR_UNSUPPORTED_FEATURE);\n',
        '            params->tex_type == NM_A740_TEX_BUFFER ||\n'
        '            (mips > 1u && (samples > 1u || !(params->pixel_format == NM_FMT_DEPTH16_UNORM || params->pixel_format == NM_FMT_DEPTH32_FLOAT ||\n'
        '                                             params->pixel_format == NM_FMT_STENCIL8)))) {\n'
        '            return NM_EMIT_FAIL(NM_EMIT_ERR_UNSUPPORTED_FEATURE);\n',
    )
    ffi = nm / 'rust/native-metal-v2-ffi/src/lib.rs'
    replace_once(
        ffi,
        '        if view_layout != parent_desc.layout\n            || (!d32fs8_plane_ok\n',
        '        // A mip level of a depth texture is a surface of its own, right behind the level before it, with a pitch of its own (Mesa\n'
        '        // fd6_layout.c). The descriptor does not say how many levels a layer has, so a later layer has to fit one of the possible sizes.\n'
        '        let depth_level_ok = parent_desc.layout == ImageLayout::Tiled6_3 as u16\n'
        '            && parent_samples == 1\n'
        '            && pixel_format == parent_desc.pixel_format\n'
        '            && (pixel_format == PixelFormat::Depth16Unorm as u16\n'
        '                || pixel_format == PixelFormat::Depth32Float as u16\n'
        '                || pixel_format == PixelFormat::Stencil8 as u16)\n'
        '            && metal_plan::compute_tiled63_layout(parent_desc.width, parent_desc.height, pixel_format, 1, 1).is_some_and(|t| {\n'
        '                let levels = 32 - parent_desc.width.max(parent_desc.height).leading_zeros();\n'
        '                let mut ends = Vec::with_capacity(levels as usize);\n'
        '                let mut found = None;\n'
        '                let mut at = 0u64;\n'
        '                for level in 0..levels {\n'
        '                    let pitch = (parent_desc.stride_bytes >> level).max(1).next_multiple_of(t.pitch_align_bytes);\n'
        '                    let rows = (parent_desc.height >> level).max(1).next_multiple_of(t.height_align);\n'
        '                    let size = u64::from(pitch) * u64::from(rows);\n'
        '                    if width == (parent_desc.width >> level).max(1)\n'
        '                        && height == (parent_desc.height >> level).max(1)\n'
        '                        && stride_bytes == pitch\n'
        '                        && view_size_bytes >= size\n'
        '                    {\n'
        '                        found = Some((level as usize, at));\n'
        '                    }\n'
        '                    at += size;\n'
        '                    ends.push(at);\n'
        '                }\n'
        '                found.is_some_and(|(level, start)| {\n'
        '                    byte_offset >= start\n'
        '                        && ends.iter().skip(level.max(1)).any(|&layer| {\n'
        '                            layer <= parent_desc.gpu_addr.size_bytes\n'
        '                                && (byte_offset == start\n'
        '                                    || (parent_desc.gpu_addr.size_bytes % layer == 0 && (byte_offset - start) % layer == 0))\n'
        '                        })\n'
        '                })\n'
        '            });\n'
        '        if view_layout != parent_desc.layout\n            || (!d32fs8_plane_ok && !depth_level_ok\n',
    )
    replace_once(
        ffi,
        '    #[test]\n    fn stage_b_run9_followup_regressions',
        '    #[test]\n'
        '    fn depth_mip_level_views() {\n'
        '        let mock = backend_xnu_adreno::transport::MockXnuTransport::default();\n'
        '        let dev = device_create_with_backend(XnuAdrenoBackend::new(mock, 1).expect("connect mock backend"));\n'
        '        for (format, width, height, levels, layers) in [\n'
        '            (PixelFormat::Depth32Float, 16u32, 16u32, 4u32, 1u64),\n'
        '            (PixelFormat::Stencil8, 16, 16, 4, 1),\n'
        '            (PixelFormat::Depth32Float, 1000, 700, 4, 1),\n'
        '            (PixelFormat::Stencil8, 1000, 700, 4, 1),\n'
        '            (PixelFormat::Depth16Unorm, 1025, 33, 11, 3),\n'
        '        ] {\n'
        '            let t = metal_plan::compute_tiled63_layout(width, height, format as u16, 1, 1).unwrap();\n'
        '            let mut places = Vec::new();\n'
        '            let mut layer = 0u64;\n'
        '            for level in 0..levels {\n'
        '                let pitch = (t.pixel_pitch >> level).max(1).next_multiple_of(t.pitch_align_bytes);\n'
        '                let size = u64::from(pitch) * u64::from((height >> level).max(1).next_multiple_of(t.height_align));\n'
        '                places.push((layer, size, pitch, (width >> level).max(1), (height >> level).max(1)));\n'
        '                layer += size;\n'
        '            }\n'
        '            let mut whole = NmV2ResourceInfo::default();\n'
        '            assert_eq!(\n'
        '                nm_v2_resource_alloc_with_layout(\n'
        '                    dev, ResourceKind::Texture2D as u16, layer * layers, 4096, format as u16, ImageLayout::Tiled6_3 as u16,\n'
        '                    width, height, t.pixel_pitch, 0, &mut whole,\n'
        '                ),\n'
        '                NM_V2_OK\n'
        '            );\n'
        '            let view = |offset: u64, size: u64, pitch: u32, w: u32, h: u32| {\n'
        '                let mut out = NmV2ResourceInfo::default();\n'
        '                nm_v2_resource_create_view_with_layout(\n'
        '                    dev, whole.token_id, whole.token_generation, whole.token_kind, whole.token_flags, ResourceKind::TextureView as u16,\n'
        '                    ImageLayout::Tiled6_3 as u16, offset, size, format as u16, w, h, pitch, &mut out,\n'
        '                )\n'
        '            };\n'
        '            for slice in 0..layers {\n'
        '                for (level, &(at, size, pitch, w, h)) in places.iter().enumerate() {\n'
        '                    let at = at + slice * layer;\n'
        '                    assert_eq!(view(at, size, pitch, w, h), NM_V2_OK, "{format:?} {width}x{height} slice {slice} level {level}");\n'
        '                    assert_ne!(view(at + 2048, size, pitch, w, h), NM_V2_OK);\n'
        '                    assert_ne!(view(at, size - 4096, pitch, w, h), NM_V2_OK);\n'
        '                    assert_ne!(view(at, size, pitch * 2, w, h), NM_V2_OK);\n'
        '                    assert_ne!(view(at, size, pitch, w + 1, h), NM_V2_OK);\n'
        '                }\n'
        '            }\n'
        '        }\n'
        '        nm_v2_device_destroy(dev);\n'
        '    }\n'
        '\n'
        '    #[test]\n    fn stage_b_run9_followup_regressions',
    )
    print('Patched UniXNU/NativeMetal for Adreno X1-45 (0x43030c00 / Mesa 0xffff43030c00)', flush=True)


def finish_pictures(nm: Path) -> None:
    """A picture that the CPU copies out of a texture is complete.

    Two photos of Photo Booth (1440x960, a14-usb-65) were black above a ragged line: Core Image copied the picture row by row while the
    GPU still drew it. Which wait ended early is not known. So getBytes: waits by itself for the jobs that use the texture, looks once
    more after the copy, and says in the log what it found; and a wait that the kernel refuses is tried again before it counts as a fault.
    """
    ffi = nm / 'rust/native-metal-v2-ffi/src/lib.rs'
    replace_once(
        ffi,
        '#[unsafe(no_mangle)]\npub extern "C" fn nm_v2_device_set_priority(\n',
        """/// Waits for fences that the kernel refused, not counting those that ran out of time: how many, and its last answer.
static WAIT_REFUSALS: AtomicU64 = AtomicU64::new(0);
static WAIT_LAST_REFUSAL: AtomicU64 = AtomicU64::new(0);

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_wait_refusals(out_last: *mut u32) -> u64 {
    if !out_last.is_null() {
        unsafe { *out_last = WAIT_LAST_REFUSAL.load(Ordering::Relaxed) as u32 };
    }
    WAIT_REFUSALS.load(Ordering::Relaxed)
}

/// Waits until the GPU is done with every job that uses this resource or the one it is a view of. `out_fence` is the last such job that was
/// not finished yet, 0 if there was none.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_wait_gpu(
    dev: *mut NmV2Device,
    token_id: u64,
    token_generation: u32,
    token_kind: u16,
    token_flags: u16,
    timeout_ns: u64,
    out_fence: *mut u64,
) -> i32 {
    guard_ffi(|| {
        if !out_fence.is_null() {
            unsafe { *out_fence = 0 };
        }
        if dev.is_null() || token_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let mut last = 0u64;
        {
            let d = unsafe { &*dev };
            let Ok(mut g) = d.inner.lock() else {
                return NM_V2_ERR_FAULT;
            };
            g.poll_status_page_retire();
            let tok = token_from_raw(token_id, token_generation, token_kind, token_flags);
            for t in [tok, g.root_bo_token(tok)] {
                if let Ok(res) = g.registry.get_live(t) {
                    res.last_use_fences.for_each_fence(|f| last = last.max(f.value));
                }
            }
        }
        if last == 0 {
            return NM_V2_OK;
        }
        if !out_fence.is_null() {
            unsafe { *out_fence = last };
        }
        nm_v2_wait_fence(dev, last, timeout_ns)
    })
}

/// Drops what the CPU's caches hold of a resource, whatever the driver believes about them.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_refresh_cpu_view(
    dev: *mut NmV2Device,
    token_id: u64,
    token_generation: u32,
    token_kind: u16,
    token_flags: u16,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || token_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(mut g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let root = g.root_bo_token(token_from_raw(token_id, token_generation, token_kind, token_flags));
        match g.backend.make_cpu_visible(root) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_BACKEND,
        }
    })
}

/// The kernel's wait for a fence, tried again for up to 100 ms when it answers anything but "done" or "time ran out" while the GPU is fine.
#[cfg(all(target_os = "macos", not(test), not(feature = "host-mock")))]
fn wait_fence_patiently(
    d: &NmV2Device,
    connect: backend_xnu_adreno::transport::iokit::IoConnect,
    selector: u32,
    fence_value: u64,
    timeout_ns: u64,
) -> Result<(), backend_xnu_adreno::XnuAdrenoError> {
    let began = std::time::Instant::now();
    loop {
        let left = timeout_ns.saturating_sub(began.elapsed().as_nanos() as u64);
        let err = match backend_xnu_adreno::transport::iokit::wait_fence_tunnel_raw(connect, selector, fence_value, left) {
            Ok(()) => return Ok(()),
            Err(e) => e,
        };
        let backend_xnu_adreno::XnuAdrenoError::IoKitError { status, .. } = &err else {
            return Err(err);
        };
        if *status == K_IORETURN_TIMEOUT {
            return Err(err);
        }
        WAIT_LAST_REFUSAL.store(u64::from(*status as u32), Ordering::Relaxed);
        WAIT_REFUSALS.fetch_add(1, Ordering::Relaxed);
        let page = d
            .status_page_ptr
            .and_then(|p| XnuAdrenoBackend::<ActiveTransport>::peek_status_page_retired(p));
        match page {
            Some((flags, submitted, retired, _)) if (flags & backend_xnu_adreno::abi::status_page::FLAG_POISONED) == 0 => {
                let f = fence_value as u32;
                if (submitted.wrapping_sub(f) as i32) >= 0 && (retired.wrapping_sub(f) as i32) >= 0 {
                    return Ok(());
                }
            }
            _ => return Err(err),
        }
        if began.elapsed() >= std::time::Duration::from_millis(100) {
            return Err(err);
        }
        std::thread::sleep(std::time::Duration::from_millis(1));
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_set_priority(
""",
    )
    replace_once(
        ffi,
        '                    match backend_xnu_adreno::transport::iokit::wait_fence_tunnel_raw(\n'
        '                        connect,\n'
        '                        selector,\n'
        '                        fence_value,\n'
        '                        timeout_ns,\n'
        '                    ) {\n'
        '                        Ok(()) => {\n'
        '                            if let Some(sp_ptr) = d.status_page_ptr {\n',
        '                    match wait_fence_patiently(d, connect, selector, fence_value, timeout_ns) {\n'
        '                        Ok(()) => {\n'
        '                            if let Some(sp_ptr) = d.status_page_ptr {\n',
    )
    replace_once(
        ffi,
        '    #[test]\n    fn stage_b_run9_followup_regressions',
        """    #[test]
    fn wait_for_the_jobs_of_a_resource() {
        let mock = backend_xnu_adreno::transport::MockXnuTransport::default();
        let dev = device_create_with_backend(XnuAdrenoBackend::new(mock, 1).expect("connect mock backend"));
        let mut res = NmV2ResourceInfo::default();
        assert_eq!(
            nm_v2_resource_alloc(dev, ResourceKind::Buffer as u16, 4096, 4096, PixelFormat::None as u16, 4096, 1, 4096, 0, &mut res),
            NM_V2_OK
        );
        let wait = |fence: &mut u64| {
            nm_v2_resource_wait_gpu(dev, res.token_id, res.token_generation, res.token_kind, res.token_flags, 1_000_000_000, fence)
        };
        let mut fence = 7u64;
        assert_eq!(wait(&mut fence), NM_V2_OK);
        assert_eq!(fence, 0, "no job uses it");
        assert_eq!(
            nm_v2_resource_refresh_cpu_view(dev, res.token_id, res.token_generation, res.token_kind, res.token_flags),
            NM_V2_OK
        );
        // A job on it that the driver has submitted and not seen finished.
        let as_gen = unsafe { (*dev).inner.lock().unwrap().backend.address_space_generation() };
        let job = NmFenceToken::new(BackendKind::XnuAdreno as u32, 0, as_gen, 5);
        {
            let mut g = unsafe { (*dev).inner.lock().unwrap() };
            let mut leases = metal_plan::resource::ResourceLeaseSet::default();
            leases.insert_no_tx(token_from_raw(res.token_id, res.token_generation, res.token_kind, res.token_flags), 2);
            g.registry.acquire_leases(&leases, job).unwrap();
        }
        let _ = wait(&mut fence);
        assert_eq!(fence, 5, "the job that uses it");
        nm_v2_device_destroy(dev);
    }

    #[test]
    fn stage_b_run9_followup_regressions""",
    )
    replace_once(
        nm / 'objc/NativeAdrenoMetalV2/NativeMetalV2FFI.h',
        'int32_t nm_v2_device_wait_idle(NmV2Device *dev, uint64_t timeout_ns);\n',
        'int32_t nm_v2_device_wait_idle(NmV2Device *dev, uint64_t timeout_ns);\n'
        'uint64_t nm_v2_wait_refusals(uint32_t *out_last);\n'
        'int32_t nm_v2_resource_wait_gpu(NmV2Device *dev, uint64_t token_id, uint32_t token_generation, uint16_t token_kind,\n'
        '                                uint16_t token_flags, uint64_t timeout_ns, uint64_t *out_fence);\n'
        'int32_t nm_v2_resource_refresh_cpu_view(NmV2Device *dev, uint64_t token_id, uint32_t token_generation, uint16_t token_kind,\n'
        '                                        uint16_t token_flags);\n',
    )
    mm = nm / 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm'
    # Command buffers that an app has committed and the driver has not handed to the GPU yet. One that waits for an event is not counted: the
    # app may be about to send that event itself.
    replace_once(mm, '    std::atomic<uint64_t> _diagInlineSubmitCount;\n',
                 '    std::atomic<uint64_t> _diagInlineSubmitCount;\n    std::atomic<uint32_t> _committedNotSubmitted;\n')
    replace_once(mm, '    _diagInlineSubmitCount.store(0ULL, std::memory_order_relaxed);\n',
                 '    _diagInlineSubmitCount.store(0ULL, std::memory_order_relaxed);\n'
                 '    _committedNotSubmitted.store(0u, std::memory_order_relaxed);\n')
    replace_once(mm, '    BOOL _waitFlagAtCommit;\n', '    BOOL _waitFlagAtCommit;\n    BOOL _countedNotSubmitted;\n')
    replace_once(mm, '        cb->_committedFlag = YES;\n        newlyCommitted = YES;\n',
                 '        cb->_committedFlag = YES;\n        newlyCommitted = YES;\n'
                 '        if (commitSt && !cb->_waitFlagAtCommit) {\n'
                 '            cb->_countedNotSubmitted = YES;\n'
                 '            commitSt->_committedNotSubmitted.fetch_add(1u, std::memory_order_acq_rel);\n'
                 '        }\n')
    replace_once(
        mm,
        '    NMV2DeviceState *st = nm_v2_state(_device);\n    uint64_t submittedFence = 0;\n    uint64_t lastAsyncSegFence = 0;\n',
        '    NMV2DeviceState *st = nm_v2_state(_device);\n'
        '    struct SubmittedScope {   // However this method ends, the command buffer is no longer one that waits to be submitted.\n'
        '        NMV2CommandBuffer *cb;\n'
        '        ~SubmittedScope() {\n'
        '            if (!cb->_countedNotSubmitted) return;\n'
        '            cb->_countedNotSubmitted = NO;\n'
        '            if (NMV2DeviceState *state = cb->_deviceState) state->_committedNotSubmitted.fetch_sub(1u, std::memory_order_acq_rel);\n'
        '        }\n'
        '    } submittedScope{self};\n'
        '    uint64_t submittedFence = 0;\n    uint64_t lastAsyncSegFence = 0;\n',
    )
    replace_once(
        mm,
        '- (void)getBytes:(void *)pixelBytes\n'
        '     bytesPerRow:(NSUInteger)bytesPerRow\n'
        '   bytesPerImage:(NSUInteger)bytesPerImage\n'
        '      fromRegion:(MTLRegion)region\n'
        '     mipmapLevel:(NSUInteger)level\n'
        '           slice:(NSUInteger)slice {\n'
        '    if (_desc && _desc.sampleCount > 1) {\n',
        """// The GPU is done with a texture before the CPU copies it. Apps wait for their command buffer themselves, so this finds nothing to wait for
// unless such a wait ended too early; then it says so.
static void nm_v2_wait_for_drawing(NMV2Texture *tex, NSUInteger width, NSUInteger height) {
    static std::atomic<uint32_t> sLines{0u}, sInVain{0u};
    NMV2DeviceState *st = nm_v2_state(tex->_device);
    NmV2Device *dev = nm_v2_dev_ptr(tex->_device, tex->_backendBox);
    if (!dev || tex->_res.token_id == 0) return;
    const uint64_t began = nm_v2_uptime_ns();
    const uint32_t queued = st ? st->_committedNotSubmitted.load(std::memory_order_acquire) : 0u;
    if (queued != 0u && tNMV2ActiveSubmitQueue == nullptr && sInVain.load(std::memory_order_relaxed) < 4u) {
        while (st->_committedNotSubmitted.load(std::memory_order_acquire) != 0u) {
            if (nm_v2_uptime_ns() - began > 50000000ULL) {
                sInVain.fetch_add(1u, std::memory_order_relaxed);
                break;
            }
            usleep(200);
        }
    }
    uint64_t fence = 0;
    const int32_t rc = nm_v2_resource_wait_gpu(dev, tex->_res.token_id, tex->_res.token_generation, tex->_res.token_kind,
                                               tex->_res.token_flags, 2000000000ULL, &fence);
    const uint64_t waited = (nm_v2_uptime_ns() - began) / 1000ULL;
    if (rc == NM_V2_OK && (fence == 0 || waited < 200ULL) && queued == 0u) return;
    if (sLines.fetch_add(1u, std::memory_order_relaxed) >= 12u) return;
    uint32_t last = 0;
    const uint64_t refusals = nm_v2_wait_refusals(&last);
    nm_v2_oslog_err("getBytes %lux%lu came before its drawing was done: waited %llu us for job %llu, rc=%d, not submitted=%u, refused waits=%llu last=%x",
                    (unsigned long)width, (unsigned long)height, (unsigned long long)waited,
                    (unsigned long long)fence, rc, queued, (unsigned long long)refusals, last);
}
// Whether a copied picture is what the texture holds now, looked at in eight places of every eighth row.
static BOOL nm_v2_copy_is_current(const uint8_t *from, uint64_t fromPitch, const uint8_t *to, uint64_t toPitch, size_t rowBytes, size_t rows) {
    for (size_t y = 0; y < rows; y += 8) {
        for (size_t i = 0; i < 8; ++i) {
            const size_t x = ((rowBytes - 16) * i / 7) & ~(size_t)15;
            if (memcmp(from + y * fromPitch + x, to + y * toPitch + x, 16) != 0) return NO;
        }
    }
    return YES;
}
- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
   bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
           slice:(NSUInteger)slice {
    if (_desc && _desc.sampleCount > 1) {
""",
    )
    replace_once(
        mm,
        '    const NSUInteger dstImageStride = bytesPerImage ? bytesPerImage : (dstStride * copyBy);\n'
        '    if (_iosurfaceShadowRoot) {\n'
        '        // #510: Read directly from the real IOSurface',
        '    const NSUInteger dstImageStride = bytesPerImage ? bytesPerImage : (dstStride * copyBy);\n'
        '    nm_v2_wait_for_drawing(self, region.size.width, region.size.height);\n'
        '    if (_iosurfaceShadowRoot) {\n'
        '        // #510: Read directly from the real IOSurface',
    )
    old = ('        (const uint8_t *)_res.cpu_ptr, _res.size_bytes, srcStartOff, (uint64_t)srcPitch, texSliceStride, 0ULL,\n'
           '        NO, (size_t)copyRow, (size_t)copyBy, (size_t)region.size.depth);\n'
           '    if (backingSurf) {\n')
    replace_once(
        mm,
        old,
        old.replace(
            '    if (backingSurf) {\n',
            """    // A large picture that the GPU drew: look again, and copy again for as long as it still changes.
    if (region.size.depth == 1 && copyRow >= 1024u && copyBy >= 256u && _desc &&
        (_desc.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) != 0 &&
        srcStartOff + (uint64_t)srcPitch * (uint64_t)(copyBy - 1u) + (uint64_t)copyRow <= (uint64_t)_res.size_bytes) {
        NmV2Device *lookDev = nm_v2_dev_ptr(_device, _backendBox);
        const uint8_t *now = (const uint8_t *)_res.cpu_ptr + srcStartOff;
        uint32_t copies = 1u;
        for (; lookDev && copies < 20u; ++copies) {
            (void)nm_v2_resource_refresh_cpu_view(lookDev, _res.token_id, _res.token_generation, _res.token_kind, _res.token_flags);
            if (nm_v2_copy_is_current(now, srcPitch, (const uint8_t *)pixelBytes, dstStride, copyRow, copyBy)) break;
            usleep(2000);
            (void)nm_v2_copy_2d_rows_safe(
                (uint8_t *)pixelBytes, UINT64_MAX, 0ULL, (uint64_t)dstStride, (uint64_t)dstImageStride, 0ULL,
                (const uint8_t *)_res.cpu_ptr, _res.size_bytes, srcStartOff, (uint64_t)srcPitch, texSliceStride, 0ULL,
                NO, (size_t)copyRow, (size_t)copyBy, (size_t)region.size.depth);
        }
        static std::atomic<uint32_t> sLines{0u};
        if (copies > 1u && sLines.fetch_add(1u, std::memory_order_relaxed) < 12u) {
            nm_v2_oslog_err("getBytes %lux%lu changed while it was copied, copied %u times", (unsigned long)region.size.width,
                            (unsigned long)region.size.height, copies);
        }
    }
    if (backingSurf) {
""",
        ),
    )


def report_lost_functions(nm: Path) -> None:
    """Core Image gets its program, and the driver says and keeps what it could not make.

    a14-usb-65 recorded green videos: for each frame Core Image asked for the program that writes the frame ("combine_420") and got nothing,
    without a reason. This was written to find out why; the cause was the length of its name (keep_long_names). What stays: a ciKernelMain
    that fails is handed out uncompiled, and the pipeline compiles it, as for functions that wait for
    linked ones. Each loss is logged with a counter of its own (the driver's other messages end after 96 per program), an error always has a
    text, and the first two libraries of a program are kept as a file for the next look.
    """
    mm = nm / 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm'
    # The lines that only describe surfaces used up the 96 that a program gets, and Photo Booth's refusals were never written.
    replace_once(
        mm,
        '    static std::atomic<uint32_t> sOsLogCount{0};\n    const uint32_t seq = sOsLogCount.fetch_add(1u, std::memory_order_relaxed);\n'
        '    if (seq >= 96u || !fmt) return;\n',
        '    if (!fmt) return;\n    static std::atomic<uint32_t> sOsLogCount{0}, sSurfaces{0};\n'
        '    const bool surface = strncmp(fmt, "target ", 7) == 0 || strncmp(fmt, "iosurface_", 10) == 0;\n'
        '    const uint32_t seq = (surface ? sSurfaces : sOsLogCount).fetch_add(1u, std::memory_order_relaxed);\n'
        '    if (seq >= (surface ? 24u : 96u)) return;\n',
    )
    header = ('- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName\n'
              '                        constantValues:(MTLFunctionConstantValues *)constantValues\n'
              '                                 error:(NSError **)error {\n'
              '    if (!functionName) {\n')
    replace_once(mm, '@implementation NMV2Library\n', r"""// Keeps a library from which a function could not be made. Returns the file's name, or an empty text.
static NSString *nm_v2_keep_library(NSData *library, uint32_t number) {
    if (!library || library.length == 0 || library.length > (4u << 20)) return @"";
    NSString *name = [NSString stringWithFormat:@"lost-%s-%d-%u.metallib", getprogname() ?: "program", (int)getpid(), number];
    for (NSString *dir in @[ @"/private/var/tmp/NativeAdrenoMetal.cache", NSTemporaryDirectory() ?: @"/tmp" ]) {
        NSString *path = [dir stringByAppendingPathComponent:name];
        if ([library writeToFile:path atomically:NO]) return path;
    }
    return @"";
}

// Not through nm_v2_oslog_err: that one falls silent after 96 lines.
static void nm_v2_note_lost_function(NSString *name, NSData *library, NSUInteger constants, NSError *why, const char *what) {
    static std::atomic<uint32_t> sLost{0};
    const uint32_t number = sLost.fetch_add(1u, std::memory_order_relaxed);
    if (number >= 24u) return;
    NSString *kept = number < 2u ? nm_v2_keep_library(library, number) : @"";
    char line[768];
    const int n = snprintf(line, sizeof(line), "NMV2ERR pid=%d seq=lost%u: function %.120s of a library of %lu bytes with %lu constants: %.360s; %s%s%s\n",
                           (int)getpid(), number, name.UTF8String ?: "?", (unsigned long)library.length, (unsigned long)constants,
                           why.localizedDescription.UTF8String ?: "no reason given", what, kept.length ? ", kept as " : "", kept.lastPathComponent.UTF8String ?: "");
    if (n <= 0) return;
    os_log_error(nm_v2_os_log(), "%{public}s", line);
    const int fd = open("/private/var/tmp/NativeAdrenoMetal.cache/nmv2-err.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        (void)!write(fd, line, std::min((size_t)n, sizeof(line) - 1u));
        close(fd);
    }
}

@implementation NMV2Library
""")
    replace_once(mm, header, r"""- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName
                        constantValues:(MTLFunctionConstantValues *)constantValues
                                 error:(NSError **)error {
    NSError *why = nil;
    if (id<MTLFunction> made = [self _nmV2MakeFunctionNamed:functionName constantValues:constantValues error:&why]) return made;
    if (!why) why = nm_make_library_error(MTLLibraryErrorCompileFailure, @"the driver gave no reason");
    if (error) *error = why;
    // Programs ask for functions that may not exist.
    NMV2Function *proto = functionName ? _functions[functionName] : nil;
    if (!proto) return nil;
    const NSUInteger constants = proto->_declaredFunctionConstantIndices.count;
#if NM_V2_HAS_AIR_COMPILER
    if ([functionName isEqualToString:@"ciKernelMain"] && _metallibData.length > 0) {
        NMV2Function *later = [[NMV2Function alloc] init];
        later->_device = _device;
        later->_parentLibrary = self;
        later->_name = [proto->_name copy];
        later->_functionType = proto->_functionType;
        later->_metallibData = _metallibData;
        later->_dependentLibraries = proto->_dependentLibraries;
        later->_constantValuesSnapshot = constantValues ? [constantValues copy] : nil;
        memcpy(later->_bitCodeHash, proto->_bitCodeHash, 32);
        [later _copyFunctionConstantMetadataFrom:proto];
        nm_v2_note_lost_function(functionName, _metallibData, constants, why, "left to the pipeline");
        if (error) *error = nil;
        return later;
    }
#endif
    nm_v2_note_lost_function(functionName, _metallibData, constants, why, "refused");
    return nil;
}
- (id<MTLFunction>)_nmV2MakeFunctionNamed:(NSString *)functionName
                           constantValues:(MTLFunctionConstantValues *)constantValues
                                    error:(NSError **)error {
    if (!functionName) {
""")


def list_written_buffers_first(nm: Path) -> None:
    """A submission with more buffers than its list holds says at least all that it writes.

    The kernel takes 40 buffers with their use. With more the list was cut anywhere, so nobody could tell what the job writes, and a program
    that reads a picture waited for it in any case (package/yoga-usb/A14SurfaceLock.h). Video calls did that for most camera pictures.
    """
    adreno = nm / 'rust/backend-xnu-adreno/src'
    replace_once(
        adreno / 'abi.rs',
        '    pub const REASON_TOO_MANY_ACCESSES: u32 = 1 << 4;',
        '    pub const REASON_WRITES_LISTED: u32 = 1 << 7; // too many, but the written ones come first and are all there\n'
        '    pub const REASON_TOO_MANY_ACCESSES: u32 = 1 << 4;',
    )
    replace_once(
        adreno / 'lib.rs',
        '            let send_count = if resolved_imports.len() > max_entries {\n'
        '                complete = false;\n'
        '                reasons |= manifest_flags::REASON_TOO_MANY_ACCESSES;\n',
        '            let send_count = if resolved_imports.len() > max_entries {\n'
        '                complete = false;\n'
        '                reasons |= manifest_flags::REASON_TOO_MANY_ACCESSES;\n'
        '                resolved_imports.sort_by_key(|e| !e.2);\n'
        '                if !resolved_imports[max_entries].2 {\n'
        '                    reasons |= manifest_flags::REASON_WRITES_LISTED;\n'
        '                }\n',
    )


def keep_long_names(nm: Path) -> None:
    """A function's name is kept whole, however long it is.

    The list of a library's functions had room for 255 characters of a name. Core Image names the program for a video frame after all of its
    steps, "ci_ci_combine_420_affine_colormatrix_...", 397 characters for the four copies of an enlarged picture. The library was built, but
    held the program under the cut name, so newFunctionWithName: found nothing, and the frame stayed empty, which shows as green.
    """
    replace_once(
        nm / 'cpp/air-to-nir/include/air_to_nir/air_to_nir_cabi.h',
        'typedef struct NmAirFunctionDesc {\n    char     name[256];\n',
        'typedef struct NmAirFunctionDesc {\n    const char *name;       /* whole, in the block that nm_air_metallib_free_functions frees */\n',
    )
    cabi = nm / 'cpp/air-to-nir/src/air_to_nir_cabi.cpp'
    replace_once(
        cabi,
        '    auto *arr = static_cast<NmAirFunctionDesc *>(\n'
        '        std::calloc(arc.functions.size(), sizeof(NmAirFunctionDesc)));\n'
        '    if (!arr) return NM_AIR_ERR_OUT_OF_MEMORY;\n',
        '    size_t name_bytes = 0;\n'
        '    for (const auto &f : arc.functions) name_bytes += f.name.size() + 1u;\n'
        '    auto *arr = static_cast<NmAirFunctionDesc *>(\n'
        '        std::calloc(1, arc.functions.size() * sizeof(NmAirFunctionDesc) + name_bytes));\n'
        '    if (!arr) return NM_AIR_ERR_OUT_OF_MEMORY;\n'
        '    char *name = reinterpret_cast<char *>(arr + arc.functions.size());\n',
    )
    replace_once(
        cabi,
        '        std::snprintf(arr[i].name, sizeof(arr[i].name), "%s", f.name.c_str());\n',
        '        std::memcpy(name, f.name.c_str(), f.name.size() + 1u);\n'
        '        arr[i].name = name;\n'
        '        name += f.name.size() + 1u;\n',
    )
    # A program that asks without a place for the reason only sees "nothing", and so did the log.
    replace_once(
        nm / 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm',
        '    if (!functionName) return nil;\n    NMV2Function *proto = _functions[functionName];\n    if (!proto) return nil;\n'
        '    if (proto->_ir3Bytecode.length > 0) return proto;\n',
        '    if (!functionName) return nil;\n    NMV2Function *proto = _functions[functionName];\n'
        '    if (!proto) {\n'
        '        static std::atomic<uint32_t> sMissing{0};\n'
        '        if (sMissing.fetch_add(1u, std::memory_order_relaxed) < 4u) {\n'
        '            NSString *why = [NSString stringWithFormat:@"no such function, %lu characters asked for, %lu functions here",\n'
        '                                                       (unsigned long)functionName.length, (unsigned long)_functions.count];\n'
        '            nm_v2_note_lost_function(functionName, _metallibData, 0, nm_make_library_error(MTLLibraryErrorFunctionNotFound, why), "refused");\n'
        '        }\n'
        '        return nil;\n'
        '    }\n'
        '    if (proto->_ir3Bytecode.length > 0) return proto;\n',
    )


def verified_cdhash(path: Path) -> str:
    run('codesign', '--verify', '--strict', path)
    detail = subprocess.run(['codesign', '--display', '--verbose=4', str(path)],
                            check=True, capture_output=True, text=True).stderr
    if not re.search(r'^Page size=4096$', detail, re.M):
        raise SystemExit(f'{path}: expected 4 KiB code-signing page size')
    match = re.search(r'^CDHash=([0-9a-f]{40})$', detail, re.M)
    if not match:
        raise SystemExit(f'{path}: missing CDHash')
    return match[1]


def extract_addon_cdhashes(addon_path: Path) -> list[str]:
    data = addon_path.read_bytes()
    if len(data) < 24 or data[:8] != b'NGPUADD2' or struct.unpack_from('<Q', data, 16)[0] != len(data):
        raise SystemExit('Invalid NGPUADD2 GPU addon header')
    count = struct.unpack_from('<I', data, 8)[0]
    at = 24
    executables = []
    with tempfile.TemporaryDirectory(prefix='yoga-addon-verify-') as td:
        work = Path(td)
        for _ in range(count):
            name_len, mode, size, packed = struct.unpack_from('<IIQQ', data, at)
            at += 24
            name = data[at:at + name_len - 1].decode()
            if not 1 < name_len <= 160 or name.startswith('/') or '..' in Path(name).parts:
                raise SystemExit(f'Invalid addon entry path: {name!r}')
            at += (name_len + 7) & ~7
            body = zlib.decompress(data[at:at + packed])
            at += (packed + 7) & ~7
            if len(body) != size:
                raise SystemExit(f'Invalid decompressed size for {name}')
            out = work / name
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(body)
            out.chmod(mode & 0o777)
            if body[:4] in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe'):
                executables.append((name, out))
        if at != len(data) or not executables:
            raise SystemExit('Invalid NGPUADD2 length or no Mach-O executables found')
        hashes = []
        for name, exe in executables:
            cdhash = verified_cdhash(exe)
            print(f'Addon Mach-O verified: {name} CDHash={cdhash}', flush=True)
            hashes.append(cdhash)
    return sorted(set(hashes))


def verify_trust_bundle(data: bytes, expected_modules: int) -> None:
    """Mirror DarwinBoot ValidTrustCaches structural validation."""
    count = struct.unpack_from('<I', data, 0)[0]
    if count != expected_modules or not 0 < count <= 128:
        raise SystemExit(f'Unexpected TrustCache module count: {count} (expected {expected_modules})')
    starts = list(struct.unpack_from(f'<{count}I', data, 4))
    for index, start in enumerate(starts):
        end = starts[index + 1] if index + 1 < count else len(data)
        if start < 4 + 4 * count or (start & 3) or end > len(data) or end - start < 24:
            raise SystemExit(f'Invalid TrustCache module {index} bounds')
        if struct.unpack_from('<I', data, start)[0] != 2:
            raise SystemExit(f'Invalid TrustCache module {index} version')
        entries = struct.unpack_from('<I', data, start + 20)[0]
        if end - start != 24 + entries * 24:
            raise SystemExit(f'Invalid TrustCache module {index} entry count {entries}')
        for entry in range(entries):
            at = start + 24 + entry * 24
            if not 1 <= data[at + 20] <= 4:
                raise SystemExit(f'Invalid hash type in module {index} entry {entry}')
            if entry and data[at - 24:at - 4] >= data[at:at + 20]:
                raise SystemExit(f'Unsorted CDHashes in module {index} entry {entry}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', required=True, type=Path, help='Resolved UniXNU tree directory')
    parser.add_argument('--base-trust', required=True, type=Path, help='Verified 3-module 26C5035r trustcache')
    parser.add_argument('--gpu-addon', required=True, type=Path, help='Output NGPUADD2 gpuaddon path')
    parser.add_argument('--out-trust', required=True, type=Path, help='Output 4-module extended trustcache path')
    args = parser.parse_args()

    tree = args.tree.resolve()
    base_trust_bytes = args.base_trust.read_bytes()
    if hashlib.sha256(base_trust_bytes).hexdigest() != BASE_TRUST_SHA256:
        raise SystemExit('Base 26C5035r TrustCache digest mismatch')

    sys.path.insert(0, str(tree / 'scripts'))
    from mesa_patch_identity import validate_recorded_patches

    # 1. Checkout & configure pinned Mesa (85fda3b36405) and build ONLY NIR + freedreno IR3 static compiler libs.
    pins = json.loads((tree / 'scripts/data/adreno-compiler-inputs.json').read_text())
    mesa_src = tree / '.cache/mesa-work'
    fresh = checkout(mesa_src, pins['mesa'])
    if fresh:
        for patch in pins['patches']:
            run('git', '-C', mesa_src, 'apply', tree / patch)
    validate_recorded_patches(tree, mesa_src, pins)

    venv = tree / '.cache/mesa-venv'
    if not (venv / 'bin/python').is_file():
        run(sys.executable, '-m', 'venv', venv)
    run(venv / 'bin/python', '-m', 'pip', 'install', '-q', '-r', tree / 'scripts/requirements-adreno-compiler.txt')

    run(sys.executable, tree / 'scripts/build-turnip-darwin.py', '--target', 'macos27', '--configure-only')
    mesa_build = tree / 'build/mesa-tu-macos27'
    ninja_env = dict(os.environ)
    ninja_env['PATH'] = f'{tree / ".cache/mesa-tools/bin"}:{venv / "bin"}:{ninja_env["PATH"]}'
    run('ninja', '-C', mesa_build, '-j6', *MESA_COMPILER_LIBS, env=ninja_env)
    if sys.platform != 'darwin':
        run(sys.executable, Path(__file__).resolve().parent / 'gpu-addon-linux/repack-archives.py', mesa_build,
            *MESA_COMPILER_LIBS)
    mesa_lib_paths = [mesa_build / lib for lib in MESA_COMPILER_LIBS]
    for lib in mesa_lib_paths:
        if not lib.is_file():
            raise SystemExit(f'Missing Mesa compiler archive: {lib}')

    # 2. Checkout pinned UniXNU/NativeMetal & apply Adreno X1-45 (0x43030c00) support.
    nm_src = tree / '.cache/gpu-reference/NativeMetal'
    checkout(nm_src, NATIVEMETAL_PIN)
    patch_nativemetal_for_x145(nm_src)
    finish_pictures(nm_src)
    report_lost_functions(nm_src)
    keep_long_names(nm_src)
    list_written_buffers_first(nm_src)

    # 3. Build Rust native-metal-v2-ffi for arm64e-apple-darwin (zero Vulkan/Turnip).
    cargo_path = shutil.which('cargo') or str(Path(os.environ.get('CARGO_HOME', Path.home() / '.cargo')) / 'bin/cargo')
    if not Path(cargo_path).is_file():
        raise SystemExit('Cargo +1.98.0 with rust-src is required')
    nm_target_dir = tree / 'build/native-metal-v2/target'
    nm_target_dir.mkdir(parents=True, exist_ok=True)
    cargo_env = dict(os.environ, RUSTC_BOOTSTRAP='1', MACOSX_DEPLOYMENT_TARGET='27.0')
    run(
        cargo_path, '+1.98.0', '-Z', 'build-std=std,panic_unwind', 'build', '--release',
        '--manifest-path', nm_src / 'Cargo.toml',
        '-p', 'native-metal-v2-ffi',
        '--target', 'arm64e-apple-darwin',
        '--target-dir', nm_target_dir,
        env=cargo_env,
    )
    ffi_raw = nm_target_dir / 'arm64e-apple-darwin/release/libnative_metal_v2_ffi.a'
    if not ffi_raw.is_file():
        raise SystemExit(f'Missing Rust staticlib: {ffi_raw}')

    # 4. Prepare PAC-wrapped Rust archive + compile C/C++/ObjC++ sources for arm64e-apple-macos27.0.
    out_dir = tree / 'build/native-metal-v2-plugin-macos27'
    if out_dir.exists():
        shutil.rmtree(out_dir)
    bundle = out_dir / 'NativeAdrenoMetal.bundle'
    contents = bundle / 'Contents'
    code_dir = contents / 'MacOS'
    resources = contents / 'Resources'
    obj_dir = out_dir / 'obj'
    for d in (code_dir, resources, obj_dir):
        d.mkdir(parents=True, exist_ok=True)

    objcopy = next((p for p in ['/opt/homebrew/opt/llvm/bin/llvm-objcopy', shutil.which('llvm-objcopy') or '']
                    if p and Path(p).exists()), None)
    if not objcopy:
        raise SystemExit('llvm-objcopy is required for arm64e PAC symbol renames')
    ffi_pac = out_dir / 'libnative_metal_v2_ffi_pac.a'
    run(objcopy, *[f'--redefine-sym={a}={b}' for a, b in PAC_RENAMES.items()], ffi_raw, ffi_pac)

    sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
    common_flags = ['-target', 'arm64e-apple-macos27.0', '-isysroot', sdk, '-O2', '-g', '-fstack-protector-strong']

    pm4_dir = nm_src / 'cpp/pm4-a740'
    air_dir = nm_src / 'cpp/air-to-nir'
    objc_dir = nm_src / 'objc/NativeAdrenoMetalV2'

    # RustPacBoundary.c
    pac_obj = obj_dir / 'RustPacBoundary.o'
    run('xcrun', 'clang', *common_flags, '-std=c11', '-Wall', '-Wextra', '-Werror',
        '-c', objc_dir / 'RustPacBoundary.c', '-o', pac_obj)

    pm4_inc = [
        f'-I{nm_src / "schema/include"}',
        f'-I{pm4_dir / "include"}',
        f'-I{pm4_dir / "third_party/mesa-registers/generated"}',
        f'-I{objc_dir}',
        f'-I{air_dir / "include"}',
    ]
    air_flags = [
        'xcrun', 'clang++', *common_flags, '-std=c++20', '-DNDEBUG', '-Wall', '-Wextra',
        '-DHAVE_FUNC_ATTRIBUTE_PACKED=1', '-DNM_AIR_HAS_MESA=1',
        '-DUTIL_ARCH_LITTLE_ENDIAN=1', '-DUTIL_ARCH_BIG_ENDIAN=0',
        '-DHAVE_PTHREAD=1', '-DHAVE_TIMESPEC_GET=1', '-DHAVE_STRUCT_TIMESPEC=1',
        f'-I{air_dir / "include"}', f'-I{air_dir / "src"}',
    ]
    for sub in ('include', 'src', 'src/compiler', 'src/compiler/nir', 'src/freedreno',
                'src/freedreno/common', 'src/freedreno/ir3'):
        air_flags += ['-isystem', str(mesa_src / sub)]
    for sub in ('src', 'src/compiler', 'src/compiler/nir', 'src/freedreno/ir3', 'src/freedreno/isa'):
        air_flags += ['-isystem', str(mesa_build / sub)]

    compile_jobs = []
    for rel in PM4_SOURCES:
        obj = obj_dir / ('pm4_' + Path(rel).stem + '.o')
        compile_jobs.append((['xcrun', 'clang++', *common_flags, '-std=c++20', '-DNDEBUG',
                              '-Wall', '-Wextra', '-Wno-missing-field-initializers', '-Werror',
                              *pm4_inc, '-c', str(pm4_dir / rel), '-o', str(obj)], obj))
    for name in AIR_SOURCES:
        obj = obj_dir / ('air_' + Path(name).stem + '.o')
        compile_jobs.append(([*air_flags, '-c', str(air_dir / 'src' / name), '-o', str(obj)], obj))
    mm_obj = obj_dir / 'NativeAdrenoMetalV2.o'
    compile_jobs.append((['xcrun', 'clang++', *common_flags, '-std=c++20', '-DNDEBUG',
                          '-fobjc-arc', '-Wno-deprecated-declarations',
                          '-Wall', '-Wextra', '-Wno-missing-field-initializers',
                          *pm4_inc, '-c', str(objc_dir / 'NativeAdrenoMetalV2.mm'), '-o', str(mm_obj)], mm_obj))

    def _compile(job):
        cmd, obj = job
        run(*cmd)
        return obj

    with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
        objs = [pac_obj, *pool.map(_compile, compile_jobs)]

    # 5. Link NativeAdrenoMetal.bundle (self-contained, zero Vulkan/Turnip/m2v).
    exe = code_dir / 'NativeAdrenoMetal'
    link_map = out_dir / 'NativeAdrenoMetal.map'
    run(
        'xcrun', 'clang++', *common_flags, '-bundle',
        *objs, ffi_pac, *mesa_lib_paths,
        f'-Wl,-map,{link_map}', '-Wl,-dead_strip',
        '-lz', '-lobjc',
        '-framework', 'Foundation', '-framework', 'CoreFoundation',
        '-framework', 'Metal', '-framework', 'IOSurface',
        '-framework', 'IOKit', '-framework', 'OSLog',
        '-F', f'{sdk}/System/Library/PrivateFrameworks', '-framework', 'IOGPU',
        '-o', exe,
    )

    # 6. Apply arm64e PAC indirect-branch rewrite for Rust objects (including UniXNU#361 x0-x28 outlined tail-calls).
    pac_rewrite = tree / 'scripts/rust-pac-rewrite.py'
    pac_text = pac_rewrite.read_text()
    old_rule = "if 'OUTLINED_FUNCTION_' in sym_name and 0 <= tracked <= 17:"
    new_rule = "if 'OUTLINED_FUNCTION_' in sym_name and 0 <= tracked <= 28:"
    if old_rule in pac_text:
        pac_rewrite.write_text(pac_text.replace(old_rule, new_rule, 1))
        print('Applied upstream UniXNU#361 outlined tail-call x0-x28 fix to rust-pac-rewrite.py', flush=True)
    run(sys.executable, tree / 'scripts/test-rust-pac-rewrite.py')
    run(sys.executable, pac_rewrite, exe, link_map, ffi_pac.name)
    run('strip', '-x', exe)
    if (code_dir / 'NativeAdrenoMetal.dSYM').exists():
        shutil.move(code_dir / 'NativeAdrenoMetal.dSYM', out_dir / 'NativeAdrenoMetal.dSYM')

    # 7. Bundle metadata + 4 KiB ad-hoc codesign.
    (resources / 'gpu-build.json').write_text(json.dumps({
        'driver': 'UniXNU/NativeMetal (NativeAdrenoMetalV2)',
        'nativemetal_commit': NATIVEMETAL_PIN['commit'],
        'mesa_compiler_commit': pins['mesa']['commit'],
        'chip_id': '0x43030c00',
        'target': 'macos27',
    }, indent=2) + '\n')
    (contents / 'Info.plist').write_bytes(plistlib.dumps(dict(
        CFBundleIdentifier='org.blu-sharky.NativeAdrenoMetal',
        CFBundleExecutable='NativeAdrenoMetal',
        CFBundlePackageType='BNDL',
        CFBundleVersion='1',
        CFBundleShortVersionString='1',
        NSPrincipalClass='NativeAdrenoMetalDevice',
    ), fmt=plistlib.FMT_XML))
    run('codesign', '--force', '--sign', '-', '--pagesize', '4096',
        '--identifier', 'org.blu-sharky.NativeAdrenoMetal', bundle)
    verified_cdhash(bundle)

    # 8. Pack NGPUADD2 gpuaddon + 4-module TrustCache (bundle + publish marker only).
    args.gpu_addon.parent.mkdir(parents=True, exist_ok=True)
    args.gpu_addon.unlink(missing_ok=True)
    run(sys.executable, tree / 'scripts/make-gpu-addon.py',
        '--publish', '--no-daemon', '--allow-no-shader-cache', '--prefix', 'GPUBundles', str(args.gpu_addon),
        env=dict(os.environ, ADRENO_PLUGIN_DIR=str(out_dir)))

    hashes = extract_addon_cdhashes(args.gpu_addon)
    args.out_trust.parent.mkdir(parents=True, exist_ok=True)
    run(sys.executable, tree / 'scripts/trust-append-module.py',
        str(args.base_trust), str(args.out_trust), *hashes)
    extended = args.out_trust.read_bytes()
    verify_trust_bundle(extended, expected_modules=4)
    print(f'Yoga NativeMetal V2 GPU addon ready: {args.gpu_addon.stat().st_size} bytes, '
          f'extended trustcache: {len(extended)} bytes ({len(hashes)} owner CDHashes), '
          f'SHA256={hashlib.sha256(extended).hexdigest()}', flush=True)


if __name__ == '__main__':
    main()
