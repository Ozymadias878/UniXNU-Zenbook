// SPDX-License-Identifier: MIT
// Host-only test. The wrapper substitutes a clock and masks the ARM-only IRQ hook.
#include "yoga-worker-mock.h"
#include <initializer_list>
#include "transport.cpp"
extern "C" unsigned yoga_paced_opens(void) { return 23; }
extern "C" void *yoga_ram_run_allocate(unsigned long) { abort(); }
extern "C" void yoga_ram_run_free(void *, unsigned long) { abort(); }
uint32_t crc32(uint32_t, const void *, size_t) { abort(); }
#include "bootlog.cpp"

static unsigned displayReports, powerReports, memoryReports, pulses, restarts;
static uint64_t written;
extern "C" {
void yoga_display_report() { ++displayReports; }
void yoga_gpu_power_report() { ++powerReports; }
void yoga_gpu_cx_probe() { assert(progress == ((2ULL << 8) | 21)); ++pulses; }
void yoga_memory_report(bool) { ++memoryReports; }
volatile uint64_t native_data_io_reads, native_data_io_writes, native_ram_block_failures;
volatile uint64_t native_data_io_write_bytes, native_ram_block_resident_bytes;
volatile uint64_t yoga_data_discarded_bytes, yoga_data_runs;
volatile uint64_t ml_cpu_up_processors = 4095;
volatile uint32_t armcpu_core_timer[8], armcpu_core_sgi[8], armcpu_cpu_init_completed;
}
static uint8_t media[kFileBlocks * 4096], dma[kChunkBytes];
static unsigned ticks, syncs, sampled;
static bool fail;
void unlockDMA() { releaseBus(); }
// The sound start: a firmware file of 100 KB at sector 800, on a drive that goes away for a while.
constexpr uint32_t kSoundSector = 800, kSoundTree = 5000, kSoundProgram = 90000;
static bool sound, soundWhole, away;
static uint64_t awayUntil;
static int soundResult;
static unsigned stops;
bool PE_parse_boot_argn(const char *name, void *value, unsigned) {
    if (!sound || strcmp(name, "a14-adsp-lba")) return false;
    *static_cast<uint64_t *>(value) = kSoundSector;
    return true;
}
void xhci_stop(xhci *) { ++stops; }
int a14_adsp_start(const uint8_t *file, uint32_t bytes, bool (*leave)(void *), void *context) {
    soundWhole = bytes == 4096 + 8192 + 90112 && !memcmp(file, media + kSoundSector * 512, bytes);
    if (!soundResult) return 0;
    if (!leave(context)) return 0;
    assert(stops == 1 && storage.lost && media[kSoundSector * 512 + a14::AdspFiles::kMarkAt] == 1);
    away = true;
    return soundResult;
}
bool PE_parse_boot_arg_str(const char *, char *, unsigned) { return false; }
int kernel_thread_start(void (*)(void *, int), void *, void **) { return 1; }
void thread_deallocate(void *) { abort(); }
int yoga_usb_msc_start(yoga_usb_msc *, uintptr_t, uint8_t *, uint64_t, uint64_t) { return 1; }
int yoga_usb_msc_read(yoga_usb_msc *m, uint32_t lba, uint32_t sectors) {
    assert(sound && lba >= kSoundSector && sectors <= 128 && lba + sectors <= sizeof(media) / 512);
    clockUs += 1000;
    if (away && clockUs >= awayUntil) away = false;
    if (away) { ++m->restarts; m->lost = 1; return -1; }
    if (m->lost) { ++m->restarts; m->lost = 0; }
    memcpy(dma, media + lba * 512, sectors * 512);
    return 0;
}
int yoga_usb_msc_use(yoga_usb_msc *, uint8_t *, uint64_t, void (*)(const uint8_t *, uint32_t)) { return -1; }
int yoga_usb_msc_write(yoga_usb_msc *, uint32_t lba, uint32_t sectors) {
    assert((busy || sound) && lba >= 8 && sectors <= 128 && lba + sectors <= sizeof(media) / 512);
    if (fail) return 1;
    memcpy(media + lba * 512, dma, sectors * 512);
    written += sectors * 512;
    return 0;
}
int yoga_usb_msc_restart(yoga_usb_msc *m) {
    assert(busy && panicking && m->timeout_us == 3000000);
    ++restarts;
    return 0;
}
int yoga_usb_msc_sync(yoga_usb_msc *) { ++syncs; return 0; }

struct Finished {};
void IOSleep(unsigned ms) {
    if (sound) { clockUs += ms * 1000; return; }
    if (ms != 2000) {
        ++sampled;
        assert(ms == (sampled < 46 ? 4000u : 20000u));
        assert(progress == (uint64_t(sampled) << 8));
        if (sampled == 46) assert(collecting && maps == 3 && reads == 46 * 22);
        if (sampled == 61) throw Finished{};
        return;
    }
    assert(ms == 2000 && !busy);
    if (ticks == 90) {
        // Simulate a sampler stuck inside the first slow CPU0 print.
        yogaSampleProgress(46, 11);
        yoga_critical_stage(173, 1);
        assert(queued == 91 && syncs == 182);
    }
    if (ticks == 94) {
        assert(queued == 95 && syncs == 190);
        yoga_critical_stage(173, 2);
    }
    if (ticks == 112) yoga_critical_stage(173, 3);
    if (++ticks == 241) throw Finished{};
    yoga_bootlog_putc('x');
}

int main(int argc, char **argv) {
    assert(argc == 2);
    storage.buffer = dma;
    // The sound start gets the whole file, marks it while the drive is away, and leaves the drive's patience as it was.
    uint8_t *firmware = media + kSoundSector * 512;
    for (unsigned i = 4096; i < 4096 + 8192 + 90112; ++i) firmware[i] = uint8_t(i * 7 + (i >> 8));
    assert(startSound() && !stops);                             // not asked for
    sound = true;
    storage.sectors = sizeof(media) / 512;
    storage.timeout_us = 20000000;
    assert(startSound() && !soundWhole);                        // no file there
    memcpy(firmware, "A14ADSP1", 8);
    memcpy(firmware + 8, &kSoundTree, 4);
    memcpy(firmware + 12, &kSoundProgram, 4);
    assert(startSound() && soundWhole && !stops);               // the start changed nothing
    for (int result : {1, -1}) {
        soundResult = result;
        stops = 0;
        awayUntil = clockUs + 12000000;
        assert(startSound() && stops == 1 && !firmware[20] && !storage.lost && storage.timeout_us == 20000000);
        assert(clockUs >= awayUntil + 4000000);
    }
    stops = 0;
    awayUntil = ~0ull;
    assert(!startSound() && firmware[20] == 1 && storage.timeout_us == 20000000);   // never back: the mark stays for the next start
    away = false;
    storage.lost = 0;
    assert(!a14_sound_mark(true));                              // the drive is not in use yet
    storageReady = true;
    const auto rest = [&] { uint32_t sum = 0; for (unsigned i = 0; i < 4096; ++i) if (i != 20) sum = sum * 31 + firmware[i]; return sum; };
    const uint32_t same = rest();
    for (bool on : {false, true, true, false}) {
        const auto before = written;
        const bool change = firmware[20] != uint8_t(on);
        assert(a14_sound_mark(on) && firmware[20] == uint8_t(on) && !busy && rest() == same);
        assert(written == before + (change ? 4096 : 0));
    }
    fail = true;
    assert(!a14_sound_mark(true) && !firmware[20] && !busy);
    storageReady = false;
    stops = 0;
    storage.lost = 0;
    assert(startSound() && !stops);                             // no mark, no start
    memset(media, 0, sizeof(media));
    memset(dma, 0, sizeof(dma));
    storage = {};
    storage.buffer = dma;
    sound = fail = false;
    clockUs = 1;
    syncs = queued = 0;
    written = 0;
    logBlocks = kFileBlocks;
    ready = true;
    static uint8_t stage[kChunkBytes];
    transfer = stage;
    static uint8_t tail[kLogBytes - kEarlyBytes];
    captureTail = tail;
    uint32_t blocks = kFileBlocks;
    memcpy(media, "YOGALOG1", 8);
    memcpy(media + 24, &blocks, 4);
    deny = true; // Simulate constant contention on the opportunistic path.
    yoga_bootlog_putc('x');
    try { worker(nullptr, 0); } catch (Finished &) {}
    assert(yogaWriterProgress() == (240ull << 8));
    assert(ticks == 241 && sampled == 0 && reads == 0);
    assert(yogaCriticalPending());
    yoga_critical_stage(0,0);
    assert(!yogaCriticalPending());
    try { sampler(nullptr, 0); } catch (Finished &) {}
    assert(ticks == 241 && collecting && maps == 3 && reads == 61 * 22);
    assert(displayReports == 34 && powerReports == 11 && memoryReports == 61 && pulses == 1);
    assert(queued == 145 && tries == 0 && syncs == 290);
    assert(!yogaUsbLogLock(false) && tries == 1);
    deny = false;
    // A save writes what is new, not the whole log again.
    char line[4001];
    memset(line, 'l', sizeof(line) - 1);
    line[sizeof(line) - 1] = '\n';
    for (unsigned i = 0; i < 400; ++i) yoga_bootlog_write(line, sizeof(line));     // 1.6 MB
    assert(save(false) && save(false) == false);
    yoga_bootlog_write(line, sizeof(line));
    assert(save(false));
    written = 0;
    for (unsigned i = 0; i < 100; ++i) {                                           // past 2 MiB: it wraps
        const uint64_t before = written;
        yoga_bootlog_write(line, sizeof(line));
        assert(save(false));
        const uint64_t cost = written - before;
        assert(total > kLogBytes ? cost <= kHalfBytes + 4096 : cost <= 3 * kChunkBytes);
    }
    for (unsigned i = 0; i < 300; ++i) yoga_bootlog_write(line, sizeof(line));
    assert(total > kLogBytes && save(false));

    // The first call of a panic waits for a transfer, but does not break in.
    for (char ch : "\nYoga first panic: host sample\n") yoga_bootlog_putc(ch);
    const unsigned start = pauses;
    assert(claimBus() && !yoga_bootlog_panic());
    assert(busy && pauses == start + 1000 && !restarts);
    // The CPU that owns the transport is stopped by now.
    fail = true;
    assert(!yoga_bootlog_panic() && !busy && restarts == 1);
    fail = false;
    const unsigned saves = syncs;
    assert(yoga_bootlog_panic() && syncs == saves + 2 && panicSaved && !busy);
    // Nothing new to save, then the rest of the panic log. Ordinary saves stop.
    assert(yoga_bootlog_panic() && syncs == saves + 2);
    for (char ch : "backtrace of the host sample\n") yoga_bootlog_putc(ch);
    assert(!save(false) && yoga_bootlog_panic() && syncs == saves + 4);
    // A failed save after that leaves the good one.
    yoga_bootlog_putc('x');
    fail = true;
    assert(yoga_bootlog_panic() && syncs == saves + 4);
    assert(restarts == 1 && !busy);
    FILE *out = fopen(argv[1], "wb");
    assert(out && fwrite(media, 1, sizeof(media), out) == sizeof(media));
    assert(fclose(out) == 0);
}
