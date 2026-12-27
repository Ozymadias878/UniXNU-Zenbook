// SPDX-License-Identifier: GPL-2.0-only
// The laptop's colour camera, an OmniVision OV02C10 on the chip's own camera inputs (not USB). Stages 1 and 2 of 4: once after each start
// this gives the sensor power for a few seconds, with the white light next to the lens on, asks it over the control bus who it is, starts the
// clocks and the power domain of the picture path and asks its parts what they are, lets the sensor send a few raw pictures into a buffer,
// counts what arrived, wipes the buffer, and switches everything off again. Nothing reads the pictures and nothing keeps them.
// The wiring is that of Linux x1-asus-zenbook-a14.dtsi in github.com/sppidy/linux (a14/jg-qcom-7.1-rc-6): control bus CCI 1, bus 1, address
// 0x36; clock CAM_CC_MCLK4 on GPIO 100; reset GPIO 237, active low; supplies L3M (1.8 V) and L7B (2.8 V); light GPIO 110, active high.
// A14CamPower.h is the only place that gives the sensor power, and it keeps the light on for as long as the sensor has any.
// Never log picture data: sizes, counts and register values only.
// A byte on the USB drive counts starts that did not survive this: after two, the next start leaves the camera alone.
// Boot argument a14-camera: 0 off, 2 the emulator's test (plain memory in place of the registers).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "../yoga-usb/A14Rpmh.h"
#include "../yoga-usb/A14Smmu.h"
#include "A14CamCapture.h"
#include "A14CamClock.h"
#include "A14CamCsid.h"
#include "A14CamPhy.h"
#include "A14CamPower.h"
#include "A14CamSensor.h"
#include "A14CamWriter.h"
#include "A14Cci.h"

extern "C" {
bool yoga_safe_mmio_rd32(const volatile uint32_t *, uint32_t *, uint64_t *);
bool yoga_safe_mmio_wr32(volatile uint32_t *, uint32_t, uint64_t *);
int a14_drive_mark(uint32_t at, int value);     // YogaUsbTransport.cpp
void a14_camera_probe(void);
// Low memory in one piece that the kernel keeps back for the camera at its start (patches/xnu); 0 where there is none.
extern uint64_t a14_camera_block_base, a14_camera_block_size;
vm_map_address_t phystokv(uint64_t pa);
}

// The kernel's __TEXT is nearly full, and this runs once.
#define A14_RARE __attribute__((noinline, cold, minsize))

namespace {

constexpr uint32_t kGcc = 0x00100000, kTlmm = 0x0f100000, kCamCc = 0x0ade0000, kCci = 0x0ac16000;
constexpr uint32_t kPhy = 0x0acec000, kCsid = 0x0acb7000, kCsidWrapper = 0x0acb6000, kIfe = 0x0ac62000;     // CSIPHY 4, CSID 0, IFE 0
constexpr unsigned kBus = 1, kAddress = 0x36;
constexpr unsigned kLight = 110, kClockPin = 100, kReset = 237, kSda = 235, kScl = 236;
constexpr uint16_t kIdRegister = 0x300a, kId = 0x5602;
constexpr uint32_t kMarkAt = 29;        // in the header of a14-adsp.bin (A14Adsp.h)
constexpr int kTry = 2;                 // the mark is kTry << 2 | starts that did not come back
constexpr unsigned kStartAfterMs = 60000, kLightMs = 3000;
constexpr uint32_t kSmmu = 0x15000000;
constexpr uint16_t kStreams[] = {0x800, 0x820, 0x840, 0x860};      // the camera's names at the SMMU (Linux hamoa.dtsi, camss)
// One picture: 10 bits a point, four points in five bytes, lines of a multiple of 16 bytes (Linux camss).
constexpr uint32_t kStride = 2416, kLines = 1092, kPictureBytes = kStride * kLines;
// The writer's address is watched over three pictures' room (A14CamCapture.h). One more picture could be written before a stray address is
// seen, so the buffer has five.
constexpr uint32_t kWatched = 3 * kPictureBytes, kBufferBytes = 5 * kPictureBytes;
constexpr unsigned kPictures = 4, kMostMs = 1000;
constexpr uint8_t kFill = 0x5a;

struct Window {
    volatile uint32_t *base = nullptr;
    bool plain = false;     // the emulator's: memory, where nothing ever changes by itself
    A14_RARE bool open(uint64_t address, uint32_t bytes) {
        if (plain) {
            base = static_cast<volatile uint32_t *>(IOMallocZeroData(bytes));
            return base != nullptr;
        }
        IODeviceMemory *memory = IODeviceMemory::withRange(address, bytes);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;     // for the life of the kernel
        OSSafeReleaseNULL(memory);
        base = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        return base != nullptr;
    }
    // An access that faults gives all ones.
    uint32_t read(uint32_t reg) const {
        uint32_t value = ~0u;
        if (plain) return base[reg / 4];
        return yoga_safe_mmio_rd32(base + reg / 4, &value, nullptr) ? value : ~0u;
    }
    void write(uint32_t reg, uint32_t value) const {
        if (plain) base[reg / 4] = value;
        else (void)yoga_safe_mmio_wr32(base + reg / 4, value, nullptr);
    }
    void delay(unsigned us) const { IODelay(us); }
    void sleep(unsigned ms) const { IOSleep(ms); }
};

using Clock = a14::CamClock<Window, Window>;
struct Board;
using Power = a14::CamPower<Board>;
using Bus = a14::Cci<Window>;

// Memory that the writer can reach: below 4 GB and in one piece. Its bytes are read only to be counted.
struct Buffer {
    IOBufferMemoryDescriptor *own = nullptr;       // only where the kernel kept nothing back
    uint8_t *bytes = nullptr;
    uint32_t at = 0;
    // The processor's caches hold nothing of it afterwards, and the memory has what was written.
    void settle() const {
        for (uint32_t i = 0; i < kBufferBytes; i += 64) __asm__ volatile("dc civac, %0" :: "r"(bytes + i) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
    A14_RARE bool open() {
        if (a14_camera_block_size >= kBufferBytes && a14_camera_block_base + kBufferBytes <= 1ull << 32) {
            at = uint32_t(a14_camera_block_base);
            bytes = reinterpret_cast<uint8_t *>(phystokv(a14_camera_block_base));
        } else {
            own = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone) | IOOptionBits(kIOMemoryPhysicallyContiguous), kBufferBytes,
                0xfffff000ull);
            if (!own) return false;
            if (own->prepare() != kIOReturnSuccess) {
                OSSafeReleaseNULL(own);
                return false;
            }
            IOByteCount length = 0;
            const uint64_t pa = own->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
            if (!pa || (pa & 0xfff) || length < kBufferBytes || pa + kBufferBytes > 1ull << 32) {
                own->complete();
                OSSafeReleaseNULL(own);
                return false;
            }
            at = uint32_t(pa);
            bytes = static_cast<uint8_t *>(own->getBytesNoCopy());
        }
        if (!bytes) return false;
        memset(bytes, kFill, kBufferBytes);
        settle();
        return true;
    }
    // Nothing of a picture stays. safe: the writer has neither clock nor power any more; without that the memory is never given back.
    A14_RARE void close(bool safe) {
        if (!bytes) return;
        settle();
        memset(bytes, 0, kBufferBytes);
        settle();
        if (own && safe) {
            own->complete();
            own->release();
        }
        own = nullptr;
        bytes = nullptr;
    }
};

struct Camera {
    Window gcc, tlmm, cc, cci;
    const A14Rpmh<Window> *rails;       // null: the supplies cannot be switched, so the sensor stays off
    unsigned mode;
};
Camera cam;

A14_RARE void next(const char *what)
{
    // The log gets time to reach the USB drive, so that a step that hangs the machine is its last line.
    IOLog("A14 camera: next: %s\n", what);
    IOSleep(300);
}

// TLMM: bits 1:0 pull (1 down, 3 up), 5:2 function, 8:6 strength (2 mA steps), 9 output. An egpio pin (bit 11) obeys this processor only
// while bit 12 is set. level: -1 leaves the output alone.
A14_RARE void pin(unsigned number, uint32_t config, int level)
{
    if (cam.tlmm.read(number * 0x1000) & 1u << 11) config |= 1u << 12;
    if (level >= 0) cam.tlmm.write(number * 0x1000 + 4, level ? 2 : 0);
    cam.tlmm.write(number * 0x1000, config);
}

// What A14CamPower.h switches.
struct Board {
    void light(bool on) const { pin(kLight, 1u << 9, on); }
    // The level at the pin itself, not the one that was asked for.
    bool lightIsOn() const {
        const uint32_t v = cam.tlmm.read(kLight * 0x1000 + 4);
        return v != ~0u && (v & 1);
    }
    bool supply(unsigned which, bool on) const {
        const char *name = which ? "ldob7" : "ldom3";
        if (!cam.rails) return !on;
        return on ? cam.rails->rail(name, which ? 2800 : 1800) : cam.rails->railOff(name);
    }
    bool clock(bool on) const {
        pin(kClockPin, 7u << 6 | (on ? 1u << 2 : 1u), -1);     // 16 mA; without the clock a plain input, pulled down
        return Clock{cam.gcc, cam.cc}.sensorClock(on);
    }
    void reset(bool held) const { pin(kReset, 1u << 9, held ? 0 : 1); }
    void sleep(unsigned ms) const { IOSleep(ms); }
};

A14_RARE void busPins(bool on)
{
    const uint32_t config = 1u << 2 | (on ? 3u : 1u);      // the bus's function; pulled up in use, down otherwise, as Linux does
    pin(kSda, config, -1);
    pin(kScl, config, -1);
}

A14_RARE void logState(const char *when)
{
    // The clock controller's registers are read only after its bus clock was asked for.
    IOLog("A14 camera: %s: light=%x/%x reset=%x/%x clock pin=%x domain=%08x/%08x ahb=%08x axi=%08x cci=%08x mclk=%08x sources=%x/%x/%x/%x\n", when,
          cam.tlmm.read(kLight * 0x1000), cam.tlmm.read(kLight * 0x1000 + 4), cam.tlmm.read(kReset * 0x1000), cam.tlmm.read(kReset * 0x1000 + 4),
          cam.tlmm.read(kClockPin * 0x1000), cam.cc.read(Clock::TitanTop), cam.cc.read(Clock::TitanTop + 4), cam.cc.read(Clock::CpasAhb),
          cam.cc.read(Clock::Axi), cam.cc.read(Clock::Cci1), cam.cc.read(Clock::Mclk4), cam.cc.read(Clock::SlowAhbSource + 4),
          cam.cc.read(Clock::AxiSource + 4), cam.cc.read(Clock::Cci1Source + 4), cam.cc.read(Clock::Mclk4Source + 4));
}

// Stage 2b: a few raw pictures from the sensor into a buffer, and what arrived, in counts. The caller has the picture path on and takes it
// off again; the sensor has power, so the light is on.
A14_RARE void takePictures(Bus &bus, const Power &power, Window &phyIo, Window &csidIo, Window &wrapper, Window &ife, Buffer &buffer)
{
    // The writer reaches memory through the SMMU, which lets its streams through to the same addresses (A14Smmu.h).
    Window smmu;
    bool through = smmu.open(kSmmu, 0x100000);
    int answers[4] = {-1, -1, -1, -1};
    for (unsigned i = 0; through && i < 4; ++i) {
        answers[i] = a14::smmuLetThrough(smmu, kStreams[i]);
        through = answers[i] <= a14::kSmmuThere;
    }
    const bool room = through && buffer.open();
    IOLog("A14 camera: memory: streams=%d/%d/%d/%d buffer=%u at %x, kept back %u MB\n", answers[0], answers[1], answers[2], answers[3],
          unsigned(room), buffer.at, unsigned(a14_camera_block_size >> 20));
    if (!room) return;
    a14::CamSensor<Bus, Power> sensor{bus, power, kBus, kAddress};
    a14::CamPhy<Window> phy{phyIo};
    a14::CamCsid<Window, Window> csid{csidIo, wrapper};
    a14::CamWriter<Window> writer{ife};
    next("pictures from the sensor into memory");
    const a14::CamShot shot = a14::camCapture(sensor, phy, csid, writer, ife, buffer.at, kWatched, kStride, kLines, Clock::kTimerHz, kPictures, kMostMs);
    IOLog("A14 camera: pictures=%u in %u ms, addresses taken=%u, sensor error=%d settings=%u stopped=%u, decoder reset=%u packets=%u crc errors=%u\n",
          shot.pictures, shot.ms, shot.updates, shot.sensorError, shot.settings, unsigned(shot.sensorStopped), unsigned(shot.decoderReset), shot.packets,
          shot.crcErrors);
    IOLog("A14 camera: events top=%08x lanes=%08x stream=%08x, writer took %x..%x strayed=%u faults=%x/%x/%x, bus events=%08x\n", shot.top, shot.rx,
          shot.rdi, shot.firstAddress, shot.lastAddress, unsigned(shot.strayed), shot.faults[0], shot.faults[1], shot.faults[2], bus.lastStatus);
    // Counts only.
    buffer.settle();
    const a14::CamCount picture = a14::camCount(buffer.bytes, kStride, kLines, kFill);
    const a14::CamCount behind = a14::camCount(buffer.bytes + kPictureBytes, kStride, 4 * kLines, kFill);
    IOLog("A14 camera: arrived: bytes=%u of %u lines=%u of %u values=%u, behind the picture bytes=%u\n", picture.changed, kPictureBytes, picture.lines,
          kLines, picture.kinds, behind.changed);
}

// Stage 2: the picture path's hardware comes up and says what it is, and takes a few pictures. Runs while the sensor has power, so with
// the light on. Answers whether every part answered.
A14_RARE bool picturePath(const Clock &clock, Bus &bus, const Power &power)
{
    Window phyIo, csid, wrapper, ife;
    Buffer buffer;
    if (!phyIo.open(kPhy, 0x2000) || !csid.open(kCsid, 0x1000) || !wrapper.open(kCsidWrapper, 0x1000) || !ife.open(kIfe, 0x4000)) return false;
    // The receiver's own supplies (Linux: vdda-0p9 and vdda-1p2 of csiphy4), which feed nothing else.
    next("the receiver's supplies");
    const bool supplied = cam.rails && cam.rails->rail("ldoc2", 880) && cam.rails->rail("ldoc1", 1200);
    IOSleep(5);
    next("the picture path's PLLs, clocks and power domain");
    const int step = supplied ? clock.pictureOn() : -1;
    IOLog("A14 camera: picture clocks failed at=%d supplied=%u pll0=%08x/%x/%08x pll3=%08x/%x/%08x domain=%08x/%08x gcc=%08x/%08x\n", step,
          unsigned(supplied), cam.cc.read(Clock::Pll0), cam.cc.read(Clock::Pll0 + 4), cam.cc.read(Clock::Pll0 + 0x18), cam.cc.read(Clock::Pll3),
          cam.cc.read(Clock::Pll3 + 4), cam.cc.read(Clock::Pll3 + 0x18), cam.cc.read(Clock::Ife0Domain), cam.cc.read(Clock::Ife0Domain + 4),
          cam.gcc.read(Clock::GccHfAxi), cam.gcc.read(Clock::GccSfAxi));
    uint32_t state[16] = {};
    unsigned at = 0;
    for (uint32_t reg : Clock::kBranches) state[at++] = cam.cc.read(reg);
    for (const Clock::Source &source : Clock::kSources) state[at++] = cam.cc.read(source.rcg + 4);
    IOLog("A14 camera: picture clocks %x %x %x %x %x %x %x %x %x %x sources %x %x %x %x %x %x\n", state[0], state[1], state[2], state[3], state[4],
          state[5], state[6], state[7], state[8], state[9], state[10], state[11], state[12], state[13], state[14], state[15]);
    bool ready = false;
    if (!step) {
        next("the receiver, the decoder and the writer");
        a14::CamPhy<Window> phy{phyIo};
        phy.reset();
        const uint32_t versions[4] = {phy.version(), csid.read(0), wrapper.read(0), ife.read(0)};
        ready = versions[0] != ~0u && versions[1] != ~0u && versions[2] != ~0u && versions[3] != ~0u;
        IOLog("A14 camera: receiver=%08x decoder=%08x wrapper=%08x writer=%08x\n", versions[0], versions[1], versions[2], versions[3]);
        if (ready) takePictures(bus, power, phyIo, csid, wrapper, ife, buffer);
    }
    next("the picture path, off");
    clock.pictureOff();
    if (cam.rails) {
        (void)cam.rails->railOff("ldoc1");
        (void)cam.rails->railOff("ldoc2");
    }
    // The writer's power domain says that it is down (bit 15); only then can nothing write into the buffer any more.
    const uint32_t down = cam.cc.read(Clock::Ife0Domain + 4);
    buffer.close(down != ~0u && (down & 1u << 15));
    IOLog("A14 camera: picture path ready=%u, off: pll0=%08x pll3=%08x domain=%08x/%08x axi source=%x\n", unsigned(ready), cam.cc.read(Clock::Pll0),
          cam.cc.read(Clock::Pll3), cam.cc.read(Clock::Ife0Domain), down, cam.cc.read(Clock::AxiSource + 4));
    return ready;
}

// Stages 1 and 2. Answers whether the sensor said who it is.
A14_RARE bool selfTest()
{
    cam.gcc.plain = cam.tlmm.plain = cam.cc.plain = cam.cci.plain = cam.mode == 2;
    if (!cam.gcc.open(kGcc, 0x60000) || !cam.tlmm.open(kTlmm, 0x100000) || !cam.cc.open(kCamCc, 0x20000) || !cam.cci.open(kCci, 0x1000) ||
        cam.tlmm.read(kLight * 0x1000) == ~0u || cam.gcc.read(Clock::GccCameraAhb) == ~0u) {
        IOLog("A14 camera: this machine has no such hardware\n");
        return false;
    }
    A14Rpmh<Window> rails{"A14 camera"};
    cam.rails = cam.mode != 2 && rails.open() ? &rails : nullptr;
    IOLog("A14 camera: found, light=%x/%x reset=%x/%x gcc=%08x/%08x supplies=%u\n", cam.tlmm.read(kLight * 0x1000), cam.tlmm.read(kLight * 0x1000 + 4),
          cam.tlmm.read(kReset * 0x1000), cam.tlmm.read(kReset * 0x1000 + 4), cam.gcc.read(Clock::GccCameraAhb), cam.gcc.read(Clock::GccCameraXo),
          unsigned(cam.rails != nullptr));
    const Clock clock{cam.gcc, cam.cc};
    Bus bus{cam.cci};
    Board board;
    Power power{board};

    // The power domain did not come up by itself (a14-usb-42: both of its "complete" flags stayed 0). Linux asks the power controller for
    // two voltages before it touches this clock controller: MXC, which nothing else here uses, and MMCX, which the display runs on. MMCX is
    // up as long as there is a picture, and it is left alone: a vote replaces the firmware's own, which may be higher. So this asks for MXC
    // only, first low, then nominal.
    static constexpr uint32_t kMxc[] = {64, 256};
    int clockStep = -1;
    for (unsigned rung = 0; rung < 2 && clockStep && cam.rails; ++rung) {
        next(rung == 0 ? "the camera's voltage (MXC, low)" : "the camera's voltage (MXC, nominal)");
        const bool asked = cam.rails->floor("mxc.lvl", kMxc[rung]);
        IOSleep(20);
        if (clockStep > 0) clock.off();     // the last round's request
        next("the camera's clocks and power domain");
        clockStep = clock.on();
        logState("clocks");
        IOLog("A14 camera: clocks failed at=%d rung=%u asked=%u gcc=%08x/%08x\n", clockStep, rung, unsigned(asked), cam.gcc.read(Clock::GccCameraAhb),
              cam.gcc.read(Clock::GccCameraXo));
    }
    if (clockStep < 0) {
        // The emulator, or no way to the power controller: as before.
        clockStep = clock.on();
        logState("clocks");
        IOLog("A14 camera: clocks failed at=%d, no voltage asked for\n", clockStep);
    }
    bool answered = false;
    if (!clockStep) {
        next("the control bus");
        busPins(true);
        const bool started = bus.start(kBus);
        IOLog("A14 camera: bus version=%x started=%u\n", cam.cci.read(0), unsigned(started));
        if (started) {
            next("the sensor's power, with the light");
            const int powerStep = power.on();
            logState("sensor on");
            IOLog("A14 camera: sensor power failed at=%d\n", powerStep);
            if (!powerStep) {
                uint8_t id[2] = {};
                int error = 0;
                for (unsigned i = 0; i < 3 && !answered; ++i) {
                    if (i) IOSleep(20);
                    error = bus.readRegister(kBus, kAddress, kIdRegister, id, 2);
                    answered = !error && (id[0] << 8 | id[1]) == kId;
                }
                IOLog("A14 camera: sensor id=%02x%02x error=%d events=%08x answered=%u (an OV02C10 says 5602)\n", id[0], id[1], error,
                      bus.lastStatus, unsigned(answered));
                if (answered) (void)picturePath(clock, bus, power);
                IOSleep(kLightMs);      // long enough to see the light
                power.off();
            }
        }
        busPins(false);
    }
    clock.off();
    logState("off");
    if (cam.rails) {
        // With the camera off it needs no MXC.
        next("the camera's voltage, off");
        (void)cam.rails->floor("mxc.lvl", 0);
        IOSleep(2000);      // the mark is cleared only after the machine has lived through this
    }
    cam.rails = nullptr;
    return answered;
}

[[noreturn]] A14_RARE void end()
{
    thread_terminate(current_thread());
    __builtin_unreachable();
}

A14_RARE void begin(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "a14-camera");
    if (cam.mode == 2) {
        IOSleep(3000);
        const bool answered = selfTest();
        IOLog("A14 camera: self-test ended, answered=%u\n", unsigned(answered));
        end();
    }
    IOSleep(kStartAfterMs);
    int mark = -1;
    for (unsigned i = 0; i < 150 && mark < 0; ++i) {
        if (i) IOSleep(200);
        mark = a14_drive_mark(kMarkAt, -1);
    }
    const int tries = mark >> 2 == kTry ? mark & 3 : 0;
    const bool go = mark >= 0 && a14_drive_mark(kMarkAt, tries < 2 ? kTry << 2 | (tries + 1) : 0) >= 0 && tries < 2;
    IOLog("A14 camera: mark=%d go=%u\n", mark, unsigned(go));
    if (go) {
        const bool answered = selfTest();
        IOLog("A14 camera: self-test ended, answered=%u, mark cleared=%d\n", unsigned(answered), a14_drive_mark(kMarkAt, 0));
    } else IOLog("A14 camera: left alone at this start\n");
    end();
}

}  // namespace

extern "C" A14_RARE void a14_camera_probe(void)
{
    cam.mode = 1;
    PE_parse_boot_argn("a14-camera", &cam.mode, sizeof cam.mode);
    if (!cam.mode) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(begin, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
