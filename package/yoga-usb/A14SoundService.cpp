// SPDX-License-Identifier: BSD-2-Clause-Patent
// The door for macOS's sound, both ways (tools/silent-output opens it, inside the audio server's helper). A14Audio.cpp has the rest.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void a14_sound_classes(void) __asm__("__GLOBAL__sub_I_A14SoundService.cpp");
bool a14_sound_run(bool on);
bool a14_sound_write(const void *samples, uint32_t frames, uint32_t cycle, int decibels);
bool a14_mic_run(bool on);
bool a14_mic_read(void *samples, uint32_t frames, uint32_t cycle);
bool a14_hdmi_sound_name(char *name, uint32_t bytes);
bool a14_hdmi_sound_run(bool on);
void a14_hdmi_sound_write(const void *samples, uint32_t frames, uint32_t cycle);
}
#define A14_RARE __attribute__((noinline, cold, minsize))

class A14SpeakersClient final : public IOUserClient {
    OSDeclareDefaultStructors(A14SpeakersClient)
public:
    static uint32_t taken;  // one at a time
    IOReturn clientClose() override {
        a14_sound_run(false);
        a14_mic_run(false);
        a14_hdmi_sound_run(false);
        if (!isInactive()) __atomic_store_n(&taken, 0u, __ATOMIC_RELEASE);
        terminate();
        return kIOReturnSuccess;
    }
    // 0 starts (and returns once samples are taken), 1 stops, 2 hands over samples: 16 bits, stereo, at most 1024 frames;
    // the level in dB (0 is the loudest, as int64), and the frames of the whole cycle. 0 and 2 tell whether
    // the sound goes to headphones. 3 and 4 start and stop the microphones, 5 takes their samples, given the frames of the whole cycle, or
    // fails while there are not enough. 6 to 9 are for a screen at the HDMI socket: 6 has its name (16 bytes) or fails when none takes sound, 7 and 8
    // start and stop, 9 takes samples as 2 does, given the frames of the whole cycle. A message tells when the answer of 6 has changed.
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) override {
        if (!a || isInactive()) return kIOReturnNotReady;
        if (selector < 2) {
            if (!a14_sound_run(!selector)) return kIOReturnNotReady;
            if (!selector && a->scalarOutputCount) a->scalarOutput[0] = a14_sound_write(nullptr, 0, 0, 0);
            return kIOReturnSuccess;
        }
        if (selector == 3 || selector == 4) return a14_mic_run(selector == 3) ? kIOReturnSuccess : kIOReturnNotReady;
        if (selector == 5) {
            if (a->scalarInputCount != 1 || !a->structureOutput || a->structureOutputDescriptor || !a->structureOutputSize || a->structureOutputSize % 4)
                return kIOReturnBadArgument;
            return a14_mic_read(a->structureOutput, a->structureOutputSize / 4, uint32_t(a->scalarInput[0])) ? kIOReturnSuccess : kIOReturnUnderrun;
        }
        if (selector == 6) {
            if (!a->structureOutput || a->structureOutputDescriptor || a->structureOutputSize < 16) return kIOReturnBadArgument;
            char name[16] = {};
            if (!a14_hdmi_sound_name(name, sizeof name)) return kIOReturnNoDevice;
            memcpy(a->structureOutput, name, sizeof name);
            a->structureOutputSize = sizeof name;
            return kIOReturnSuccess;
        }
        if (selector == 7 || selector == 8) return a14_hdmi_sound_run(selector == 7) ? kIOReturnSuccess : kIOReturnNotReady;
        if (selector == 9) {
            if (a->scalarInputCount != 1 || !a->structureInput || a->structureInputDescriptor || a->structureInputSize % 4) return kIOReturnBadArgument;
            a14_hdmi_sound_write(a->structureInput, a->structureInputSize / 4, uint32_t(a->scalarInput[0]));
            return kIOReturnSuccess;
        }
        if (selector != 2 || a->scalarInputCount != 2 || !a->structureInput || a->structureInputDescriptor || a->structureInputSize % 4)
            return kIOReturnBadArgument;
        const bool ears = a14_sound_write(a->structureInput, a->structureInputSize / 4, uint32_t(a->scalarInput[1]), int(a->scalarInput[0]));
        if (a->scalarOutputCount) a->scalarOutput[0] = ears;
        return kIOReturnSuccess;
    }
};
uint32_t A14SpeakersClient::taken;
OSDefineMetaClassAndStructors(A14SpeakersClient, IOUserClient)

class A14Speakers final : public IOService {
    OSDeclareDefaultStructors(A14Speakers)
public:
    A14_RARE IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) override {
        uint32_t free = 0;
        if (!__atomic_compare_exchange_n(&A14SpeakersClient::taken, &free, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return kIOReturnExclusiveAccess;
        auto *client = OSTypeAlloc(A14SpeakersClient);
        const bool attached = client && client->initWithTask(task, security, type, properties) && client->attach(this);
        if (attached && client->start(this)) {
            *out = client;
            return kIOReturnSuccess;
        }
        if (attached) client->detach(this);
        if (client) client->release();
        __atomic_store_n(&A14SpeakersClient::taken, 0u, __ATOMIC_RELEASE);
        return kIOReturnError;
    }
};
OSDefineMetaClassAndStructors(A14Speakers, IOService)

static A14Speakers *published;
extern "C" A14_RARE void a14_sound_news(void)
{
    if (A14Speakers *service = __atomic_load_n(&published, __ATOMIC_ACQUIRE)) service->messageClients(kIOMessageServicePropertyChange);
}

// The registry keeps the service.
extern "C" A14_RARE bool a14_sound_publish(void)
{
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return false;
    a14_sound_classes();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) return false;
    auto *service = OSTypeAlloc(A14Speakers);
    if (!service || !service->init() || !service->attach(IOService::getPlatform())) return false;
    // The helper's sandbox knows nothing of this class. The name counts up to its 16th letter (UniXNU's native_sandbox_grant).
    service->setProperty("NativeSandboxGrantProcess", "coreaudiod,com.apple.audio.Core-Audio-Driver-Service.helper");
    service->registerService();
    __atomic_store_n(&published, service, __ATOMIC_RELEASE);
    return true;
}
