// SPDX-License-Identifier: BSD-2-Clause-Patent
// Emulator check, off unless a14-swap-test=1: present pictures through a real
// IOMobileFramebufferUserClient, with the calls WindowServer makes (selector 4
// swap_start, 5 swap_submit, 6 swap_wait). QEMU has no root volume or GPU, so
// this is the only way to run the display path before a boot on the laptop.
// Boot with native-source-storage=0 as well; see docs/linux-build.md.
#pragma once
#include "YogaDataStore.h"

extern "C" void yoga_memory_report(bool zones);
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void yoga_events_init(void) __asm__("__GLOBAL__sub_I_YogaKeyEvents.cpp");
extern "C" IOService *yoga_keyevents_allocate(void);

namespace {
// 3 GiB of the RAM disk's pages. They used to come from the kernel's zones, which panic at about 2 GiB.
void yoga_pool_test() {
    struct Page { Page *last; uint64_t index; };
    YogaPagePool pool;
    Page *list = nullptr;
    uint64_t got = 0, bad = 0;
    yoga_memory_report(true);
    for (; got < 3ULL << 18; ++got) {
        auto *page = static_cast<Page *>(pool.allocate());
        if (!page) break;
        *page = {list, got};
        list = page;
    }
    const uint64_t most = pool.runs;
    yoga_memory_report(true);
    for (uint64_t left = got; list; ) {
        Page *last = list->last;
        bad += list->index != --left;
        pool.release(list);
        list = last;
    }
    pool.trim();
    IOLog("Yoga pool test: pages=%llu bad=%llu runs=%llu/%llu\n", got, bad, most, pool.runs);
    yoga_memory_report(false);
}

// The store of the Data disk with this kernel's locks, memory and descriptors. The drive is in memory
// (yogaStoreOpen). Two starts: what the first one saved is what the second one finds.
void yoga_store_test() {
    struct Seed {
        uint64_t bytes = 64ULL << 30;
        const uint8_t *find(uint64_t) const { return nullptr; }
    } seed;
    constexpr uint32_t requests = 1500, bytes = 65536, words = bytes / 8;
    const uint8_t hash[32] = {1, 4};
    auto *buffer = IOBufferMemoryDescriptor::withCapacity(bytes, kIODirectionInOut);
    auto *store = static_cast<YogaDataStore *>(IOMallocZero(sizeof(YogaDataStore)));
    if (!buffer || !store) return;
    auto *data = static_cast<uint64_t *>(buffer->getBytesNoCopy());
    auto where = [](uint32_t i) { return (i * 7919ULL % 16000) * 4 * 1024 * 1024 + (i % 32) * 131072 + 4096; };
    uint64_t bad = 0, saves = 0, slowest = 0;
    bool full = false;
    for (unsigned start = 0; start < 2; ++start) {
        *store = YogaDataStore();
        if (store->open(seed, hash) != YogaDataStore::State::Ready) { ++bad; break; }
        if (start) bad += !store->generation;
        for (uint32_t i = 0; i < requests; ++i) {
            if (!start) {
                for (uint32_t w = 0; w < words; ++w) data[w] = uint64_t(i) << 32 | w | 1;
                bad += store->transfer(seed, buffer, true, where(i), bytes, full) != bytes;
                if (i % 3 == 0) {       // again, shorter and elsewhere in the same pages
                    bad += store->transfer(seed, buffer, true, where(i) + 512, 1024, full) != 1024;
                }
                if (i % 500 == 499) bad += !store->commit();
                continue;
            }
            memset(data, 0xee, bytes);
            bad += store->transfer(seed, buffer, false, where(i), bytes, full) != bytes;
            for (uint32_t w = 0; w < words; ++w) {
                const uint32_t from = i % 3 == 0 && w >= 64 && w < 192 ? w - 64 : w;
                bad += data[w] != (uint64_t(i) << 32 | from | 1);
            }
        }
        if (start) {
            // Every request was in a leaf of its own. Those and the roots stay.
            store->discard(0, seed.bytes);
            bad += !store->commit() || store->freeBlocks + 3 + requests + store->rootCount != store->blocks;
        }
        saves += store->commits;
        slowest = store->longestCommit > slowest ? store->longestCommit : slowest;
        store->release();
    }
    IOFree(store, sizeof(YogaDataStore));
    buffer->release();
    IOLog("Yoga store test: %u requests, %llu saves, longest %llu us, bad=%llu full=%u %s\n", requests, saves, slowest, bad,
          (unsigned)full, bad || full || saves != 4 ? "FAIL" : "PASS");
}

// IOMFBSwapRec of 26C5035r as IOMobileFramebufferLegacy::swap_submit reads it.
struct __attribute__((packed)) YogaSwapRecord {
    uint8_t times[0xd8];
    uint32_t id;           // 0x0d8
    uint32_t surface[4];   // 0x0dc
    uint32_t source[4][4]; // 0x0ec x, y, width, height
    uint32_t unknown[8];   // 0x12c
    uint32_t target[4][4]; // 0x14c
    uint32_t enabled;      // 0x18c
    uint32_t completed;    // 0x190
    uint8_t rest[0x830 - 0x194];
};
static_assert(__builtin_offsetof(YogaSwapRecord, enabled) == 0x18c, "swap record layout");
static_assert(sizeof(YogaSwapRecord) == 0x830, "swap record size");

bool put(OSDictionary *dict, const char *key, uint64_t value) {
    OSNumber *number = OSNumber::withNumber(value, 64);
    const bool ok = number && dict->setObject(key, number);
    if (number) number->release();
    return ok;
}

// A plain 'BGRA' surface, or the 'b3a8' one that WindowServer allocates. Both hold BGRA8, in the first plane (build-yoga-display.py).
OSObject *yoga_test_surface(IOService *root, uint32_t w, uint32_t h, bool plain) {
    const uint64_t color = uint64_t(w) * 4 * h, alpha = uint64_t(w) * h;
    OSDictionary *dict = OSDictionary::withCapacity(8), *plane0 = OSDictionary::withCapacity(8),
                 *plane1 = OSDictionary::withCapacity(8);
    OSArray *planes = OSArray::withCapacity(2);
    OSObject *surface = nullptr;
    if (plain) {
        if (dict && put(dict, "IOSurfaceWidth", w) && put(dict, "IOSurfaceHeight", h) &&
            put(dict, "IOSurfaceBytesPerElement", 4) && put(dict, "IOSurfaceBytesPerRow", uint64_t(w) * 4) &&
            put(dict, "IOSurfacePixelFormat", 0x42475241) && put(dict, "IOSurfaceAllocSize", (color + 16383) & ~16383ULL))
            surface = native_legacy_surface_create(root, kernel_task, dict);
    } else if (dict && plane0 && plane1 && planes &&
        put(plane0, "IOSurfacePlaneWidth", w) && put(plane0, "IOSurfacePlaneHeight", h) &&
        put(plane0, "IOSurfacePlaneBytesPerRow", uint64_t(w) * 4) &&
        put(plane0, "IOSurfacePlaneBytesPerElement", 4) &&
        put(plane0, "IOSurfacePlaneOffset", 0) && put(plane0, "IOSurfacePlaneSize", color) &&
        put(plane1, "IOSurfacePlaneWidth", w) && put(plane1, "IOSurfacePlaneHeight", h) &&
        put(plane1, "IOSurfacePlaneBytesPerRow", w) &&
        put(plane1, "IOSurfacePlaneBytesPerElement", 1) &&
        put(plane1, "IOSurfacePlaneOffset", color) && put(plane1, "IOSurfacePlaneSize", alpha) &&
        planes->setObject(plane0) && planes->setObject(plane1) &&
        put(dict, "IOSurfaceWidth", w) && put(dict, "IOSurfaceHeight", h) &&
        put(dict, "IOSurfacePixelFormat", 0x62336138) &&
        put(dict, "IOSurfaceAllocSize", (color + alpha + 16383) & ~16383ULL) &&
        dict->setObject("IOSurfacePlaneInfo", planes))
        surface = native_legacy_surface_create(root, kernel_task, dict); // lookup checks the owner
    if (planes) planes->release();
    if (plane1) plane1->release();
    if (plane0) plane0->release();
    if (dict) dict->release();
    if (surface && native_legacy_surface_allocate(surface)) {
        surface->release();
        surface = nullptr;
    }
    return surface;
}

// The key store's answer to loginwindow about the password delay (selector 31), as IOKit passes it when the caller's room is more than 4096
// bytes: a descriptor of pages that nobody has wired. a14-usb-47 wrote to it as it was, and that panics. The key store starts with the
// Data disk, which this test does not have, so it gets one of its own.
void yoga_key_test() {
    constexpr uint32_t room = 16384;
    const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
    bool known = name && OSMetaClass::getMetaClassWithName(name);
    if (name && !known)
        if (void *classes = OSMetaClass::preModLoad(g_kernel_kmod_info.name)) {
            yoga_events_init();
            known = OSMetaClass::postModLoad(classes) == kOSReturnSuccess;
        }
    if (name) name->release();
    IOService *store = known ? yoga_keyevents_allocate() : nullptr;
    if (store && (!store->init(static_cast<OSDictionary *>(nullptr)) || !store->attach(started) || !store->start(started))) OSSafeReleaseNULL(store);
    IOUserClient *client = nullptr;
    auto *bytes = static_cast<uint8_t *>(IOMallocZeroData(room));
    auto *out = bytes ? IOMemoryDescriptor::withAddressRange(mach_vm_address_t(bytes), room, kIODirectionIn, kernel_task) : nullptr;
    IOReturn hello = kIOReturnNotFound, rc = kIOReturnNotFound;
    if (store && out && store->newUserClient(kernel_task, kernel_task, 0, nullptr, &client) == kIOReturnSuccess && client) {
        IOExternalMethodArguments first = {}, ask = {};
        hello = client->externalMethod(0, &first, nullptr, nullptr, nullptr);
        const uint64_t keys = 0;        // the system's
        ask.selector = 31;
        ask.scalarInput = &keys;
        ask.scalarInputCount = 1;
        ask.structureOutputDescriptor = out;
        ask.structureOutputDescriptorSize = room;
        rc = client->externalMethod(31, &ask, nullptr, nullptr, nullptr);
        // One pair in a set: "gp" and 0.
        static const uint8_t right[] = {0x31, 9, 0x30, 7, 0x0c, 2, 'g', 'p', 2, 1, 0};
        if (ask.structureOutputDescriptorSize != sizeof(right) || memcmp(bytes, right, sizeof(right))) rc = kIOReturnBadMedia;
        client->clientClose();
    }
    IOLog("Yoga key test: store=%u hello=%x answer=%x %s\n", unsigned(store != nullptr), unsigned(hello), unsigned(rc), rc ? "FAIL" : "PASS");
    OSSafeReleaseNULL(client);
    OSSafeReleaseNULL(out);
    if (bytes) IOFreeData(bytes, room);
    OSSafeReleaseNULL(store);
}

struct YogaColor { uint32_t r, g, b; };

// The test picture, 10 bits a colour, of which the upper 8 are drawn: eight bars, moved by `step` bars, over a ramp that runs
// differently in each colour, so that a wrong format or two swapped colours show. tests/yoga-picture.py knows the same picture.
YogaColor yoga_test_color(uint32_t x, uint32_t y, uint32_t w, uint32_t h, unsigned step) {
    const unsigned bar = (x * 8 / w + step) & 7;
    if (y < h * 3 / 4) return {bar & 1 ? 1023u : 0u, bar & 2 ? 1023u : 0u, bar & 4 ? 1023u : 0u};
    const uint32_t level = 1023 * x / (w - 1);
    return {level, 1023 - level, level * 3 & 1023};
}

bool yoga_test_paint(OSObject *surface, uint32_t w, uint32_t h, unsigned step) {
    IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere) : nullptr;
    if (!map) return false;
    auto *out = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    const bool ok = map->getLength() >= uint64_t(w) * 4 * h;
    for (uint32_t y = 0; ok && y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const YogaColor c = yoga_test_color(x, y, w, h, step);
            out[y * w + x] = 0xff000000u | (c.r >> 2) << 16 | (c.g >> 2) << 8 | c.b >> 2;
        }
    map->release();
    return ok;
}

bool yoga_test_near(uint32_t is, uint32_t want) { return is <= want + 2 && want <= is + 2; }

// How many pixels of the panel are not what the picture asks for. The panel takes 8 bits a colour, blue in the lowest byte.
// The picture may be moved by a few pixels (A14Shift.h). A stretched picture, which fills `to`, is the same picture but for the pixels that mix two bars; those are left out.
uint32_t yoga_test_wrong(uint32_t w, uint32_t h, unsigned step, const a14::Rect *to = nullptr) {
    IODeviceMemory *memory = IODeviceMemory::withRange(panel.v_baseAddr, uint64_t(panel.v_rowBytes) * h);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapWriteCombineCache) : nullptr;
    if (memory) memory->release();
    if (!map) return ~0u;
    uint32_t wrong = 0;
    for (uint32_t line = 0; line < h; ++line) {
        const auto *pixels = reinterpret_cast<const volatile uint8_t *>(map->getVirtualAddress()) + uint64_t(panel.v_rowBytes) * line;
        const uint32_t y = a14::Shift::source(line, presenter.shift.y, h);
        for (uint32_t column = 0; column < w; ++column) {
            const auto *p = pixels + 4 * column;
            const uint32_t x = a14::Shift::source(column, presenter.shift.x, w);
            if (to) {
                const uint8_t is[3] = {p[2], p[1], p[0]};
                if (x < to->x || y < to->y || x >= to->x + to->width || y >= to->y + to->height) { wrong += is[0] || is[1] || is[2]; continue; }
                const uint32_t px = x - to->x, py = y - to->y;
                if (px < 4 || py < 4 || px + 4 >= to->width || py + 4 >= to->height) continue;
                if (py - 4 < to->height * 3 / 4 && py + 4 >= to->height * 3 / 4) continue;   // where the bars meet the ramp
                const YogaColor a = yoga_test_color(px - 4, py - 4, to->width, to->height, step), b = yoga_test_color(px, py, to->width, to->height, step),
                                c = yoga_test_color(px + 4, py + 4, to->width, to->height, step);
                auto far = [](uint32_t p, uint32_t q) { return p > q ? p - q > 100 : q - p > 100; };
                if (far(a.r, c.r) || far(a.g, c.g) || far(a.b, c.b)) continue;
                wrong += !yoga_test_near(is[0], b.r / 4) || !yoga_test_near(is[1], b.g / 4) || !yoga_test_near(is[2], b.b / 4);
                continue;
            }
            const YogaColor c = yoga_test_color(x, y, w, h, step);
            wrong += p[0] != c.b / 4 || p[1] != c.g / 4 || p[2] != c.r / 4;
        }
    }
    map->release();
    return wrong;
}

IOReturn yoga_test_call(IOUserClient2022 *client, uint32_t selector, const uint64_t *in, uint32_t inCount,
                        uint64_t *out, uint32_t outCount, const void *data, uint32_t bytes) {
    IOExternalMethodArguments args = {};
    args.version = kIOExternalMethodArgumentsCurrentVersion;
    args.selector = selector;
    args.scalarInput = in;
    args.scalarInputCount = inCount;
    args.scalarOutput = out;
    args.scalarOutputCount = outCount;
    args.structureInput = data;
    args.structureInputSize = bytes;
    return client->externalMethod(selector, reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&args));
}

// Presents one picture, with `from` of the surface on `to` of the panel.
bool yoga_test_present(IOUserClient2022 *client, YogaSwapRecord *record, OSObject *surface, const a14::Rect &from, const a14::Rect &to) {
    uint64_t id[4] = {};
    const IOReturn begin = yoga_test_call(client, 4, nullptr, 0, id, 1, nullptr, 0);
    bzero(record, sizeof(*record));
    record->id = (uint32_t)id[0];
    memcpy(&record->surface[0], reinterpret_cast<const uint8_t *>(surface) + 0x10, 4); // IOSurface::getSurfaceID
    memcpy(record->source[0], &from, sizeof(from));
    memcpy(record->target[0], &to, sizeof(to));
    record->enabled = 1;
    const uint32_t surfaceID = record->surface[0];
    const IOReturn submit = yoga_test_call(client, 5, nullptr, 0, nullptr, 0, record, sizeof(*record));
    // ms: QEMU takes 2 s to fit a large picture. Much longer than the sleep test's sleep: the family makes a swap's deadline with
    // clock_interval_to_deadline and compares it with mach_continuous_time, which is ahead by all the time asleep, so after 5 s of sleep and
    // with 5 s here the picture in hand was dropped each time that timer fired.
    const uint64_t wait[3] = {id[0], 1, 60000};
    const IOReturn done = yoga_test_call(client, 6, wait, 3, nullptr, 0, nullptr, 0);
    IOSleep(300);
    IOLog("Yoga swap test: begin=%x id=%llu surface=%u submit=%x wait=%x\n", (unsigned)begin, id[0], surfaceID, (unsigned)submit, (unsigned)done);
    return !begin && !submit && !done;
}

// A program that locks a surface goes through A14SurfaceLock.h first. This makes a surface as a program does and locks it by its number, and
// then one that does not exist. It runs last: its client ends a while after clientClose, and a surface that the kernel makes in between
// is refused by the display.
void yoga_lock_test(IOService *root) {
    static const char wanted[] = "<dict><key>IOSurfaceWidth</key><integer size=\"32\">64</integer><key>IOSurfaceHeight</key>"
        "<integer size=\"32\">64</integer><key>IOSurfaceBytesPerElement</key><integer size=\"32\">4</integer></dict>";
    constexpr uint32_t kResult = 0xc68;     // IOSurfaceLockResult: the address first, the number at 0x18
    IOUserClient *any = nullptr;
    IOReturn rc = root->newUserClient(kernel_task, kernel_task, 0, &any);
    auto *client = OSDynamicCast(IOUserClient2022, any);
    auto *result = static_cast<uint8_t *>(IOMallocZeroData(kResult));
    if (!client || !result) { IOLog("A14 surface lock test: no client %x\n", (unsigned)rc); return; }
    const uint64_t flags[1] = {0};
    IOExternalMethodArguments args = {};
    args.version = kIOExternalMethodArgumentsCurrentVersion;
    args.scalarInput = flags;
    args.scalarInputCount = 1;
    args.structureInput = wanted;
    args.structureInputSize = sizeof(wanted);
    args.structureOutput = result;
    args.structureOutputSize = kResult;
    rc = client->externalMethod(0, reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&args));
    uint64_t at = 0;
    uint32_t id = 0;
    memcpy(&at, result, sizeof at);
    memcpy(&id, result + 0x18, sizeof id);
    const uint32_t found = surfaceLocks.found, unknown = surfaceLocks.unknown;
    uint64_t page = 0, real = 0;
    if (!rc && at && id) {
        memset(reinterpret_cast<void *>(at), 0x5a, 64);
        page = A14SurfaceLocks::page(client, id);
        real = uint64_t(pmap_find_phys(get_task_pmap(kernel_task), at)) << PAGE_SHIFT;
        a14_surface_lock(client, id, 1);
        a14_surface_lock(client, id + 1000, 1);
    }
    const bool good = page && page == real && surfaceLocks.found == found + 1 && surfaceLocks.unknown == unknown + 1;
    IOLog("A14 surface lock test: create=%x number=%u page %s, found=%u unknown=%u %s\n", (unsigned)rc, id, page && page == real ? "right" : "wrong",
          surfaceLocks.found - found, surfaceLocks.unknown - unknown, good ? "PASS" : "FAIL");
    IOFreeData(result, kResult);
    client->clientClose();
    client->release();
}

void yoga_swap_test(void *, wait_result_t) {
    IOSleep(4000);
    yoga_key_test();
    yoga_display_report();
    IOUserClient *any = nullptr;
    IOReturn rc = started->newUserClient(kernel_task, kernel_task, 0, &any);
    auto *client = OSDynamicCast(IOUserClient2022, any);
    IOLog("Yoga swap test: client=%x %s\n", (unsigned)rc, any ? any->getMetaClass()->getClassName() : "none");
    OSDictionary *match = IOService::serviceMatching("IOSurfaceRoot");
    IOService *root = match ? IOService::waitForMatchingService(match, 1000000000ULL) : nullptr;
    if (match) match->release();
    const uint32_t w = (uint32_t)panel.v_width, h = (uint32_t)panel.v_height;
    // Two as WindowServer makes them, then a plain one.
    OSObject *surfaces[3] = {};
    for (unsigned i = 0; root && i < 3; ++i) surfaces[i] = yoga_test_surface(root, w, h, i == 2);
    auto *record = static_cast<YogaSwapRecord *>(IOMallocZeroData(sizeof(YogaSwapRecord)));
    if (!client || !surfaces[0] || !surfaces[1] || !surfaces[2] || !record) {
        IOLog("Yoga swap test: setup failed, surfaces %p %p %p\n", surfaces[0], surfaces[1], surfaces[2]);
        return;
    }
    uint32_t failures = 0, pictures = 0;
    // Scaled display modes first: smaller (with a row that is no multiple of 64 bytes), larger, one with black at the sides, and two that
    // macOS puts below the camera housing it believes in, which have to fill the panel all the same.
    const a14::Rect whole = {0, 0, w, h}, narrow = {w / 8, 0, w * 3 / 4, h};
    const struct { uint32_t w, h; a14::Rect asked, to; } sizes[] = {
        {w * 2 / 3 + 1, h * 2 / 3 + 1, whole, whole}, {w * 3 / 2, h * 3 / 2, whole, whole}, {w / 2, h * 2 / 3, narrow, narrow},
        {w * 3 / 4, h * 3 / 4, {w / 48, h / 24, w * 23 / 24, h - h / 24}, whole},
        {w * 15 / 16, h * 15 / 16, {w / 32, h / 16, w * 15 / 16, h * 15 / 16}, whole}};
    for (const auto &size : sizes) {
        OSObject *surface = yoga_test_surface(root, size.w, size.h, false);
        const bool painted = surface && yoga_test_paint(surface, size.w, size.h, pictures);
        const bool shown = painted && yoga_test_present(client, record, surface, {0, 0, size.w, size.h}, size.asked);
        const uint32_t wrong = yoga_test_wrong(w, h, pictures++, &size.to);
        failures += !shown || wrong;
        IOLog("Yoga swap test: scaled %ux%u painted=%u shown=%u wrong pixels=%u of %u\n", size.w, size.h, painted, shown, wrong, w * h);
        if (surface) surface->release();
    }
    for (unsigned i = 0; i < 6; ++i, ++pictures) {
        const bool painted = yoga_test_paint(surfaces[i % 3], w, h, i);
        const bool shown = yoga_test_present(client, record, surfaces[i % 3], {0, 0, w, h}, {0, 0, w, h});
        const uint32_t wrong = yoga_test_wrong(w, h, i);
        failures += !painted || !shown || wrong;
        IOLog("Yoga swap test: %u painted=%u shown=%u wrong pixels=%u of %u\n", i, painted, shown, wrong, w * h);
    }
    IOLog("Yoga swap test: moved %u times, now by %d,%d\n", presenter.shift.moves, presenter.shift.x, presenter.shift.y);
    IOLog("Yoga swap test: pictures %s\n", failures || sample(presenter.shown) != pictures ? "FAIL" : "PASS");
    yoga_display_report();
    // The helpers that read the display before WindowServer open and close it the same way.
    rc = client->clientClose();
    IOSleep(500);
    IOLog("Yoga swap test: close=%x\n", (unsigned)rc);
    yoga_display_report();
    IOFreeData(record, sizeof(*record));
    yoga_pool_test();
    yoga_store_test();
    if (root) yoga_lock_test(root);
}
}

// The same for the second screen (package/a14-hdmi, a14-hdmi=2), whose pixels are in ordinary memory.
extern "C" __attribute__((noinline, cold, minsize)) void a14_hdmi_test(IOService *display, uint32_t w, uint32_t h, uint32_t shownW, uint32_t shownH,
                                                                                 const uint8_t *(*front)(void)) {
    IOUserClient *any = nullptr;
    const IOReturn rc = display->newUserClient(kernel_task, kernel_task, 0, &any);
    auto *client = OSDynamicCast(IOUserClient2022, any);
    OSDictionary *match = IOService::serviceMatching("IOSurfaceRoot");
    IOService *root = match ? IOService::waitForMatchingService(match, 1000000000ULL) : nullptr;
    if (match) match->release();
    auto *record = static_cast<YogaSwapRecord *>(IOMallocZeroData(sizeof(YogaSwapRecord)));
    if (!client || !root || !record) { IOLog("A14 HDMI test: client=%x FAIL\n", (unsigned)rc); return; }
    unsigned failures = 0;
    const bool same = w == shownW && h == shownH;        // or a smaller mode stands in for the one that macOS draws for
    for (unsigned i = 0; same && i < 4; ++i) {
        OSObject *surface = yoga_test_surface(root, w, h, i & 1);
        const bool painted = surface && yoga_test_paint(surface, w, h, i);
        const bool shown = painted && yoga_test_present(client, record, surface, {0, 0, w, h}, {0, 0, w, h});
        const uint8_t *pixels = front();
        const uint32_t stride = (w * 4 + 255) & ~255u;
        uint32_t wrong = pixels ? 0 : w * h;
        for (uint32_t y = 0; pixels && y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                const YogaColor c = yoga_test_color(x, y, w, h, i);
                const uint8_t *p = pixels + uint64_t(y) * stride + 4 * x;
                wrong += p[0] != c.b / 4 || p[1] != c.g / 4 || p[2] != c.r / 4;
            }
        failures += !shown || wrong;
        IOLog("A14 HDMI test: %u painted=%u shown=%u wrong pixels=%u of %u\n", i, painted, shown, wrong, w * h);
        if (surface) surface->release();
    }
    // What a smaller and a larger size in Settings makes macOS send: the whole picture on the whole screen. Checked in the middle of
    // each bar at three heights, the last one in the ramp.
    const struct { uint32_t w, h; } sizes[] = {{w * 3 / 4, h * 3 / 4}, {w * 3 / 2, h * 3 / 2}};
    for (auto size : sizes) {
        if (!same) size = {w, h};
        OSObject *surface = yoga_test_surface(root, size.w, size.h, false);
        const bool painted = surface && yoga_test_paint(surface, size.w, size.h, 1);
        const bool shown = painted && yoga_test_present(client, record, surface, {0, 0, size.w, size.h}, {0, 0, w, h});
        const uint8_t *pixels = shown ? front() : nullptr;
        uint32_t wrong = pixels ? 0 : ~0u;
        for (uint32_t i = 0; pixels && i < 24; ++i) {
            const uint32_t x = (2 * (i % 8) + 1) * shownW / 16, y = shownH * (i / 8 * 3 + 1) / 8;
            const YogaColor c = yoga_test_color(x, y, shownW, shownH, 1);
            const uint8_t *p = pixels + uint64_t(y) * ((shownW * 4 + 255) & ~255u) + 4 * x;
            wrong += !yoga_test_near(p[0], c.b / 4) || !yoga_test_near(p[1], c.g / 4) || !yoga_test_near(p[2], c.r / 4);
        }
        failures += wrong != 0;
        IOLog("A14 HDMI test: scaled %ux%u painted=%u shown=%u wrong pixels=%u\n", size.w, size.h, painted, shown, wrong);
        if (surface) surface->release();
    }
    IOLog("A14 HDMI test: %s\n", failures ? "FAIL" : "PASS");
    IOFreeData(record, sizeof(*record));
}
