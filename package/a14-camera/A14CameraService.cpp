// SPDX-License-Identifier: GPL-2.0-only
// The camera's door for macOS (stage 4): the camera extension (extension/) opens it, switches the camera on while an app wants pictures,
// and reads them from memory that it can only read. A14Camera.cpp has the rest. The camera is on, with its light, from "start" until
// "stop", until the extension closes the door or until it dies, and never otherwise. Nothing of a picture is logged.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <sys/proc.h>
#include <string.h>
#include "A14CamShare.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void a14_camera_classes(void) __asm__("__GLOBAL__sub_I_A14CameraService.cpp");
bool a14_camera_publish(void);
bool a14_camera_run(uint8_t *out);          // A14Camera.cpp
uint32_t a14_camera_shown(void);
}
#define A14_RARE __attribute__((noinline, cold, minsize))

class A14CameraClient final : public IOUserClient {
    OSDeclareDefaultStructors(A14CameraClient)
    IOBufferMemoryDescriptor *pictures = nullptr;
    IOLock *lock = nullptr;
    bool running = false;
    bool written = false;       // a run did not end, so it may still write into the pictures: they are never given back

    // Camera and light off, and no picture stays behind.
    A14_RARE void halt() {
        IOLockLock(lock);
        if (running && !a14_camera_run(nullptr)) written = true;
        running = false;
        if (!written) memset(pictures->getBytesNoCopy(), 0, kA14CameraMemoryBytes);
        IOLockUnlock(lock);
    }
public:
    static uint32_t taken;      // one at a time
    A14_RARE bool room() {
        lock = IOLockAlloc();
        pictures = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared),
                                                               kA14CameraMemoryBytes, page_size);
        if (!lock || !pictures) return false;
        memset(pictures->getBytesNoCopy(), 0, kA14CameraMemoryBytes);
        return true;
    }
    void stop(IOService *provider) override {
        if (lock && pictures) halt();
        IOUserClient::stop(provider);
    }
    void free() override {
        if (pictures && !written) pictures->release();
        if (lock) IOLockFree(lock);
        IOUserClient::free();
    }
    IOReturn clientClose() override {
        halt();
        if (!isInactive()) __atomic_store_n(&taken, 0u, __ATOMIC_RELEASE);
        terminate();
        return kIOReturnSuccess;
    }
    // The extension may read the pictures, not write them.
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        if (type || !options || !memory || isInactive()) return kIOReturnBadArgument;
        pictures->retain();
        *memory = pictures;
        *options = kIOMapReadOnly;
        return kIOReturnSuccess;
    }
    // A14CamShare.h says what the three do. No buffers go either way, only numbers.
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) override {
        if (!a || isInactive()) return kIOReturnNotReady;
        if (selector == kA14CameraStart) {
            IOLockLock(lock);
            if (!running && !written) running = a14_camera_run(static_cast<uint8_t *>(pictures->getBytesNoCopy()));
            const bool on = running;
            IOLockUnlock(lock);
            return on ? kIOReturnSuccess : kIOReturnNotReady;
        }
        if (selector == kA14CameraStop) {
            halt();
            return kIOReturnSuccess;
        }
        if (selector != kA14CameraNext || a->scalarInputCount != 1 || a->scalarOutputCount < 2 || !a->scalarOutput) return kIOReturnBadArgument;
        for (unsigned i = 0; i < 125; ++i) {
            if (i) IOSleep(2);
            if (!running || isInactive()) return kIOReturnNotReady;
            const uint32_t shown = a14_camera_shown();
            if (shown && shown >> 1 != uint32_t(a->scalarInput[0])) {
                a->scalarOutput[0] = shown >> 1;
                a->scalarOutput[1] = shown & 1;
                a->scalarOutputCount = 2;
                return kIOReturnSuccess;
            }
        }
        return kIOReturnTimeout;
    }
};
uint32_t A14CameraClient::taken;
OSDefineMetaClassAndStructors(A14CameraClient, IOUserClient)

class A14CameraService final : public IOService {
    OSDeclareDefaultStructors(A14CameraService)
    A14_RARE IOReturn open(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) {
        // Only what the system takes for one of its own camera extensions: no app gets pictures behind the system's back.
        OSObject *right = task ? IOUserClient::copyClientEntitlement(task, A14_CAMERA_ENTITLEMENT) : nullptr;
        const bool allowed = right == kOSBooleanTrue;
        OSSafeReleaseNULL(right);
        if (!allowed || !out) return kIOReturnNotPermitted;
        uint32_t free = 0;
        if (!__atomic_compare_exchange_n(&A14CameraClient::taken, &free, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return kIOReturnExclusiveAccess;
        auto *client = OSTypeAlloc(A14CameraClient);
        const bool attached = client && client->initWithTask(task, security, type, properties) && client->room() && client->attach(this);
        if (attached && client->start(this)) {
            *out = client;
            return kIOReturnSuccess;
        }
        if (attached) client->detach(this);
        if (client) client->release();
        __atomic_store_n(&A14CameraClient::taken, 0u, __ATOMIC_RELEASE);
        return kIOReturnNoMemory;
    }
public:
    A14_RARE IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) override {
        const IOReturn result = open(task, security, type, properties, out);
        static unsigned opens;
        if (__atomic_fetch_add(&opens, 1u, __ATOMIC_RELAXED) < 32) IOLog("A14 camera: opened by pid=%d result=%x\n", int(proc_selfpid()), unsigned(result));
        return result;
    }
};
OSDefineMetaClassAndStructors(A14CameraService, IOService)

// The registry keeps the service. Until something opens it, it does nothing.
extern "C" A14_RARE bool a14_camera_publish(void)
{
    static uint32_t published;
    if (__atomic_exchange_n(&published, 1u, __ATOMIC_ACQ_REL)) return true;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return false;
    a14_camera_classes();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) return false;
    auto *service = OSTypeAlloc(A14CameraService);
    if (!service || !service->init() || !service->attach(IOService::getPlatform())) return false;
    service->registerService();
    return true;
}
