#!/usr/bin/env python3
"""Build the upstream verified storage runtime with the Yoga USB transport."""
import os
from pathlib import Path
import re
import shutil
import sys


TREE = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ['UNIXNU_DEVICE'])
REFERENCE = Path(os.environ['YOGA_STORAGE_REFERENCE'])
OUTPUT = TREE / 'build/yoga-usb-sources'
POLICY_LIMIT = 144 * 1024 * 1024


def replace(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f'Expected one upstream source anchor {old!r}')
    return source.replace(old, new, 1)


def body(source, signature, implementation):
    # These definitions start and end at column zero in the pinned component.
    pattern = rf'(?m)^({re.escape(signature)}[^\n]*\n)\{{\n.*?^\}}$'
    result, count = re.subn(pattern, lambda m: m[1] + '{\n' + implementation + '\n}',
                            source, flags=re.S)
    if count != 1:
        raise ValueError(f'Expected one upstream definition of {signature}')
    return result


def adapt_diagnostics(native):
    # Keep failures visible without turning an optional diagnostic into a panic.
    # Only the publisher formats the shared registry buffer, never a read worker.
    native = replace(native, '  panic ("%s", gRootDiagnosticText);',
                     r'  IOLog ("Yoga root: %s\n", gRootDiagnosticText);')
    native = replace(native, '  char label[32] = {};', '''  char label[32] = {};
  uint32_t yogaReadSeen = 0;
  uint32_t yogaReadError = 0;''')
    native = replace(native, '    rootDiagnosticFailure ("root window read failed");',
                     r'''    native_ufs_root_failure = "root window read failed";
    __atomic_store_n (&yogaReadError, static_cast<uint32_t> (result), __ATOMIC_RELAXED);
  }
  if (gRootDiagnosticEnabled && !__atomic_exchange_n (&yogaReadSeen, 1u, __ATOMIC_RELAXED)) {
    IOLog ("Yoga root: %s first completion sector=%llu count=%llu done=%llu status=0x%x\n",
           windowLabel (), static_cast<unsigned long long> (block), static_cast<unsigned long long> (count),
           static_cast<unsigned long long> (done), static_cast<unsigned> (result));''')
    native = replace(native, '  const char *windowLabel () const { return label; }',
                     '''  const char *windowLabel () const { return label; }
  uint32_t lastReadError () const { return __atomic_load_n (&yogaReadError, __ATOMIC_RELAXED); }''')
    native = replace(native, 'static bool mediaWithUuidExists (const char *uuid, NativeUfsBlock *window)',
                     'static bool mediaWithUuidExists (const char *uuid, NativeUfsBlock *window, unsigned &candidates)')
    native = replace(native, '        if (!media) break;', '''        if (!media) break;
        ++candidates;''')
    native = replace(native, '        ready = mediaWithUuidExists (uuid, device);',
                     r'''        unsigned candidates = 0;
        ready = mediaWithUuidExists (uuid, device, candidates);
        if (gRootDiagnosticEnabled && (ready || tick % 50 == 0)) {
          IOLog ("Yoga root: window=%u %s tick=%u uuid_matches=%u ancestor=%u published=%u "
                 "total_requests=%llu bytes=%llu verified=%llu failures=%llu integrity=%u last_read_error=0x%x\n",
                 index, device->windowLabel (), tick, candidates, ready ? 1u : 0u,
                 static_cast<unsigned> (native_ufs_blocks_published),
                 static_cast<unsigned long long> (__atomic_load_n (&gWindowRequests, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long> (__atomic_load_n (&gWindowBytes, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long> (__atomic_load_n (&native_ufs_verified_blocks, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long> (__atomic_load_n (&native_ufs_block_failures, __ATOMIC_RELAXED)),
                 __atomic_load_n (&native_ufs_integrity_failures, __ATOMIC_RELAXED), device->lastReadError ());
        }''')
    # Properties may be replaced while IOKit matching progresses.
    native = replace(native, '''    OSString *id = OSDynamicCast (OSString, entry->getProperty ("UUID"));
    OSString *bsd = OSDynamicCast (OSString, entry->getProperty (kIOBSDNameKey));''',
                     '''    OSObject *idValue = entry->copyProperty ("UUID");
    OSObject *bsdValue = entry->copyProperty (kIOBSDNameKey);
    OSString *id = OSDynamicCast (OSString, idValue);
    OSString *bsd = OSDynamicCast (OSString, bsdValue);
    IORegistryEntry *parent = entry->copyParentEntry (gIOServicePlane);''')
    native = replace(native, r'uuid=%.36s\n",', r'uuid=%.36s parent=%.32s\n",')
    native = replace(native, '                      id ? id->getCStringNoCopy () : "-");',
                     '''                      id ? id->getCStringNoCopy () : "-",
                      parent ? parent->getMetaClass ()->getClassName () : "-");
    OSSafeReleaseNULL (parent);
    OSSafeReleaseNULL (bsdValue);
    OSSafeReleaseNULL (idValue);''')
    return native


def adapt_isc(native):
    # Keep auxiliary media outside the signed root publication plan. It has
    # no vr_view and cannot satisfy a verified System/App/OS UUID query.
    anchor = 'class NativeUfsBlock : public IOBlockStorageDevice {'
    native = replace(native, anchor, '#include "YogaIsc.h"\n' + anchor)
    native = replace(native, '  char label[32] = {};', '''  char label[32] = {};
  YogaDataOverlay iscStorage;
  YogaDataOverlay *isc = nullptr;
  YogaIscSeed seed;
  bool iscFailed = false;''')
    native = replace(native, '  const char *windowLabel () const', '''  bool configureIsc () {
    if (bytes || online || isc) return false;
    windowLock = IOLockAlloc ();
    if (!windowLock) return false;
    isc = &iscStorage;
    isc->limit = 64ULL << 20;
    bytes = YogaIscSeed::bytes;
    strlcpy (label, "Yoga ISC", sizeof (label));
    return true;
  }
  const char *windowLabel () const''')
    native = replace(native, 'if (!bounceFree || !windowLock || !IOBlockStorageDevice::start (provider))',
                     'if ((!isc && !bounceFree) || !windowLock || !IOBlockStorageDevice::start (provider))')
    native = replace(native, '*value = true; return kIOReturnSuccess; }', '*value = !isc; return kIOReturnSuccess; }')
    native = replace(native, 'return const_cast<char *> ("UFS LUN 0 userdata window, read-only");',
                     'return const_cast<char *> (isc ? "ISC volatile RAM" : "UFS LUN 0 userdata window, read-only");')
    native = replace(native, 'void NativeUfsBlock::free ()\n{', '''void NativeUfsBlock::free ()
{
  if (isc) {
    isc->clear ();
    isc = nullptr;
  }''')
    native = replace(native, '  if (buffer->getDirection () != kIODirectionIn) {', r'''  if (isc) {
    if (!online) return kIOReturnNotReady;
    const bool writing = buffer->getDirection () == kIODirectionOut;
    if (!writing && buffer->getDirection () != kIODirectionIn) return kIOReturnBadArgument;
    if (writing && !seed.writable (block * 512, count * 512)) return kIOReturnNotWritable;
    bool oom = false;
    IOLockLock (windowLock);
    const uint64_t actual = iscFailed ? 0 : isc->transfer (seed, buffer, writing, block * 512, count * 512, oom);
    const IOReturn result = actual == count * 512 ? kIOReturnSuccess : (oom ? kIOReturnNoMemory : kIOReturnIOError);
    if (writing && result) iscFailed = true;
    const bool report = !isc->reported && writing && !result;
    if (report) isc->reported = true;
    IOLockUnlock (windowLock);
    if (report || result)
      IOLog ("Yoga ISC: write=%u lba=%llu actual=%llu status=0x%x\n", (unsigned)writing,
             (unsigned long long)block, (unsigned long long)actual, (unsigned)result);
    completion->action (completion->target, completion->parameter, result, actual);
    return kIOReturnSuccess;
  }
  if (buffer->getDirection () != kIODirectionIn) {''')
    return replace(native, 'static void publishThread (void *, wait_result_t)\n{', r'''static void publishThread (void *, wait_result_t)
{
  NativeUfsBlock *aux = OSTypeAlloc (NativeUfsBlock);
  const bool attached = aux && aux->init (static_cast<OSDictionary *> (nullptr)) &&
                        aux->configureIsc () && aux->attach (gPendingProvider);
  if (attached && aux->start (gPendingProvider)) {
    IOLog ("Yoga ISC: published GPT, %u sparse pages, 64 MiB volatile overlay\n", YogaIscSeed::pages);
  } else {
    if (attached) aux->detach (gPendingProvider);
    IOLog ("Yoga ISC: publication failed\n");
  }
  if (aux) aux->release ();''')


def adapt_transport():
    upstream = TREE / 'drivers/ShengUfs'
    OUTPUT.mkdir(parents=True, exist_ok=True)
    for path in upstream.glob('*.h'):
        shutil.copyfile(path, OUTPUT / path.name)
    native = (upstream / 'NativeUfs.cpp').read_text()
    native = '#include "YogaUsbTransport.h"\n' + native
    native = body(native, 'static bool hostBringUp (', '  return yogaUsbStart (why);')
    native = body(native, 'static unsigned storeMode (', '  return 0;')
    native = body(native, 'bool NativeUfs::start (', '''  unsigned enabled = 0;
  if (!PE_parse_boot_argn ("yoga-usb-root", &enabled, sizeof (enabled)) || enabled != 1 ||
      !OSDynamicCast (IOPlatformExpertDevice, provider)) return false;
  unsigned diagnostic = 0;
  PE_parse_boot_argn ("native-ufs-diagnostics", &diagnostic, sizeof (diagnostic));
  gRootDiagnosticEnabled = diagnostic == 1;
  // startRoot owns the single IOService::start call and its failure unwind.
  return startRoot (provider);''')
    shutil.copyfile(os.environ['YOGA_ISC_HEADER'], OUTPUT / 'YogaIscSeed.h')
    shutil.copyfile(os.environ['YOGA_GPU_FW_HEADER'], OUTPUT / 'YogaGen71500Fw.h')
    native = adapt_isc(adapt_diagnostics(native))
    (OUTPUT / 'NativeUfs.cpp').write_text(native + '\n#include "YogaPlatform.h"\n')

    commands = (upstream / 'RootCommands.h').read_text()
    commands = body(commands, 'static IOReturn hostRead4k (', '  return yogaUsbRead4k (lun, lba, blocks, dst);')
    commands = body(commands, 'static IOReturn hostWrite4k (', '  return kIOReturnNotWritable;')
    (OUTPUT / 'RootCommands.h').write_text(commands)

    layout = (upstream / 'RootLayout.h').read_text()
    start = layout.index('  gRootDiagnostic.stage = "GPT header";')
    end = layout.index('  gRootDiagnostic.first = layout->userdataFirst;', start)
    layout = layout[:start] + '''  bzero (layout, sizeof (*layout));
  if (!yogaUsbRootRange (&layout->userdataFirst, &layout->userdataLast, why)) return false;
''' + layout[end:]
    (OUTPUT / 'RootLayout.h').write_text(layout)


def adapt_ram_block(native):
    native = replace(native, '#include "SparseDisk.h"',
                     '#include "SparseDisk.h"\n#include "YogaDataOverlay.h"\n#include "YogaDataStore.h"\n#include <sys/sysctl.h>\n#include <sys/errno.h>')
    native = replace(native, '  bool isBig = false;', '  bool isBig = false;\n  YogaDataOverlay yogaData;\n  YogaDataStore yogaStore;')
    native = replace(native, '  memcpy(native_ram_block_seed_sha256,seedHash,32);',
                     '''  if (isBig) yogaData.limit = max_mem / 5 * 2;
  if (isBig) openYogaStore();
  memcpy(native_ram_block_seed_sha256,seedHash,32);''')
    start = native.index('  if(isBig && !direct) {')
    end = native.index('  if(sparse.pages||isBig){', start)
    if 'return kIOReturnNotReady;' not in native[start:end]:
        raise ValueError('Unexpected packed seed write policy')
    native = native[:start] + '''  bool firstWrite = false;
  if (isBig && !direct) {
    const bool write = buffer->getDirection() == kIODirectionOut;
    const bool saved = yogaStore.state == YogaDataStore::State::Ready;
    actual = saved ? yogaStore.transfer(big, buffer, write, block * 512, bytes, noMemory)
                   : yogaData.transfer(big, buffer, write, block * 512, bytes, noMemory);
    firstWrite = write && actual == bytes && !yogaData.reported;
    if (firstWrite) yogaData.reported = true;
    __atomic_fetch_add(write ? &native_ram_block_writes : &native_ram_block_reads, 1, __ATOMIC_RELAXED);
    if (noMemory && !yogaDataFull) {
      yogaDataFull = true;
      if (saved) printf("Yoga Data: the file on the drive is full, %u blocks free\\n", yogaStore.freeBlocks);
      else printf("Yoga Data: the disk in memory is full at %llu MB\\n", (unsigned long long)(yogaData.resident >> 20));
    }
    reportYogaData();
  } else ''' + native[end:].lstrip()
    native = replace(native, '  completion->action(completion->target, completion->parameter, status, actual);',
                     '''  if (firstWrite) printf("Yoga Data: first write completed, saved=%u %llu bytes\\n", (unsigned)(yogaStore.state == YogaDataStore::State::Ready), (unsigned long long)actual);
  if (status) printf("Yoga Data: block=%llu actual=%llu/%llu status=0x%x\\n",
                     (unsigned long long)block, (unsigned long long)actual, (unsigned long long)bytes, (unsigned)status);
  completion->action(completion->target, completion->parameter, status, actual);''')
    # APFS copies on write. Without discards every block it has ever used stays in memory.
    native = replace(native, '  IOReturn doSynchronizeCache() override {', '''  bool yogaDataFull = false;
  // With the file on the drive, changes are there and only wait in memory. Without it they are lost at power-off.
  void openYogaStore() {
    static const char *const states[] = {"no file on the drive", "ready", "it belongs to another first disk", "damaged", "cannot be read"};
    const YogaDataStore::State opened = yogaStore.open(big, seedHash);
    const bool saved = opened == YogaDataStore::State::Ready;
    printf("Yoga Data: saved=%u (%s), save %llu, %u of %u blocks free\\n", (unsigned)saved, states[(unsigned)opened],
           (unsigned long long)yogaStore.generation, yogaStore.freeBlocks, yogaStore.blocks);
    if (yogaStore.skipped.generation)
      printf("Yoga Data: save %llu was not read at first: fault %u at %u, block %u%s\\n", (unsigned long long)yogaStore.skipped.generation,
             (unsigned)yogaStore.skipped.fault, yogaStore.skipped.index, yogaStore.skipped.block,
             saved && yogaStore.generation != yogaStore.skipped.generation ? "; the one before it is used" : "");
    if (yogaStore.mended) printf("Yoga Data: %u pages had a block that was given twice, and have their own now\\n", yogaStore.mended);
    setProperty("YogaDataSaved", saved ? kOSBooleanTrue : kOSBooleanFalse);
    if (!saved) return;
    setProperty("YogaDataFileBytes", yogaStore.blocks * 4096ULL, 64);
    yogaSaved = this;
    offerSpaceChoice();
    thread_t thread;
    if (kernel_thread_start(commitYogaStore, this, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  }
  static NativeRamBlock *yogaSaved;
  static void offerSpaceChoice();
  static YogaDataStore *savedStore() { return yogaSaved ? &yogaSaved->yogaStore : nullptr; }
  static void commitYogaStore(void *self, wait_result_t) {
    YogaDataStore &store = static_cast<NativeRamBlock *>(self)->yogaStore;
    for (bool failed = false;;) {
      IOSleep(failed ? 5000 : 500);
      if (!store.due(yogaStoreNow())) continue;
      const bool ok = store.commit();
      if (ok == failed) printf("Yoga Data: save %llu %s\\n", (unsigned long long)store.generation, ok ? "worked again" : "failed, trying again");
      failed = !ok;
    }
  }
  void reportYogaData() {
    native_ram_block_resident_bytes = big.resident + yogaData.resident + (yogaStore.pool.runs << 20);
    yoga_data_discarded_bytes = yogaData.discarded;
    yoga_data_runs = yogaData.pool.runs;
  }
  IOReturn doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 count, IOStorageUnmapOptions) override {
    if (!online) return kIOReturnNotReady;
    if (!isBig || direct) return kIOReturnUnsupported;
    const bool saved = yogaStore.state == YogaDataStore::State::Ready;
    IOLockLock(gate);
    for (UInt32 i = 0; i < count; ++i) {
      if (extents[i].blockStart >= capacity || extents[i].blockCount > capacity - extents[i].blockStart) continue;
      if (saved) yogaStore.discard(extents[i].blockStart * 512, extents[i].blockCount * 512);
      else yogaData.discard(big, extents[i].blockStart * 512, extents[i].blockCount * 512);
    }
    reportYogaData();
    IOLockUnlock(gate);
    return kIOReturnSuccess;
  }
  IOReturn doSynchronizeCache() override {
    // Without the gate: the store has its own locks, and requests go on while it saves.
    if (online && yogaStore.state == YogaDataStore::State::Ready) return yogaStore.commit() ? kIOReturnSuccess : kIOReturnIOError;''')
    native = replace(native, '{ *value = writeBack; return kIOReturnSuccess; }',
                     '{ *value = writeBack || yogaStore.state == YogaDataStore::State::Ready; return kIOReturnSuccess; }')
    native = replace(native, 'OSDefineMetaClassAndStructors(NativeRamBlock, IOBlockStorageDevice)', '''OSDefineMetaClassAndStructors(NativeRamBlock, IOBlockStorageDevice)
NativeRamBlock *NativeRamBlock::yogaSaved = nullptr;
// Before the power goes: the file systems have been unmounted, and this leaves nothing in memory.
extern "C" void yoga_data_commit(void) {
  if (!NativeRamBlock::savedStore()) return;
  YogaDataStore &store = *NativeRamBlock::savedStore();
  const bool ok = store.commit();
  printf("Yoga Data: %s, save %llu\\n", ok ? "everything is on the drive" : "the last changes are NOT on the drive", (unsigned long long)store.generation);
}
// How much of the disk has no room in its file on the drive, for a14_space_reserve (a14-honest-space.patch): what the store keeps for its
// own leaves, roots and commits doesn't count as room. 0 without a file, or while the switch is off. The switch is "sysctl kern.a14_space=1",
// byte 41 in the header of a14-adsp.bin, and counts from the next start on. The boot argument a14-space goes first.
extern "C" int a14_drive_mark(uint32_t at, int value);
extern "C" uint64_t yoga_data_shortfall(void) {
  if (!NativeRamBlock::savedStore()) return 0;
  uint32_t on = 0;
  if (!PE_parse_boot_argn("a14-space", &on, sizeof(on))) on = a14_drive_mark(41, -1) == 1;
  if (on != 1) return 0;
  const YogaDataStore &store = *NativeRamBlock::savedStore();
  const uint64_t margin = 1ULL << 18, kept = YogaDataStore::firstBlock + YogaDataStore::spareBlocks + store.cacheLimit + store.leafCount + store.rootCount + margin;
  const uint64_t room = store.blocks > kept ? store.blocks - kept : 0;
  return store.pages > room ? (store.pages - room) * 4096 : 0;
}
static int yoga_data_space_choice(struct sysctl_oid *oid, void *, int, struct sysctl_req *request) {
  int value = a14_drive_mark(41, -1) == 1;
  const int error = sysctl_handle_int(oid, &value, 0, request);
  if (error || !request->newptr) return error;
  if (value != 0 && value != 1) return EINVAL;
  return a14_drive_mark(41, value) == value ? 0 : EIO;
}
static struct sysctl_oid yoga_data_space = SYSCTL_STRUCT_INIT(_kern, OID_AUTO, a14_space, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0,
                                                             yoga_data_space_choice, "I", "macOS sees only the space that its file on the drive has: 1, from the next start on");
void NativeRamBlock::offerSpaceChoice() { sysctl_register_oid(&yoga_data_space); }
extern "C" void yoga_data_report(void) {
  if (!NativeRamBlock::savedStore()) return;
  const YogaDataStore &store = *NativeRamBlock::savedStore();
  printf("Yoga Data: save %llu, %u MB used, %u MB free, %u MB waiting, %llu saves (average %llu ms, longest %llu ms), "
         "%llu MB and %llu maps written, failed %llu, read errors %llu\\n", (unsigned long long)store.generation,
         (store.blocks - store.freeBlocks) >> 8, store.freeBlocks >> 8, store.cached >> 8, (unsigned long long)store.commits,
         (unsigned long long)(store.commits ? store.commitTime / store.commits / 1000 : 0), (unsigned long long)(store.longestCommit / 1000),
         (unsigned long long)(store.pagesWritten >> 8), (unsigned long long)store.mapsWritten,
         (unsigned long long)store.failures, (unsigned long long)store.readFailures);
}''')
    native = replace(native, 'volatile uint64_t native_ram_block_bytes = 0;',
                     '''volatile uint64_t native_ram_block_bytes = 0;
volatile uint64_t yoga_data_discarded_bytes = 0, yoga_data_runs = 0;''')
    native = replace(native, '  online = true;\n  native_ram_block_ready = 1;', '''  if (isBig) {
    // The file system can give back what it deletes.
    OSDictionary *features = OSDictionary::withCapacity(1);
    if (features && features->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue)) setProperty(kIOStorageFeaturesKey, features);
    OSSafeReleaseNULL(features);
    if (yogaStore.state != YogaDataStore::State::Ready)
      printf("Yoga Data: a disk in memory, at most %llu MB\\n", (unsigned long long)(yogaData.limit >> 20));
  }
  online = true;
  native_ram_block_ready = 1;''')
    return replace(native, 'void NativeRamBlock::free()\n{', 'void NativeRamBlock::free()\n{\n  if (yogaStore.state == YogaDataStore::State::Ready) yogaStore.release();\n  yogaData.clear();')


def adapt_runtime():
    runtime = (REFERENCE / 'package/SourceStorage.cpp').read_text()
    start = runtime.index('// Starts the log writer')
    end = runtime.index('static const OSMetaClass *storageParent;', start)
    runtime = runtime[:start] + runtime[end:]
    runtime = runtime[:runtime.index('    // The UFS log area exists from here on')] + '}\n'
    runtime = runtime.replace('"SourceStorage: UFS ', '"SourceStorage: Yoga USB ')
    # Keep the optional notification metaclass separate from mandatory storage.
    runtime = '''extern "C" void yoga_events_init(void) __asm__("__GLOBAL__sub_I_YogaKeyEvents.cpp");
extern "C" void yoga_watchdog_init(void) __asm__("__GLOBAL__sub_I_YogaWatchdog.cpp");
''' + runtime
    runtime = replace(runtime, '    start_data_disk(provider);', r'''    start_data_disk(provider);
    bool events = false;
    const OSSymbol *aks = OSSymbol::withCString("AppleKeyStore");
    if (aks && !OSMetaClass::getMetaClassWithName(aks)) {
        void *optional = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (optional) {
            yoga_events_init();
            events = OSMetaClass::postModLoad(optional) == kOSReturnSuccess;
        }
    }
    if (aks) aks->release();
    bool watchdog = false;
    const OSSymbol *wd = OSSymbol::withCString("IOWatchdog");
    if (wd && !OSMetaClass::getMetaClassWithName(wd)) {
        void *optional = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (optional) {
            yoga_watchdog_init();
            watchdog = OSMetaClass::postModLoad(optional) == kOSReturnSuccess;
        }
    }
    if (wd) wd->release();
    yoga_start_services(provider, events, watchdog);''')
    # The base class is registered once, here or for the internal drive's class. In the emulator nothing else needs it.
    runtime = replace(runtime, '    source_storage_base_init();', '    storageBase = true;\n    source_storage_base_init();')
    runtime += r'''
extern "C" bool a14_storage_class(void (*init)(void));
extern "C" __attribute__((noinline, cold, minsize)) bool a14_storage_class(void (*init)(void))
{
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
    const OSSymbol *name = loaded == kOSReturnSuccess && !storageParent ? OSSymbol::withCString("IOBlockStorageDevice") : nullptr;
    if (name) { storageParent = OSMetaClass::getMetaClassWithName(name); name->release(); }
    if (!storageParent || storageParent->getClassSize() != sizeof(IOBlockStorageDevice)) return false;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return false;
    if (!storageBase) source_storage_base_init();
    storageBase = true;
    init();
    return OSMetaClass::postModLoad(handle) == kOSReturnSuccess;
}
'''
    runtime = replace(runtime, 'static const OSMetaClass *storageParent;',
                      'extern "C" void yoga_start_services(IOService *, bool, bool);\nstatic const OSMetaClass *storageParent;\nstatic bool storageBase;')
    (OUTPUT / 'SourceStorage.cpp').write_text(runtime)

    policy = (REFERENCE / 'package/SourceRootPolicies.cpp').read_text()
    # This profile's 17 GiB of APFS windows require slightly over 128 MiB of
    # signed hashes. The signature, key, UUID and block checks are unchanged.
    policy = replace(policy, '128ULL * 1024 * 1024', f'{POLICY_LIMIT}ULL')
    (OUTPUT / 'SourceRootPolicies.cpp').write_text(policy)


def main():
    adapt_transport()
    ram = (TREE / 'drivers/RamBlock/NativeRamBlock.cpp').read_text()
    (OUTPUT / 'NativeRamBlock.cpp').write_text(adapt_ram_block(ram))
    adapt_runtime()
    reference_builder = TREE / 'scripts/build-sheng-source-storage.py'
    script = reference_builder.read_text()
    script = replace(script, "    boot_log_defaults = out / 'BootLogDefaults.c'\n"
                             "    boot_log_defaults.write_text(weak_defaults(device_source('BootLog.c')))\n", '')
    first = script.index('    sources = [base,')
    last = script.index('    if args.check_inputs:', first)
    script = script[:first] + '''    yoga = device / 'package/yoga-usb'
    cdc = device / 'package/yoga-cdc'
    nvme = device / 'package/a14-nvme'
    adapted = tree / 'build/yoga-usb-sources'
    reference = Path(os.environ['YOGA_STORAGE_REFERENCE']) / 'package'
    includes += ['-I', str(adapted), '-I', str(yoga), '-I', str(ROOT / 'drivers/RamBlock')]
    sources = [base, adapted / 'NativeUfs.cpp', adapted / 'NativeRamBlock.cpp',
               adapted / 'SourceStorage.cpp', adapted / 'SourceRootPolicies.cpp',
               reference / 'SourceRootBinding.cpp', yoga / 'YogaUsbTransport.cpp', yoga / 'YogaBootLog.cpp', yoga / 'YogaKeyEvents.cpp', yoga / 'YogaWatchdog.cpp', yoga / 'A14SystemVolume.cpp',
               nvme / 'A14Nvme.cpp',
               cdc / 'YogaUsbConsole.cpp', cdc / 'qcom-dwc3.c',
               yoga / 'xhci.c', yoga / 'usb_msc.c', ROOT / 'kits/VerifiedRoot/src/verified_root.c',
               ROOT / 'kits/VerifiedRoot/adapters/xnu_crypto.c', anchor]
    latency = None
''' + script[last:]
    script = replace(script, "'NativeRamBlock.cpp'):", "'NativeRamBlock.cpp', 'YogaKeyEvents.cpp', 'YogaWatchdog.cpp', 'A14SystemVolume.cpp', 'A14Nvme.cpp'):")
    script = replace(script, '        if source == base:\n',
                     "        if source in (base, adapted / 'NativeUfs.cpp'):\n")
    # The kernel's __TEXT has no room left for messages (kits/XnuPrelink), so those of the USB transport go where the Wi-Fi module's are,
    # and so do NativeUfs's tables (150 KB).
    script = replace(script, '        target.check_object(output.read_bytes(), source.name)\n',
                     '        target.check_object(output.read_bytes(), source.name)\n'
                     f"        if source.parent in (yoga, nvme) or source.name == 'NativeUfs.cpp':\n            __import__('runpy').run_path({str(DEVICE / 'scripts/build-a14-wifi.py')!r})"
                     "['constants_to_data'](output)\n")
    script = replace(script, "    (out / 'root-policies.bin').write_bytes(bundle)",
                     f"    if len(bundle) > {POLICY_LIMIT}:\n"
                     "        parser.error('Signed bundle exceeds the Yoga handoff limit')\n"
                     "    (out / 'root-policies.bin').write_bytes(bundle)")
    sys.argv = [str(reference_builder), '--device', str(DEVICE), '--policy-dir', os.environ['YOGA_ROOT_POLICIES']]
    exec(compile(script, str(reference_builder), 'exec'),
         {'__name__': '__main__', '__file__': str(reference_builder)})


if __name__ == '__main__':
    main()
