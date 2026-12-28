#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Reuse the pinned sheng display ABI recipe and build only the Yoga backend."""
import json
import os
from pathlib import Path
import runpy
import sys

tree = Path(__file__).resolve().parents[1]
device = Path(os.environ['UNIXNU_DEVICE']).resolve()
ref = Path(os.environ['YOGA_DISPLAY_REFERENCE']).resolve() / 'scripts'
builder = ref / 'build-gop-legacy-display-27.py'
abi_path = ref / 'legacy-display-26C5035r.json'
probe = device / 'package/yoga-usb/YogaDisplay.cpp'
if json.loads(abi_path.read_text())['kernelcache_sha256'] != 'd1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9':
    raise SystemExit('Wrong 26C5035r display fixture')
# Keep the public GopFramebuffer build and fixed ABI bindings. The rest of
# this board-specific script builds unrelated peripherals for SM8550.
fixture = json.loads(abi_path.read_text())
recipe = builder.read_text()
if ('queuedAfter(' not in recipe or fixture['methods'].get('finfoSupportIOSharedQueue') != 461
        or '_native_legacy_relbufinfo_notify_dispatch' not in fixture['bindings']):
    raise SystemExit('Display queue ABI mismatch')
recipe = recipe[:recipe.index('# The keystore state service')]
for old, new in [
    ("Path(__file__).resolve().with_name(f'legacy-display-{BUILD}.json')", "yoga_abi"),
    ("ROOT / 'kits/sheng/LegacyDisplayProbe.cpp'", "yoga_probe"),
]:
    if recipe.count(old) != 1:
        raise SystemExit('Unexpected display recipe ' + old)
    recipe = recipe.replace(old, new)
# Build a private copy. The pinned source uses allocClassWithName on
# IODisplay, abstract in the open IOGraphicsFamily. Keep a working native
# implementation if present and fall back only when allocation returned nil.
gop = tree / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp'
driver = tree / 'scripts/build-arm-driver.py'
stage = tree / 'build/yoga-display'
stage.mkdir(parents=True, exist_ok=True)
staged = stage / gop.name
compiler = stage / driver.name

def once(source, old, new):
    if source.count(old) != 1:
        raise SystemExit('Unexpected Yoga display source: ' + old)
    return source.replace(old, new)

body = once(gop.read_text(), 'IOService *display=OSDynamicCast(IOService,object);', """
        bool fallback=false;
        if(!object && (loaded==kOSReturnSuccess || loaded==kOSKextReturnStartStopError)) {
            fallback=true;
            object=OSMetaClass::allocClassWithName("AppleDisplay");
        }
        IOService *display=OSDynamicCast(IOService,object);
        if(display && !display->metaCast("IODisplay")) display=nullptr;""")
body = once(body, 'if(display && edid && display->init()) {', r"""
        const bool initialized=display && edid && edid->getLength()==256 && display->init();
        IOLog("Yoga panel: fallback=%u allocated=%u display=%u edid=%u init=%u\n",
              unsigned(fallback),unsigned(object!=nullptr),unsigned(display!=nullptr),
              edid?unsigned(edid->getLength()):0u,unsigned(initialized));
        if(initialized) {""")
# Metadata only. IODisplay::start expects an IOFramebuffer connection,
# which the mobile family does not supply. Do not start a second scanout.
body = once(body, 'attached=display->attach(self);', """
            OSObject *uuid=self->getProperty("IOMFBUUID");
            if(uuid)display->setProperty("IOMFBUUID",uuid);
            attached=display->attach(self);""")
# The family drops every submitted swap, and still returns success, while its
# "requested" power state is 0. IOKit PM sets it through setPowerState, unless
# active-event-sources=0 keeps PM from running (patches/xnu/a14-active-event-sources.patch).
# The panel is lit by the firmware, so request it here with the powered word.
body = once(body, 'OriginalLegacyStateRequest request={1,0,0,1,1,{}};',
            'OriginalLegacyStateRequest request={0,1,0,1,1,{}};')
# The swap ends when the presenter takes the picture. Say when the panel began its refresh (YogaDisplay.cpp): that is the only clock of
# the panel that macOS has, because CoreAnimation prefers these times to vsync notifications (selector 72, type 5).
body = once(body, 'if(early==1 && retireSwap(request,true,0)) {', 'if(early==1 && retireSwap(request,true,a14_refresh_began())) {')
body = once(body, 'extern "C" void native_legacy_vsync_observed(unsigned event,unsigned hz);',
            'extern "C" void native_legacy_vsync_observed(unsigned event,unsigned hz);\nextern "C" uint64_t a14_refresh_began(void);')
# The scanout is DRAM. Write-combined stores gather into bursts, where Device
# memory takes one bus write per store (the pinned driver notes 143-285 ms a frame).
body = once(body, 'mapDeviceMemoryWithIndex(0,kIOMapInhibitCache)', 'mapDeviceMemoryWithIndex(0,kIOMapWriteCombineCache)')
# macOS 27.3 WindowServer draws into 'b3a8' surfaces (RGB10A8_2P_XR10: 10-bit colours in plane 0, 8-bit alpha in plane 1) even when the
# GPU driver withholds XR10. The Metal bundle (tools/build-gpu-addon.py) keeps such a picture as BGRA8 in plane 0, because the layers
# that WindowServer blends have the same format and need all 8 bits of their alpha. So it is copied like any other BGRA picture.
body = once(body,
            '    return (format==0x42475241 && !planes) || (format==0x26424741 && planes<=1);',
            '    return (format==0x42475241 && !planes) || (format==0x26424741 && planes<=1) || (format==0x62336138 && planes==2);')
# IOSurface::getBytesPerRow gives another plane's stride for these. WindowServer leaves plane 0's to the GPU driver, which rounds a
# row up to 64 bytes; the emulator test sets it.
body = once(body,
            'extern "C" uint64_t native_legacy_surface_stride(OSObject *),native_legacy_surface_allocation(OSObject *);',
            """extern "C" uint64_t native_legacy_surface_stride(OSObject *),native_legacy_surface_allocation(OSObject *);
extern "C" uint64_t native_legacy_surface_plane_stride(OSObject *,uint32_t),native_legacy_surface_width(OSObject *);
extern "C" uint32_t native_legacy_surface_planes(OSObject *);
static uint64_t a14PixelStride(OSObject *surface) {
    if(native_legacy_surface_planes(surface)!=2)return native_legacy_surface_stride(surface);
    const uint64_t row=native_legacy_surface_width(surface)*4,given=native_legacy_surface_plane_stride(surface,0);
    return given>=row?given:(row+63)&~63ull;
}
// A scaled display mode: WindowServer draws a picture of another size and names the part of it (the request's first rectangle) and the
// part of the display (its second one) that belong together. YogaPresenter.h stretches it.
#include "A14Scale.h"
extern "C" bool a14_scaled_offer(void *display,IOMemoryDescriptor *memory,uint64_t stride,const a14::Fit &fit);
extern "C" bool a14_scaled_copy(uint8_t *out,uint64_t outStride,const uint8_t *in,uint64_t inStride,const a14::Fit &fit);
extern "C" void a14_swap_options(uint32_t,uint32_t,uint32_t);
static a14::Fit a14RequestFit(const void *request,uint32_t width,uint32_t height) {
    a14::Fit fit={{},{},width,height};
    memcpy(&fit.from,static_cast<const uint8_t *>(request)+kRequestRect0,sizeof(fit.from));
    memcpy(&fit.to,static_cast<const uint8_t *>(request)+kRequestRect1,sizeof(fit.to));
    fit.fill();
    return fit;
}""")
# validateSwap
body = once(body,
            """                const unsigned rectOffsets[]={kRequestRect0,kRequestRect1};
                for(unsigned offset: rectOffsets) {
                    uint32_t rect[4]={};memcpy(rect,bytes+offset,sizeof(rect));
                    rectangles=rectangles && rect[0]==0 && rect[1]==0 && rect[2]==width && rect[3]==height;
                }
""",
            """                const a14::Fit fit=a14RequestFit(request,width,height);
                const uint32_t usedWidth=fit.from.x+fit.from.width,usedHeight=fit.from.y+fit.from.height;
                rectangles=fit.valid(16384,16384);
""")
# A refused swap freezes the screen, so options of a swap that nobody has seen yet are logged and ignored.
body = once(body,
            'options=options && word(offset)==0;\n                if(width && height && rectangles && options && ',
            'options=options && word(offset)==0;\n'
            '                if(!options)a14_swap_options(word(kRequestOptions),word(kRequestOptions+4),word(kRequestOptions+8));\n'
            '                if(width && height && rectangles && ')
body = once(body,
            '                    if(native_legacy_surface_width(surface)>=width && native_legacy_surface_height(surface)>=height &&\n'
            '                       nativeScanoutFormat(format,planes) &&\n'
            '                       memory && memory->metaCast("IOMemoryDescriptor") &&\n'
            '                       native_legacy_surface_bounds(width,height,native_legacy_surface_stride(surface),\n',
            '                    if(native_legacy_surface_width(surface)>=usedWidth && native_legacy_surface_height(surface)>=usedHeight &&\n'
            '                       nativeScanoutFormat(format,planes) && (fit.whole() || nativeBgra(format,planes)) &&\n'
            '                       memory && memory->metaCast("IOMemoryDescriptor") &&\n'
            '                       native_legacy_surface_bounds(usedWidth,usedHeight,a14PixelStride(surface),\n')
# transferSwap
body = once(body, '        uint64_t sourceStride=native_legacy_surface_stride(surface);\n',
            '        uint64_t sourceStride=a14PixelStride(surface);\n'
            '        const a14::Fit fit=a14RequestFit(request,width,height);\n'
            '        const bool scaled=!fit.whole();\n'
            '        const uint32_t usedWidth=fit.from.x+fit.from.width,usedHeight=fit.from.y+fit.from.height;\n')
body = once(body, '!memory->metaCast("IOMemoryDescriptor") || !native_legacy_surface_bounds(width,height,sourceStride,allocation,memory->getLength()) ||\n'
                  '           native_legacy_surface_width(surface)<width || native_legacy_surface_height(surface)<height ||\n',
            '!memory->metaCast("IOMemoryDescriptor") || !fit.valid(native_legacy_surface_width(surface),native_legacy_surface_height(surface)) ||\n'
            '           !native_legacy_surface_bounds(usedWidth,usedHeight,sourceStride,allocation,memory->getLength()) ||\n')
body = once(body, '        if(directOn && !half && !gpuBypass && !latchRequest) {', '        if(directOn && !scaled && !half && !gpuBypass && !latchRequest) {')
body = once(body, 'native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {',
            '(scaled?a14_scaled_offer(this,memory,sourceStride,fit):\n'
            '           native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888))) {')
body = once(body,
            '        flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);\n'
            '        if(half) {\n',
            """        flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);
        if(scaled) {
            const bool copied=native_legacy_prepare_scanout() && a14_scaled_copy(reinterpret_cast<uint8_t *>(bootMapping->getVirtualAddress()),
                video.v_rowBytes,reinterpret_cast<const uint8_t *>(source->getVirtualAddress()),sourceStride,fit);
            OSSafeReleaseNULL(source);
            if(!copied) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            __asm__ volatile("dsb sy" ::: "memory");
            shadowValid=false;transferred=true;countFormat(8);obsPath(4);
            native_legacy_transfer_observed(kIOReturnSuccess,request,length);
            finishTransfer(request,false,mach_absolute_time());
            return;
        }
        if(half) {
""")
# IOSurface::getPlaneBytesPerRow(unsigned) const, which the pinned fixture does not bind.
fixture['bindings']['_native_legacy_surface_plane_stride'] = '0xfffffe000aee2da4'
fixture['checks'].append(['0xfffffe000aee2da4', '5f2403d57f2303d5fd7bbfa9fd03009108c040f9880400b4'])
# IOSurfaceRootUserClient::retainSurfaceClient(unsigned) const: the caller's handle of a surface it locks (A14SurfaceLock.h).
fixture['bindings']['_native_legacy_surface_client_retain'] = '0xfffffe000aeffde8'
fixture['checks'].append(['0xfffffe000aeffde8', '5f2403d57f2303d5ff0301d1f44f02a9fd7b03a9fdc30091'])
abi_path = stage / abi_path.name
abi_path.write_text(json.dumps(fixture))
staged.write_text(body)
script = once(driver.read_text(), 'from kernel_target import',
              f'sys.path.insert(0, {str(driver.parent)!r})\nfrom kernel_target import')
script = once(script, 'ROOT = Path(__file__).resolve().parents[1]', f'ROOT = Path({str(tree)!r})')
script = once(script, "source = ROOT / 'drivers' / directory / filename", f'source = Path({str(staged)!r})')
script = once(script, "command += ['-I', str(out)]",
              f"command += ['-I', str(out), '-I', {str(gop.parent)!r}, '-I', {str(device / 'package/yoga-usb')!r}]")
compiler.write_text(script)
recipe = once(recipe, "ROOT / 'scripts/build-arm-driver.py'", 'yoga_driver')
sys.path.insert(0, str(tree / 'scripts'))
ctx = dict(__file__=str(tree / 'scripts/build-yoga-display.py'), yoga_abi=abi_path, yoga_probe=probe, yoga_driver=compiler)
exec(compile(recipe, str(builder), 'exec'), ctx)
out = ctx['OUT']
run = ctx['run']
require = ctx['require']
compile_cpp = ctx['compile_cpp']
macho = ctx['macho']
BASE = ctx['BASE']
slide = ctx['slide']
TRIPLE = ctx['TRIPLE']
sdk = ctx['sdk']
llvm = ctx['llvm']

import struct
import subprocess


def object_symbols(data):
    commands = macho(data)['commands']
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        found.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind))
    return found


def object_vtable(data, found, name, count):
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)['segments']:
        for sec in segment['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec['va'] + offset] = (found[bits & 0xffffff][0],
                                                       struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0])
    return [entries.get(va + 16 + i * 8) for i in range(count)]


def emit_collection_bindings(out_dir, prefix, used, bindings_map):
    text, addresses = '.text\n.p2align 2\n', ''
    for name in sorted(used):
        va = bindings_map[name]
        if name.endswith('10gMetaClassE') or name.startswith('__ZTV'):
            addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (out_dir / f'{prefix}-bindings.S').write_text(text)
    (out_dir / f'{prefix}-addresses.S').write_text(addresses)
    objs = []
    for stem in (f'{prefix}-bindings', f'{prefix}-addresses'):
        o = out_dir / f'{stem}.o'
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', out_dir / f'{stem}.S', '-o', o])
        objs.append(o)
    return objs


extra_objects = []
extra_sources = []

# SoftwareAES (IOAESAccelerator) for macOS 26C5035r: unblocks AppleImage4 on /defaults.
aes_out = out / 'software-aes'
aes_out.mkdir(parents=True, exist_ok=True)
aes_abi_path = ref / 'software-aes-26C5035r.json'
aes_abi = json.loads(aes_abi_path.read_text())
require(aes_abi['kernelcache_sha256'] == ctx['abi']['kernelcache_sha256'], 'AES fixture of the same collection')
require(int(aes_abi['instance_size'], 16) == 0x120, 'IOAESAccelerator instance size of OriginalAESABI.h')
aes_src = tree / 'drivers/SoftwareAES/NativeAES.cpp'
aes_probe = device / 'package/yoga-usb/YogaSoftwareAes.cpp'
compile_cpp(aes_src, aes_out / 'NativeAES.o', ('-DNATIVE_AES_DARWIN26=1',))
aes_raw = (aes_out / 'NativeAES.o').read_bytes()
aes_found = object_symbols(aes_raw)
aes_slots = [(int(t, 16), int(d, 16)) for t, d in aes_abi['slots']]
aes_pure = int(aes_abi['pure_target'], 16)
aes_bindings = {n: int(v, 16) + slide for n, v in aes_abi['bindings'].items()}
aes_vt = '__ZTV9NativeAES'
aes_family = ('19IOCryptoAccelerator', '16IOAESAccelerator')
aes_entries = object_vtable(aes_raw, aes_found, aes_vt, len(aes_slots) + 1)
require(all(aes_entries[:len(aes_slots)]) and not aes_entries[len(aes_slots)],
        f'{aes_vt}: exactly the {len(aes_slots)} IOAESAccelerator entries')
aes_own = ('__ZN9NativeAES', '__ZNK9NativeAES')
for i, (name, word) in enumerate(aes_entries[:len(aes_slots)]):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == aes_slots[i][1],
            f'{aes_vt} slot {i} ({name}) signed with the original diversity {aes_slots[i][1]:#x}')
    if name.startswith(aes_own):
        continue
    if any(c in name for c in aes_family):
        require(aes_slots[i][0] != aes_pure, f'{aes_vt} slot {i}: the abstract original slot is implemented')
        require(aes_bindings.setdefault(name, aes_slots[i][0] + slide) == aes_slots[i][0] + slide,
                f'{aes_vt} slot {i} ({name}) is the original entry')
    else:
        require(i < BASE, f'{aes_vt} slot {i} ({name}) is a kernel method within the IOService slots')
aes_used = {n for n, _, k in aes_found if k == 1 and any(c in n for c in aes_family)}
require(not (aes_used - set(aes_bindings)), f'AES imports bound to the collection: {sorted(aes_used - set(aes_bindings))}')
aes_used |= {e[0] for e in aes_entries[:len(aes_slots)] if not e[0].startswith(aes_own) and any(c in e[0] for c in aes_family)}
aes_bind_objs = emit_collection_bindings(aes_out, 'aes', aes_used, aes_bindings)
aes_late = aes_out / 'NativeAES.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeAES.cpp', aes_out / 'NativeAES.o', aes_late])
compile_cpp(aes_probe, aes_out / 'YogaSoftwareAes.o', ())
extra_objects += [aes_late, *aes_bind_objs, aes_out / 'YogaSoftwareAes.o']
extra_sources += [aes_abi_path, aes_src, tree / 'drivers/SoftwareAES/OriginalAESABI.h', aes_probe]
print(f'Yoga SoftwareAES: {len(aes_used)} original bindings, {aes_vt} matches {len(aes_slots)} diversities')

# Minimal en0 IOEthernetController for macOS 26C5035r: supplies MAC for IOTimeSyncFamily / clocksyncd / WindowServer.
eth_out = out / 'ethernet'
eth_out.mkdir(parents=True, exist_ok=True)
eth_abi_path = ref / 'net-ether-26C5035r.json'
eth_abi = json.loads(eth_abi_path.read_text())
require(eth_abi['kernelcache_sha256'] == ctx['abi']['kernelcache_sha256'], 'Ethernet fixture of the same collection')
macsdk = run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
ionet = tree / '.cache/IONetworkingFamily-188'
if not (ionet / 'IONetworkController.h').is_file():
    subprocess.run(['git', 'clone', '-q', '--depth', '1', '--branch', 'IONetworkingFamily-188',
                    'https://github.com/apple-oss-distributions/IONetworkingFamily.git', str(ionet)], check=True)
ionet_include = eth_out / 'include/IOKit'
ionet_include.mkdir(parents=True, exist_ok=True)
if not (ionet_include / 'network').exists():
    (ionet_include / 'network').symlink_to(ionet)
# en0 is the Wi-Fi interface (package/a14-wifi). Without the radio it still gives the system an address, which the clock service needs.
wifi_src = device / 'package/a14-wifi'
eth_src = wifi_src / 'ShengEthernet.cpp'
compile_cpp(eth_src, eth_out / 'ShengEthernet.o',
            ('-I', str(eth_out / 'include'), '-I', str(wifi_src),
             '-idirafter', f'{macsdk}/System/Library/Frameworks/Kernel.framework/Headers',
             f'-DSHENG_ETHERNET_CONTROLLER_SIZE={eth_abi["instance_size"]}',
             f'-DSHENG_ETHERNET_INTERFACE_SIZE={eth_abi["interface_instance_size"]}'))

def bind_class(out_dir, prefix, stem, classes, families, abi):
    """Bind kernel-side subclasses of a collection family: check their vtables against the original slots, emit the import
    bindings and the object without its early static initializer (the source registers the classes once the family is up).
    classes: (class, its base in the family, the fixture's slots of that base)."""
    raw = (out_dir / f'{stem}.o').read_bytes()
    found = object_symbols(raw)
    pure = int(abi['pure_target'], 16)
    bound = {n: int(v, 16) + slide for n, v in abi['bindings'].items()}
    family = tuple(f'{len(c)}{c}' for c in families)
    used = {n for n, _, k in found if k == 1 and any(c in n for c in family)}
    for class_name, base, slots in classes:
        slots = [(int(t, 16), int(d, 16)) for t, d in slots]
        vt = f'__ZTV{len(class_name)}{class_name}'
        own = (f'__ZN{len(class_name)}{class_name}', f'__ZNK{len(class_name)}{class_name}')
        entries = object_vtable(raw, found, vt, len(slots) + 1)
        require(all(entries[:len(slots)]) and not entries[len(slots)], f'{vt}: exactly the {len(slots)} {base} entries')
        override_slot = {}
        for i, (name, word) in enumerate(entries[:len(slots)]):
            require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
                    f'{vt} slot {i} ({name}) signed with the original diversity {slots[i][1]:#x}')
            if name.startswith(own):
                override_slot[name[len(own[0]) if name.startswith(own[0]) else len(own[1]):]] = i
            elif any(c in name for c in family):
                require(slots[i][0] != pure, f'{vt} slot {i}: the abstract original slot is implemented')
                require(bound.setdefault(name, slots[i][0] + slide) == slots[i][0] + slide,
                        f'{vt} slot {i} ({name}) is the original entry')
            else:
                require(i < BASE, f'{vt} slot {i} ({name}) is a kernel method within the IOService slots')
        # A qualified call to the base class's version of a method this class overrides.
        for name in sorted(used - set(bound)):
            tail = next((name[len(q):] for q in (f'__ZN{len(base)}{base}', f'__ZNK{len(base)}{base}') if name.startswith(q)), None)
            if tail in override_slot:
                bound[name] = slots[override_slot[tail]][0] + slide
        used.update(e[0] for e in entries[:len(slots)] if not e[0].startswith(own) and any(c in e[0] for c in family))
    require(not used - set(bound), f'{prefix}: imports bound to the collection: {sorted(used - set(bound))}')
    bind_objs = emit_collection_bindings(out_dir, prefix, used, bound)
    late = out_dir / f'{stem}.late.o'
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         f'--globalize-symbol=__GLOBAL__sub_I_{stem}.cpp', out_dir / f'{stem}.o', late])
    print(f'{stem}: {len(used)} original bindings, ' + ', '.join(f'{c} matches {len(n)} diversities' for c, _, n in classes))
    return [late, *bind_objs]


extra_objects += bind_class(eth_out, 'eth', 'ShengEthernet',
                            (('ShengEthernet', 'IOEthernetController', eth_abi['slots']),
                             ('ShengWifiInterface', 'IOEthernetInterface', eth_abi['interface_slots'])),
                            ('IONetworkController', 'IOEthernetController', 'IONetworkMedium',
                             'IONetworkInterface', 'IOEthernetInterface', 'IOOutputQueue'), eth_abi)
extra_sources += [eth_abi_path, eth_src]

# Wi-Fi: the board code, the network side and the driver module (Linux's ath11k). A14_WIFI_MODULE names the module's sources.
wifi_module = Path(os.environ.get('A14_WIFI_MODULE') or tree / '.cache/Ath12kWifi').resolve()
require((wifi_module / 'include/nw_abi.h').is_file(), 'the Wi-Fi module sources: set A14_WIFI_MODULE (docs/linux-build.md)')
wifi_out = out / 'wifi'
wifi_out.mkdir(parents=True, exist_ok=True)
wifi_include = ('-I', str(wifi_src), '-I', str(wifi_module / 'include'))
compile_cpp(wifi_src / 'A14Wifi.cpp', wifi_out / 'A14Wifi.o', wifi_include)
compile_cpp(wifi_src / 'WifiNet.cpp', wifi_out / 'WifiNet.o', (*wifi_include, '-Wno-unused-but-set-global'))
recipe_line = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json'
bsd_recipe = json.loads(recipe_line.read_text().strip().rstrip(','))
bsd_command = [str(wifi_src / 'WifiFirmware.c') if a == bsd_recipe['file'] or Path(a).name == 'bsd_init.c' else a for a in bsd_recipe['arguments']]
bsd_command[bsd_command.index('-o') + 1] = str(wifi_out / 'WifiFirmware.o')
subprocess.run([*bsd_command, '-I', str(wifi_src)], check=True, cwd=bsd_recipe['directory'])
module_objects = [line[4:] for line in run(['python3', device / 'scripts/build-a14-wifi.py', wifi_module, wifi_out / 'module', TRIPLE],
                                           text=True).splitlines() if line.startswith('OBJ ')]
extra_objects += [wifi_out / 'A14Wifi.o', wifi_out / 'WifiNet.o', wifi_out / 'WifiFirmware.o', *module_objects]
extra_sources += sorted(p for p in wifi_src.rglob('*') if p.is_file())
print(f'Wi-Fi: {len(module_objects)} module objects')
# Bluetooth: the board code and the driver module (Linux's btqca). A14_BLUETOOTH_MODULE names the module's sources.
bt_src = device / 'package/a14-bluetooth'
bt_module = Path(os.environ.get('A14_BLUETOOTH_MODULE') or tree / '.cache/QcaBluetooth').resolve()
require((bt_module / 'include/qbt.h').is_file(), 'the Bluetooth module sources: set A14_BLUETOOTH_MODULE (docs/linux-build.md)')
bt_out = out / 'bluetooth'
bt_out.mkdir(parents=True, exist_ok=True)
bt_objects = [Path(line[4:]) for line in run(['python3', device / 'scripts/build-a14-bluetooth.py', bt_module, bt_out / 'module', recipe_line],
                                             text=True).splitlines() if line.startswith('OBJ ')]
compile_cpp(bt_src / 'A14Bluetooth.cpp', bt_out / 'A14Bluetooth.o', ('-Oz', '-I', str(bt_module / 'include')))
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](bt_out / 'A14Bluetooth.o')
extra_objects += [bt_out / 'A14Bluetooth.o', *bt_objects]
extra_sources += [*sorted(p for p in bt_src.iterdir()), device / 'scripts/build-a14-bluetooth.py']
# The camera: stage 1, the sensor's power with its light, and the control bus.
cam_src = device / 'package/a14-camera'
cam_out = out / 'camera'
cam_out.mkdir(parents=True, exist_ok=True)
# Without -fno-slp-vectorize the compiler pairs the colour conversion's values in vector registers and moves them to and fro for
# every point: 33 ms a picture instead of 21 (a14-usb-71).
compile_cpp(cam_src / 'A14Camera.cpp', cam_out / 'A14Camera.o', ('-Oz', '-fno-slp-vectorize'))
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](cam_out / 'A14Camera.o')
# Its door for the camera extension has classes, which A14CameraService.cpp registers after the camera has worked.
compile_cpp(cam_src / 'A14CameraService.cpp', cam_out / 'A14CameraService.o', ('-Oz', '-Wno-missing-designated-field-initializers'))
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_A14CameraService.cpp', cam_out / 'A14CameraService.o', cam_out / 'A14CameraService.late.o'])
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](cam_out / 'A14CameraService.late.o')
extra_objects += [cam_out / 'A14Camera.o', cam_out / 'A14CameraService.late.o']
extra_sources += sorted(p for p in cam_src.iterdir() if p.is_file())
# The video decoder: stage 1, the question to the secure firmware.
video_src = device / 'package/a14-video'
video_out = out / 'video'
video_out.mkdir(parents=True, exist_ok=True)
compile_cpp(video_src / 'A14Video.cpp', video_out / 'A14Video.o', ('-Oz',))
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](video_out / 'A14Video.o')
extra_objects += [video_out / 'A14Video.o']
extra_sources += sorted(p for p in video_src.iterdir())

# The A14's keyboard and touchpad as IOHIDDevices of the original IOHIDFamily.
hid_out = out / 'input'
hid_out.mkdir(parents=True, exist_ok=True)
hid_abi_path = ref / 'hid-device-26C5035r.json'
hid_abi = json.loads(hid_abi_path.read_text())
require(hid_abi['kernelcache_sha256'] == ctx['abi']['kernelcache_sha256'], 'HID fixture of the same collection')
hid_family = tree / '.cache/IOHIDFamily-2238.120.5'
if not (hid_family / 'IOHIDFamily/IOHIDDevice.h').is_file():
    subprocess.run(['git', 'clone', '-q', '--depth', '1', '--branch', 'IOHIDFamily-2238.120.5',
                    'https://github.com/apple-oss-distributions/IOHIDFamily.git', str(hid_family)], check=True)
require(run(['git', '-C', hid_family, 'rev-parse', 'HEAD'], text=True).strip() == 'e31e90a24c27ad6cbe981650d12a1a4124065b03',
        'pinned IOHIDFamily source')
hid_include = hid_out / 'include/IOKit'
hid_include.mkdir(parents=True, exist_ok=True)
for link, target in (('hid', hid_family / 'IOHIDFamily'), ('hidsystem', hid_family / 'IOHIDSystem/IOKit/hidsystem')):
    if not (hid_include / link).exists():
        (hid_include / link).symlink_to(target)
hid_src = device / 'package/yoga-usb/A14Input.cpp'
# IOHIDDevice.h needs the generated HIDDriverKit/IOHIDDevice.h, which only an SDK has. On Linux, YOGA_MACOS_SDK names one.
hid_sdk = Path(os.environ.get('YOGA_MACOS_SDK') or macsdk) / 'System/Library/Frameworks/Kernel.framework/Headers'
require((hid_sdk / 'HIDDriverKit/IOHIDDevice.h').is_file(), 'a macOS SDK with Kernel.framework: set YOGA_MACOS_SDK')
compile_cpp(hid_src, hid_out / 'A14Input.o',
            ('-I', str(hid_out / 'include'), '-idirafter', str(hid_sdk), '-Wno-missing-designated-field-initializers'))
extra_objects += bind_class(hid_out, 'hid', 'A14Input', (('A14InputDevice', 'IOHIDDevice', hid_abi['slots']),), ('IOHIDDevice',), hid_abi)
extra_sources += [hid_abi_path, hid_src, hid_src.with_name('A14HidI2c.h'), hid_src.with_name('A14Touchpad.h'), hid_src.with_name('A14TopRow.h'),
                  hid_src.with_name('A14KeyLight.h')]

# The panel's brightness. Its strings and tables go to __DATA_CONST: the kernel's __TEXT has no room for them (constants_to_data there).
light_out = out / 'backlight'
light_out.mkdir(parents=True, exist_ok=True)
light_src = device / 'package/yoga-usb/A14Backlight.cpp'
compile_cpp(light_src, light_out / 'A14Backlight.o', ('-Oz', '-Wno-missing-designated-field-initializers'))
light_late = light_out / 'A14Backlight.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_A14Backlight.cpp', light_out / 'A14Backlight.o', light_late])
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](light_late)
extra_objects.append(light_late)
extra_sources += [light_src, light_src.with_name('A14DpAux.h'), device / 'scripts/build-a14-wifi.py']

# Sound, first step: a look at the audio processor. It has no initializers of its own.
sound_src = device / 'package/yoga-usb/A14Audio.cpp'
sound_out = light_out / 'A14Audio.late.o'
compile_cpp(sound_src, sound_out, ('-Oz',))
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](sound_out)
extra_objects.append(sound_out)
extra_sources += [sound_src, *(sound_src.with_name(n) for n in ('A14Smem.h', 'A14Adsp.h', 'A14Battery.h', 'A14PortTalk.h', 'A14ChargeLog.h', 'A14PdChip.h', 'A14Rpmh.h', 'A14SoundLink.h', 'A14Speakers.h', 'A14SoundGraph.h', 'A14Smmu.h', 'A14SoundRing.h', 'A14SoundPlayer.h', 'A14SoundRecorder.h', 'A14Mics.h', 'A14SoundWire.h', 'A14Headphones.h', 'QcomGlink.c', 'QcomGlink.h'))]
# Its door for the audio server has classes, which A14SoundService.cpp registers when the speakers are there.
door_src = sound_src.with_name('A14SoundService.cpp')
compile_cpp(door_src, light_out / 'A14SoundService.o', ('-Oz', '-Wno-missing-designated-field-initializers'))
door_late = light_out / 'A14SoundService.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_A14SoundService.cpp', light_out / 'A14SoundService.o', door_late])
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](door_late)
extra_objects.append(door_late)
extra_sources.append(door_src)
# The battery for macOS, with a class of its own that is registered at the first reading.
battery_src = sound_src.with_name('A14BatteryService.cpp')
compile_cpp(battery_src, light_out / 'A14BatteryService.o', ('-Oz', '-Wno-missing-designated-field-initializers'))
battery_late = light_out / 'A14BatteryService.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_A14BatteryService.cpp', light_out / 'A14BatteryService.o', battery_late])
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](battery_late)
extra_objects.append(battery_late)
extra_sources.append(battery_src)

# Sleep and wake. No classes, so no initializers.
sleep_src = device / 'package/yoga-usb/A14Sleep.cpp'
sleep_out = light_out / 'A14Sleep.late.o'
compile_cpp(sleep_src, sleep_out, ('-Oz', '-Wno-missing-designated-field-initializers'))
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](sleep_out)
extra_objects.append(sleep_out)
extra_sources += [sleep_src, sleep_src.with_name('A14Sleep.h'), sleep_src.with_name('A14Rest.h')]
# The power button. No classes either.
button_src = device / 'package/yoga-usb/A14PowerButton.cpp'
button_out = light_out / 'A14PowerButton.late.o'
compile_cpp(button_src, button_out, ('-Oz', '-Wno-missing-designated-field-initializers'))
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](button_out)
extra_objects.append(button_out)
extra_sources += [button_src, button_src.with_name('A14PowerButton.h')]
# Temperatures and the fan. No classes either.
heat_src = device / 'package/yoga-usb/A14Heat.cpp'
heat_out = light_out / 'A14Heat.late.o'
compile_cpp(heat_src, heat_out, ('-Oz', '-Wno-missing-designated-field-initializers'))
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](heat_out)
extra_objects.append(heat_out)
extra_sources += [heat_src, heat_src.with_name('A14Heat.h')]
# The speed and the rest of the cores. No classes either.
power_src = device / 'package/yoga-usb/A14CpuPower.cpp'
power_out = light_out / 'A14CpuPower.late.o'
compile_cpp(power_src, power_out, ('-Oz', '-Wno-missing-designated-field-initializers'))
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](power_out)
extra_objects.append(power_out)
extra_sources += [power_src, power_src.with_name('A14CpuPower.h')]
# USB-A and the second USB-C port, on AppleUSBXHCI of the original collection. The fixture and the header made from it follow UniXNU-sheng.
usb_src = device / 'package/a14-ports/A14Ports.cpp'
usb_abi_path = usb_src.with_name('usb-xhci-26C5035r.json')
usb_abi = json.loads(usb_abi_path.read_text())
require(usb_abi['kernelcache_sha256'] == ctx['abi']['kernelcache_sha256'], 'USB fixture of the same collection')
usb_out = out / 'ports'
usb_out.mkdir(parents=True, exist_ok=True)
usb_header = """// Generated from the reviewed AppleUSBXHCI fixture; opaque private storage only.
#pragma once
#include <IOKit/IOService.h>
class IOInterruptEventSource;
class IOFilterInterruptEventSource;
"""
for slot, macro in usb_abi['macros'].items():
    usb_header += f'#define {macro} {usb_abi["methods"][slot]["name"]}\n'
usb_header += f"""class AppleUSBXHCI : public IOService {{
 OSDeclareAbstractStructors(AppleUSBXHCI)
 unsigned char originalPrivate[{usb_abi['instance_size']}-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool didTerminate(IOService *,IOOptionBits,bool *) override;
 void systemWillShutdown(IOOptionBits) override;
 void registerService(IOOptionBits options=0) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool open(IOService *,IOOptionBits options=0,void *arg=nullptr) override;
 void close(IOService *,IOOptionBits options=0) override;
 bool handleOpen(IOService *,IOOptionBits,void *) override;
 void handleClose(IOService *,IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool terminate(IOOptionBits options=0) override;
 bool matchPropertyTable(OSDictionary *,SInt32 *) override;
 bool attach(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn message(UInt32,IOService *,void *arg=nullptr) override;
 void PMstop() override;
 IOReturn setPowerState(unsigned long,IOService *) override;
 unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
 unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
"""
usb_kernel = range(*(int(v, 16) for v in usb_abi['kernel_text']))
for i in range(usb_abi['base_slots'], len(usb_abi['slots'])):
    m = usb_abi['methods'][str(i)]
    usb_header += f' virtual {m["returns"]} {m["name"]}({m["parameters"]});\n'
usb_header += f'}};\nstatic_assert(sizeof(AppleUSBXHCI)=={usb_abi["instance_size"]},"Original controller instance size");\n'
(usb_out / 'OriginalUsbXhciABI.h').write_text(usb_header)
compile_cpp(usb_src, usb_out / 'A14Ports.o', ('-Oz', '-I', str(usb_out), '-Wno-missing-designated-field-initializers'))
usb_objects = bind_class(usb_out, 'ports', 'A14Ports', (('A14Xhci', 'AppleUSBXHCI', usb_abi['slots']),), ('AppleUSBXHCI',), usb_abi)
# A slot of the original that its own kext fills must not end up with the kernel's IOService version.
usb_raw = (usb_out / 'A14Ports.o').read_bytes()
for i, (name, _) in enumerate(object_vtable(usb_raw, object_symbols(usb_raw), '__ZTV7A14Xhci', usb_abi['base_slots'])):
    require(i in (0, 1, 7) or int(usb_abi['slots'][i][0], 16) in usb_kernel or 'AppleUSBXHCI' in name or 'A14Xhci' in name,
            f'A14Xhci slot {i} ({name}) reaches the original override')
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](usb_objects[0])
extra_objects += usb_objects
extra_sources += [usb_abi_path, usb_src, usb_src.with_name('A14UsbPower.h')]
# The HDMI socket, a second subclass of the display family's class. Names that NativeLegacyDisplay does not use get a stub of their own.
hdmi_src = device / 'package/a14-hdmi/A14Hdmi.cpp'
hdmi_out = out / 'hdmi'
hdmi_out.mkdir(parents=True, exist_ok=True)
compile_cpp(hdmi_src, hdmi_out / 'A14Hdmi.o', ('-Oz', '-I', str(out), '-I', str(gop.parent), '-Wno-missing-designated-field-initializers', '-Wno-unused-function'))
hdmi_raw = (hdmi_out / 'A14Hdmi.o').read_bytes()
hdmi_found = object_symbols(hdmi_raw)
hdmi_slots, hdmi_known, hdmi_new = ctx['slots'], ctx['bindings'], {}
hdmi_entries = object_vtable(hdmi_raw, hdmi_found, '__ZTV13A14HdmiScreen', len(hdmi_slots) + 1)
require(all(hdmi_entries[:len(hdmi_slots)]) and not hdmi_entries[len(hdmi_slots)], f'A14HdmiScreen: exactly the {len(hdmi_slots)} entries')
hdmi_owned = 0
for i, (name, word) in enumerate(hdmi_entries[:len(hdmi_slots)]):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == hdmi_slots[i][1],
            f'A14HdmiScreen slot {i} ({name}) signed with the original diversity')
    if name.startswith(('__ZN13A14HdmiScreen', '__ZNK13A14HdmiScreen')):
        hdmi_owned += 1
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in ctx['pure'], f'A14HdmiScreen slot {i}: the abstract original slot is implemented')
        if name not in hdmi_known:
            require(hdmi_new.setdefault(name, hdmi_slots[i][0] + slide) == hdmi_slots[i][0] + slide, f'{name}: one original address')
        else:
            require(hdmi_known[name] == hdmi_slots[i][0] + slide, f'A14HdmiScreen slot {i} ({name}) is the original entry')
    else:
        require(i < BASE, f'A14HdmiScreen slot {i} ({name}) is a kernel method within the IOService slots')
hdmi_missing = {n for n, _, k in hdmi_found if k == 1 and 'IOMobileFramebufferLegacy' in n} - set(hdmi_known) - set(hdmi_new)
require(not hdmi_missing, f'A14HdmiScreen: imports bound to the collection: {sorted(hdmi_missing)}')
hdmi_late = hdmi_out / 'A14Hdmi.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_A14Hdmi.cpp', hdmi_out / 'A14Hdmi.o', hdmi_late])
runpy.run_path(str(device / 'scripts/build-a14-wifi.py'))['constants_to_data'](hdmi_late)
extra_objects += [hdmi_late, *(emit_collection_bindings(hdmi_out, 'hdmi', set(hdmi_new), hdmi_new) if hdmi_new else [])]
extra_sources += [hdmi_src, hdmi_src.with_name('A14HdmiLink.h'), hdmi_src.with_name('ShengDpCore.h')]
print(f'A14HdmiScreen: {hdmi_owned} own entries, {len(hdmi_new)} more original bindings, {len(hdmi_slots)} diversities match')

archive = out / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
ctx['run'](['xcrun', 'ar', 'rcs', archive, ctx['late'], out / 'original-bindings.o',
            out / 'original-addresses.o', out / 'LegacyDisplayProbe.o', out / 'LegacyDisplaySupport27.o',
            *extra_objects])
sources = [builder, abi_path, probe, driver, compiler, staged, Path(__file__).resolve(), *extra_sources,
           *(probe.with_name(name) for name in ('YogaPresenter.h', 'YogaSwapTest.h', 'A14Scale.h', 'A14SurfaceLock.h')),
           *sorted((tree / 'drivers/GopFramebuffer').glob('*.h')),
           tree / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp']
sha = ctx['sha']
report = dict(source_sha256={str(p): sha(p) for p in sources},
              archive_sha256=sha(archive), kernelcache_sha256=ctx['abi']['kernelcache_sha256'],
              generated_abi_sha256=sha(out / 'OriginalLegacyFramebufferABI.h'),
              compiled_object_sha256=sha(ctx['obj']), bindings={n: hex(v) for n, v in ctx['bindings'].items()},
              virtual_entries=len(ctx['slots']), owned_entries=ctx['owned'], inherited_native_entries=ctx['native'],
              original_bindings='fixed-collection-addresses', original_instructions_modified=False)
(out / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print('Yoga GOP framebuffer archive', sha(archive))
