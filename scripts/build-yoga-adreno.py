#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the Adreno740 kernel GPU runtime + ArmSmmu4K + AdrenoPM4 + Yoga X1-85 live
runtime glue into build/adreno740/libAdreno740.a (before build-adreno740-accelerator.py).
No SM8550/sheng GMU or ZAP firmware inputs are compiled or embedded.
"""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ['UNIXNU_DEVICE']).resolve()
sys.path.insert(0, str(ROOT / 'scripts'))
from kernel_target import TRIPLE

c_recipe = json.loads(
    (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json')
    .read_text().strip().rstrip(',')
)
cxx_recipe = json.loads(
    (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
    .read_text().strip().rstrip(',')
)

out = ROOT / 'build/adreno740'
out.mkdir(parents=True, exist_ok=True)

fw_header = os.environ.get('YOGA_GPU_FW_HEADER')
if not fw_header or not Path(fw_header).is_file():
    sys.exit('YOGA_GPU_FW_HEADER must point to the fetched gen71500 firmware header')
fw_include = str(Path(fw_header).resolve().parent)

# Board-independent Adreno740 kernel runtime (excludes SM8550 GMU/Service and staged Accelerator).
ADRENO_CPP = (
    'NativeAdrenoCpInit.cpp',
    'NativeAdrenoCpu.cpp',
    'NativeAdrenoGpu.cpp',
    'NativeAdrenoGpuContext.cpp',
    'NativeAdrenoIrq.cpp',
    'NativeAdrenoKernelTime.cpp',
    'NativeAdrenoMemory.cpp',
    'NativeAdrenoPool.cpp',
    'NativeAdrenoPreempt.cpp',
    'NativeAdrenoPublish.cpp',
    'NativeAdrenoPwrup.cpp',
    'NativeAdrenoRing.cpp',
    'NativeAdrenoSha256.cpp',
    'NativeAdrenoSmmuContext.cpp',
    'NativeAdrenoSmmuMemory.cpp',
    'NativeAdrenoSubmit.cpp',
    'NativeAdrenoTimer.cpp',
    'NativeAdrenoUserClient.cpp',
    'NativeAdrenoVm.cpp',
)

sources = sorted(p for p in (ROOT / 'kits/ArmSmmu4K').glob('ArmSmmu4K*.c'))
sources += [ROOT / 'kits/AdrenoPM4/AdrenoPM4.c']
sources += [ROOT / 'drivers/Adreno740' / name for name in ADRENO_CPP]
sources += [DEVICE / 'package/yoga-usb/YogaAdrenoRuntime.cpp']

# The GPU goes off in a sleep (package/yoga-usb/A14GpuRest.h). This starts it again with the driver's own recovery, under its lock, with no
# job to blame.
RESUME = """extern "C" IOReturn native_adreno_resume(void)
{
    if(!g.lock || !g.submit || !g.restart)return kIOReturnNotReady;
    IOLockLock(g.lock);
    waitRetireIdleLocked();
    NativeAdrenoRecovery result{};
    const IOReturn status=g.submit->recover(g.restart,g.restart_cookie,&g.clock,&result,0);
    if(status)g.status.noteFault();
    else g.status.noteSuspend();
    publishSharedStatus();
    IOLockUnlock(g.lock);
    fencePass(true);
    return status;
}
"""
publish = ROOT / 'drivers/Adreno740/NativeAdrenoPublish.cpp'
marker = "/* msm's hangcheck timer: "
text = publish.read_text()
if text.count(marker) != 1:
    sys.exit('NativeAdrenoPublish.cpp has changed: no place for native_adreno_resume')
patched = out / 'NativeAdrenoPublish.cpp'
patched.write_text(text.replace(marker, RESUME + marker))
sources[sources.index(publish)] = patched

# A14SurfaceLock.h waits for every job that may write its picture, so also for one that did not say in full what it writes. A submission has
# room for 40 buffers. tools/build-gpu-addon.py puts the written ones first when there are more, and sets bit 7 of the reasons when all of
# them fit. Such a job is left out here if none of them is the picture (bit 5 of the flags). For the log: the reasons from bit 8 on (bit 17 for
# too many targets), and bit 4 when the list names the picture. The display asks with three addresses and gets the old answer.
WHY = """            if(first_pa) {
                const uint32_t why=job.manifest.reasons&0x1ff;
                bool named=false,sure=job.vm && why==(1u<<4|1u<<7);
                for(uint32_t k=0;job.vm && k<job.manifest.count && k<NativeAdrenoAbiMaxManifestLegacyAccesses;++k) {
                    if(!(job.manifest.entries[k].access&2u))continue;
                    NativeAdrenoWriteTarget w{};
                    if(!job.vm->describeSurfaceTarget(job.manifest.entries[k].vm_handle,&w))sure=false;
                    else if(w.first_pa==first_pa) {named=true;break;}
                }
                if(!named && sure && !mid_pa && !last_pa) {
                    info->flags|=1u<<5;
                    continue;
                }
                info->flags|=(why?why:job.manifest.has_manifest?1u<<9:1u<<6)<<8;
                if(named)info->flags|=1u<<4;
            }
"""
submit = ROOT / 'drivers/Adreno740/NativeAdrenoSubmit.cpp'
marker = """            match=true;
            info->flags|=(1u<<0);
"""
text = submit.read_text()
if text.count(marker) != 1:
    sys.exit('NativeAdrenoSubmit.cpp has changed: no place for the reasons of a surface lock')
patched = out / 'NativeAdrenoSubmit.cpp'
patched.write_text(text.replace(marker, WHY + marker))
sources[sources.index(submit)] = patched

trace_hash = hashlib.sha256()
for path in sorted((ROOT / 'drivers/Adreno740').glob('Native*')):
    if path.is_file():
        trace_hash.update(path.name.encode())
        trace_hash.update(path.read_bytes())
trace_id = trace_hash.hexdigest()[:16]
(out / 'gpu-trace-build.json').write_text(json.dumps({
    'source_sha256': trace_hash.hexdigest(),
    'trace_source_id': trace_id,
    'target': TRIPLE,
}, indent=2) + '\n')

objects = []
for source in sources:
    if not source.is_file():
        sys.exit(f'Missing Adreno runtime source: {source}')
    recipe = c_recipe if source.suffix == '.c' else cxx_recipe
    obj = out / (source.stem + ('.kit.o' if source.suffix == '.c' else '.o'))
    command, i = [], 0
    args = recipe['arguments']
    while i < len(args):
        value = args[i]
        if value == recipe['file']:
            command.append(str(source))
        elif value == '-o':
            command += ['-o', str(obj)]
            i += 1
        elif value in ('-MF', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            command.append(value)
        i += 1
    command += [
        '-I', str(ROOT / 'kits/ArmSmmu4K'),
        '-I', str(ROOT / 'kits/AdrenoPM4'),
        '-I', str(ROOT / 'kits/Sm8550Platform'),
        '-I', str(ROOT / 'kits/AdrenoFirmware'),
        '-I', str(ROOT / 'drivers/Adreno740'),
        '-I', str(ROOT / 'build/adreno740/include'),
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-I', str(DEVICE / 'package/yoga-usb'),
        '-I', fw_include,
        '-DNATIVE_GPU_BUILD_ID=0x' + trace_id + 'ULL',
        '-Wall', '-Wextra', '-Werror',
        '-Wno-unused-parameter',
        '-Wno-incompatible-sysroot',
        '-Wno-c99-designator',
        '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion',
        '-Wno-unnecessary-virtual-specifier',
    ]
    result = subprocess.run(command, cwd=recipe['directory'], capture_output=True, text=True)
    if result.returncode:
        sys.exit(f'{source}:\n{result.stderr[-3000:]}')
    objects.append(obj)

archive = out / 'libAdreno740.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)

defined = subprocess.run(['xcrun', 'nm', '-g', archive], capture_output=True, text=True, check=True).stdout
required = (
    '_ArmSmmu4KBindMmio',
    '_ArmSmmu4KAttachStreams',
    '_AdrenoPM4Type7',
    '_NativeAdrenoGpuContextBringup',
    '_native_adreno_publish',
    '_yoga_gpu_live_bringup',
    '_yoga_gpu_live_status_report',
    '_yoga_gpu_live_is_active',
)
missing = [s for s in required if (' T ' + s) not in defined and (' S ' + s) not in defined]
if missing:
    sys.exit('Missing required Yoga Adreno archive symbols: ' + ', '.join(missing))

print(f'PASS: Yoga Adreno740 archive built ({len(objects)} objects, {archive.stat().st_size} bytes)')
