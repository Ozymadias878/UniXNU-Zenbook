// SPDX-License-Identifier: MIT
// The A14's sound output and its built-in microphones, as two devices. coreaudiod loads this from /Library/Audio/Plug-Ins/HAL, into its driver helper. It takes 48 kHz stereo and keeps
// time by the system clock, which comes from the same crystal as the speakers'. The samples go to the kernel (A14SoundService.cpp). While
// that has no speakers to offer, it plays nothing but still keeps time: Safari stops a whole video with "An error occurred" when macOS has
// no output device at all (CMAudioDeviceClockCreate: -101). The microphones are on only while something records.
// A third device is there while a screen at the HDMI socket takes sound. Like on a Mac it has no volume: that is the screen's.
#include <CoreAudio/AudioServerPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include "loud.h"

enum { kDevice = 2, kStream, kVolume, kMute, kMic, kMicStream, kScreen, kScreenStream };
static const Float64 kRate = 48000;
static const UInt32 kPeriod = 16384;        // frames between two time stamps
static const UInt32 kDelay = 2000 + kAhead; // frames from here to the speakers: the limiter, SoundRing::kSpare, a cycle, and the way
static const UInt32 kScreenDelay = 2000;    // the same without the limiter, to the socket
static const UInt32 kMicDelay = 2000;       // and from the microphones to here
#define UID CFSTR("org.unixnu.a14-output")  // macOS remembers the chosen devices by these names
#define MIC_UID CFSTR("org.unixnu.a14-input")
#define SCREEN_UID CFSTR("org.unixnu.a14-hdmi")

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static AudioServerPlugInHostRef host;
static bool saving;     // the level is about to be saved
static uint64_t changedAt;  // when it changed last, in ns
static struct { Float32 volume; UInt32 mute; } level = {0.5f, 0};
// Of each device: clients that play or record, host time when the first one started, and time stamps passed since.
typedef struct { UInt32 users; UInt64 since, periods; } Clock;
static Clock clocks[3];
static Clock *clockOf(AudioObjectID device) { return device == kDevice ? &clocks[0] : device == kMic ? &clocks[1] : device == kScreen ? &clocks[2] : NULL; }
static Float64 ticksPerFrame;

// ---- the speakers and microphones, in the kernel ----
enum { kRun, kRest, kSamples, kListen, kUnlisten, kHeard, kWhichScreen, kShow, kUnshow, kShown, kPart = 1000 };   // what A14SoundService.cpp takes; frames for one call
static pthread_mutex_t doorLock = PTHREAD_MUTEX_INITIALIZER;
static io_connect_t door;
static Loud loudness;                           // the playing thread's, while there is one
static bool ears;                               // the sound goes to headphones
static UInt32 taking, hearing, showing;         // the speakers take samples, the microphones give some, the screen takes some
static char screenName[16];                     // under `lock`; empty: no screen takes sound

static void openDoor(void)
{
    if (!door) {
        const io_service_t service = IOServiceGetMatchingService(0, IOServiceMatching("A14Speakers"));
        if (service && IOServiceOpen(service, mach_task_self(), 0, &door)) door = 0;
        if (service) IOObjectRelease(service);
    }
}
// Waits until they do, at most 2 seconds.
static void run(void)
{
    openDoor();
    loudClear(&loudness);
    UInt64 where = 0;
    UInt32 count = 1;
    const bool runs = door && !IOConnectCallScalarMethod(door, kRun, NULL, 0, &where, &count);
    ears = where == 1;
    __atomic_store_n(&taking, runs, __ATOMIC_RELEASE);
}
static void rest(void)
{
    if (__atomic_exchange_n(&taking, 0, __ATOMIC_ACQ_REL)) IOConnectCallScalarMethod(door, kRest, NULL, 0, NULL, NULL);
}
static void play(const Float32 *samples, UInt32 frames)
{
    if (!__atomic_load_n(&taking, __ATOMIC_ACQUIRE)) return;
    Float32 volume;
    __atomic_load(&level.volume, &volume, __ATOMIC_RELAXED);
    const bool silent = volume <= 0 || __atomic_load_n(&level.mute, __ATOMIC_RELAXED);
    const float db = toDb(volume) + (ears ? 0 : kBoostDb);
    const UInt64 how[2] = {(UInt64)(SInt64)lrintf(fminf(db, 0)), frames};
    UInt64 where = ears;
    Float32 louder[2 * kPart];
    int16_t part[2 * kPart];
    for (UInt32 n; frames; frames -= n, samples += 2 * n) {
        n = frames < kPart ? frames : kPart;
        loud(&loudness, louder, samples, n, db, ears);
        toWire(part, louder, 2 * n, silent);
        UInt32 count = 1;
        IOConnectCallMethod(door, kSamples, how, 2, part, 4 * n, &where, &count, NULL, NULL);
    }
    ears = where == 1;  // from the next time on: while the sound moves over, the kernel takes no samples
}

static void listen(void)
{
    openDoor();
    __atomic_store_n(&hearing, door && !IOConnectCallScalarMethod(door, kListen, NULL, 0, NULL, NULL), __ATOMIC_RELEASE);
}
static void unlisten(void)
{
    if (__atomic_exchange_n(&hearing, 0, __ATOMIC_ACQ_REL)) IOConnectCallScalarMethod(door, kUnlisten, NULL, 0, NULL, NULL);
}
// Silence where nothing came.
static void hear(Float32 *samples, UInt32 frames)
{
    const UInt64 cycle = frames;
    int16_t part[2 * kPart];
    for (UInt32 n; frames; frames -= n, samples += 2 * n) {
        n = frames < kPart ? frames : kPart;
        size_t bytes = 4 * n;
        const bool some = __atomic_load_n(&hearing, __ATOMIC_ACQUIRE) &&
            !IOConnectCallMethod(door, kHeard, &cycle, 1, NULL, 0, NULL, NULL, part, &bytes) && bytes == 4 * n;
        fromWire(samples, part, 2 * n, !some);
    }
}

// ---- the screen ----
static void show(void)
{
    openDoor();
    __atomic_store_n(&showing, door && !IOConnectCallScalarMethod(door, kShow, NULL, 0, NULL, NULL), __ATOMIC_RELEASE);
}
static void unshow(void)
{
    if (__atomic_exchange_n(&showing, 0, __ATOMIC_ACQ_REL)) IOConnectCallScalarMethod(door, kUnshow, NULL, 0, NULL, NULL);
}
static void playToScreen(const Float32 *samples, UInt32 frames)
{
    if (!__atomic_load_n(&showing, __ATOMIC_ACQUIRE)) return;
    const UInt64 cycle = frames;
    int16_t part[2 * kPart];
    for (UInt32 n; frames; frames -= n, samples += 2 * n) {
        n = frames < kPart ? frames : kPart;
        toWire(part, samples, 2 * n, false);
        IOConnectCallMethod(door, kShown, &cycle, 1, part, 4 * n, NULL, NULL, NULL, NULL);
    }
}
static bool screenThere(void)
{
    pthread_mutex_lock(&lock);
    const bool there = screenName[0];
    pthread_mutex_unlock(&lock);
    return there;
}
// Asks the kernel which screen takes sound, and tells macOS when that has changed.
static void lookForScreen(void)
{
    char now[16] = {0};
    size_t bytes = sizeof now;
    pthread_mutex_lock(&doorLock);
    openDoor();
    if (!door || IOConnectCallMethod(door, kWhichScreen, NULL, 0, NULL, 0, NULL, NULL, now, &bytes) || bytes != sizeof now) now[0] = 0;
    now[sizeof now - 1] = 0;
    pthread_mutex_lock(&lock);
    const bool changed = strcmp(now, screenName);
    if (changed) {
        memcpy(screenName, now, sizeof now);
        clocks[2].users = 0;                    // whoever played to the old one has to start again
    }
    pthread_mutex_unlock(&lock);
    if (changed) unshow();
    pthread_mutex_unlock(&doorLock);
    if (!changed || !host) return;
    const AudioObjectPropertyAddress lists[] = {
        {kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}};
    (*host).PropertiesChanged(host, kAudioObjectPlugInObject, 2, lists);
}
static IONotificationPortRef news;
static void heardNews(void *none, io_service_t service, natural_t what, void *argument)
{
    (void)none; (void)service; (void)argument;
    if (what == kIOMessageServicePropertyChange) lookForScreen();
}
// The kernel's part is there, now or later.
static void foundKernel(void *none, io_iterator_t found)
{
    (void)none;
    bool some = false;
    for (io_service_t service; (service = IOIteratorNext(found)); IOObjectRelease(service)) {
        io_object_t listening = 0;              // for good
        some = !IOServiceAddInterestNotification(news, service, kIOGeneralInterest, heardNews, NULL, &listening) || some;
    }
    if (some) lookForScreen();
}
static void watchKernel(void *none)
{
    (void)none;
    news = IONotificationPortCreate(MACH_PORT_NULL);
    if (!news) return;
    static io_iterator_t found;
    IONotificationPortSetDispatchQueue(news, dispatch_queue_create("org.unixnu.a14-hdmi", NULL));
    if (!IOServiceAddMatchingNotification(news, kIOFirstMatchNotification, IOServiceMatching("A14Speakers"), foundKernel, NULL, &found)) foundKernel(NULL, found);
}

static const AudioStreamBasicDescription kFormat = {
    .mSampleRate = 48000, .mFormatID = kAudioFormatLinearPCM, .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = 8, .mFramesPerPacket = 1, .mBytesPerFrame = 8, .mChannelsPerFrame = 2, .mBitsPerChannel = 32};

// Every property of every object. Without `out` only its size. A list is cut to the room there is.
static OSStatus property(AudioObjectID object, const AudioObjectPropertyAddress *address, UInt32 qualifierSize, const void *qualifier,
                         UInt32 room, UInt32 *size, void *out)
{
#define VALUE(type, ...) do { \
        *size = sizeof(type); \
        if (out) { \
            if (room < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
            *(type *)out = __VA_ARGS__; \
        } \
        return kAudioHardwareNoError; \
    } while (0)
#define LIST(...) do { \
        const AudioObjectID list[] = {0, ##__VA_ARGS__}; \
        *size = sizeof(list) - 4; \
        if (out) { *size = room / 4 * 4 < *size ? room / 4 * 4 : *size; memcpy(out, list + 1, *size); } \
        return kAudioHardwareNoError; \
    } while (0)
#define TEXT(text) VALUE(CFStringRef, CFRetain(text))
    const bool mic = object == kMic || object == kMicStream;
    // Whether the device has something on this side.
    const bool side = address->mScope != (mic ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput);
    const bool screen = object == kScreen || object == kScreenStream;
    const AudioObjectID stream = mic ? kMicStream : screen ? kScreenStream : kStream;
    if (screen && !screenThere()) return kAudioHardwareBadObjectError;
    switch (object) {
    case kAudioObjectPlugInObject:
        switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass: VALUE(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: VALUE(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: VALUE(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: TEXT(CFSTR("UniXNU"));
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: if (screenThere()) LIST(kDevice, kMic, kScreen); LIST(kDevice, kMic);
        case kAudioPlugInPropertyBoxList:
        case kAudioPlugInPropertyClockDeviceList: LIST();
        case kAudioPlugInPropertyTranslateUIDToBox:
        case kAudioPlugInPropertyTranslateUIDToClockDevice: VALUE(AudioObjectID, kAudioObjectUnknown);
        case kAudioPlugInPropertyTranslateUIDToDevice:
            if (out && (qualifierSize != sizeof(CFStringRef) || !qualifier)) return kAudioHardwareBadPropertySizeError;
            VALUE(AudioObjectID, CFEqual(*(const CFStringRef *)qualifier, UID) ? kDevice :
                                 CFEqual(*(const CFStringRef *)qualifier, MIC_UID) ? kMic :
                                 CFEqual(*(const CFStringRef *)qualifier, SCREEN_UID) && screenThere() ? kScreen : kAudioObjectUnknown);
        case kAudioPlugInPropertyResourceBundle: TEXT(CFSTR(""));
        }
        break;
    case kDevice:
    case kMic:
    case kScreen:
        switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass: VALUE(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: VALUE(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: VALUE(AudioObjectID, kAudioObjectPlugInObject);
        case kAudioObjectPropertyName:
            if (screen) {
                char name[sizeof screenName];
                pthread_mutex_lock(&lock);
                memcpy(name, screenName, sizeof name);
                pthread_mutex_unlock(&lock);
                CFStringRef text = out ? CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8) : NULL;
                if (text) VALUE(CFStringRef, text);
                TEXT(CFSTR("HDMI"));
            }
            TEXT(mic ? CFSTR("Microphone") : CFSTR("Speakers"));
        case kAudioObjectPropertyManufacturer: TEXT(CFSTR("UniXNU"));
        case kAudioDevicePropertyDeviceUID: TEXT(mic ? MIC_UID : screen ? SCREEN_UID : UID);
        case kAudioDevicePropertyModelUID: TEXT(mic ? CFSTR("org.unixnu.a14-input.model") : screen ? CFSTR("org.unixnu.a14-hdmi.model") : CFSTR("org.unixnu.a14-output.model"));
        case kAudioObjectPropertyOwnedObjects: if (!side) LIST(); if (mic || screen) LIST(stream); LIST(kStream, kVolume, kMute);
        case kAudioDevicePropertyStreams: if (side) LIST(stream); LIST();
        case kAudioObjectPropertyControlList: if (mic || screen) LIST(); LIST(kVolume, kMute);
        case kAudioDevicePropertyRelatedDevices: LIST(object);
        case kAudioDevicePropertyTransportType: VALUE(UInt32, screen ? kAudioDeviceTransportTypeHDMI : kAudioDeviceTransportTypeVirtual);
        case kAudioDevicePropertyClockDomain: VALUE(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive: VALUE(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: {
            pthread_mutex_lock(&lock);
            const UInt32 running = clockOf(object)->users > 0;
            pthread_mutex_unlock(&lock);
            VALUE(UInt32, running);
        }
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: VALUE(UInt32, side);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: VALUE(UInt32, side && !mic);
        case kAudioDevicePropertyLatency: VALUE(UInt32, !side ? 0 : mic ? kMicDelay : screen ? kScreenDelay : kDelay);
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyIsHidden: VALUE(UInt32, 0);
        case kAudioDevicePropertyNominalSampleRate: VALUE(Float64, kRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: VALUE(AudioValueRange, (AudioValueRange){kRate, kRate});
        case kAudioDevicePropertyZeroTimeStampPeriod: VALUE(UInt32, kPeriod);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            typedef struct { UInt32 left, right; } Pair;
            VALUE(Pair, (Pair){1, 2});
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            typedef struct { AudioChannelLayoutTag tag; UInt32 bitmap, count; AudioChannelDescription channels[2]; } Layout;
            VALUE(Layout, (Layout){kAudioChannelLayoutTag_UseChannelDescriptions, 0, 2,
                                   {{.mChannelLabel = kAudioChannelLabel_Left}, {.mChannelLabel = kAudioChannelLabel_Right}}});
        }
        }
        break;
    case kStream:
    case kMicStream:
    case kScreenStream:
        switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass: VALUE(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: VALUE(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: VALUE(AudioObjectID, mic ? kMic : screen ? kScreen : kDevice);
        case kAudioObjectPropertyOwnedObjects: LIST();
        case kAudioStreamPropertyIsActive: VALUE(UInt32, 1);
        case kAudioStreamPropertyDirection: VALUE(UInt32, mic);
        case kAudioStreamPropertyTerminalType: VALUE(UInt32, mic ? kAudioStreamTerminalTypeMicrophone : screen ? kAudioStreamTerminalTypeHDMI : kAudioStreamTerminalTypeSpeaker);
        case kAudioStreamPropertyStartingChannel: VALUE(UInt32, 1);
        case kAudioStreamPropertyLatency: VALUE(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: VALUE(AudioStreamBasicDescription, kFormat);
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            VALUE(AudioStreamRangedDescription, (AudioStreamRangedDescription){kFormat, {kRate, kRate}});
        }
        break;
    case kVolume:
    case kMute: {
        pthread_mutex_lock(&lock);
        const Float32 volume = level.volume;
        const UInt32 mute = level.mute;
        pthread_mutex_unlock(&lock);
        switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass: VALUE(AudioClassID, object == kVolume ? kAudioLevelControlClassID : kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass: VALUE(AudioClassID, object == kVolume ? kAudioVolumeControlClassID : kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner: VALUE(AudioObjectID, kDevice);
        case kAudioObjectPropertyOwnedObjects: LIST();
        case kAudioControlPropertyScope: VALUE(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: VALUE(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        }
        if (object == kMute) {
            if (address->mSelector == kAudioBooleanControlPropertyValue) VALUE(UInt32, mute);
            break;
        }
        switch (address->mSelector) {
        case kAudioLevelControlPropertyScalarValue: VALUE(Float32, volume);
        case kAudioLevelControlPropertyDecibelValue: VALUE(Float32, toDb(volume));
        case kAudioLevelControlPropertyDecibelRange: VALUE(AudioValueRange, (AudioValueRange){kLeastDb, 0});
        // The value to convert comes in `out`.
        case kAudioLevelControlPropertyConvertScalarToDecibels: VALUE(Float32, toDb(*(Float32 *)out));
        case kAudioLevelControlPropertyConvertDecibelsToScalar: VALUE(Float32, toScalar(*(Float32 *)out));
        }
        break;
    }
    default: return kAudioHardwareBadObjectError;
    }
    return kAudioHardwareUnknownPropertyError;
}

static bool settable(AudioObjectID object, const AudioObjectPropertyAddress *address)
{
    switch (address->mSelector) {
    case kAudioDevicePropertyNominalSampleRate: return clockOf(object) != NULL;
    case kAudioStreamPropertyIsActive:
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat: return object == kStream || object == kMicStream || object == kScreenStream;
    case kAudioLevelControlPropertyScalarValue:
    case kAudioLevelControlPropertyDecibelValue: return object == kVolume;
    case kAudioBooleanControlPropertyValue: return object == kMute;
    }
    return false;
}

static Boolean HasProperty(AudioServerPlugInDriverRef self, AudioObjectID object, pid_t pid, const AudioObjectPropertyAddress *address)
{
    (void)self; (void)pid;
    UInt32 size;
    return address && !property(object, address, 0, NULL, 0, &size, NULL);
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef self, AudioObjectID object, pid_t pid, const AudioObjectPropertyAddress *address, Boolean *out)
{
    (void)self; (void)pid;
    if (!address || !out) return kAudioHardwareIllegalOperationError;
    UInt32 size;
    const OSStatus status = property(object, address, 0, NULL, 0, &size, NULL);
    if (!status) *out = settable(object, address);
    return status;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef self, AudioObjectID object, pid_t pid, const AudioObjectPropertyAddress *address,
                                    UInt32 qualifierSize, const void *qualifier, UInt32 *size)
{
    (void)self; (void)pid;
    return address && size ? property(object, address, qualifierSize, qualifier, 0, size, NULL) : kAudioHardwareIllegalOperationError;
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef self, AudioObjectID object, pid_t pid, const AudioObjectPropertyAddress *address,
                                UInt32 qualifierSize, const void *qualifier, UInt32 room, UInt32 *size, void *out)
{
    (void)self; (void)pid;
    return address && size && out ? property(object, address, qualifierSize, qualifier, room, size, out) : kAudioHardwareIllegalOperationError;
}

// Saves the level in the background, once it has been left alone for 3 seconds. WriteToStorage waits for the drive, and calls that set
// the volume wait with it: Control Center then lost its volume display for good.
static const uint64_t kSaveAfter = 3 * NSEC_PER_SEC;

static void save(void *none)
{
    (void)none;
    const uint64_t rested = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - __atomic_load_n(&changedAt, __ATOMIC_SEQ_CST);
    if (rested < kSaveAfter) {
        dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kSaveAfter - rested)), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, save);
        return;
    }
    __atomic_store_n(&saving, false, __ATOMIC_SEQ_CST);
    pthread_mutex_lock(&lock);
    const Float32 kept = level.mute ? -1 - level.volume : level.volume;
    pthread_mutex_unlock(&lock);
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberFloat32Type, &kept);
    if (host && number) (*host).WriteToStorage(host, CFSTR("level"), number);
    if (number) CFRelease(number);
}

static void store(void)
{
    __atomic_store_n(&changedAt, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), __ATOMIC_SEQ_CST);
    if (__atomic_exchange_n(&saving, true, __ATOMIC_SEQ_CST)) return;
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)kSaveAfter), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, save);
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef self, AudioObjectID object, pid_t pid, const AudioObjectPropertyAddress *address,
                                UInt32 qualifierSize, const void *qualifier, UInt32 bytes, const void *data)
{
    (void)self; (void)pid;
    if (!address || !data) return kAudioHardwareIllegalOperationError;
    UInt32 size;
    const OSStatus status = property(object, address, qualifierSize, qualifier, 0, &size, NULL);
    if (status) return status;
    if (!settable(object, address)) return kAudioHardwareUnsupportedOperationError;
    if (bytes != size) return kAudioHardwareBadPropertySizeError;
    if (clockOf(object)) return *(const Float64 *)data == kRate ? kAudioHardwareNoError : kAudioHardwareIllegalOperationError;
    if (object == kStream || object == kMicStream || object == kScreenStream) {
        if (address->mSelector == kAudioStreamPropertyIsActive) return kAudioHardwareNoError;
        const AudioStreamBasicDescription *f = data;
        return f->mSampleRate == kRate && f->mFormatID == kFormat.mFormatID && f->mFormatFlags == kFormat.mFormatFlags &&
            f->mChannelsPerFrame == 2 && f->mBitsPerChannel == 32 ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
    }
    pthread_mutex_lock(&lock);
    bool changed;
    if (object == kMute) {
        const UInt32 mute = *(const UInt32 *)data != 0;
        changed = mute != level.mute;
        level.mute = mute;
    } else {
        const Float32 given = *(const Float32 *)data;
        const Float32 volume = address->mSelector == kAudioLevelControlPropertyScalarValue ? clamp(given, 0, 1) : toScalar(given);
        changed = volume != level.volume;
        level.volume = volume;
    }
    pthread_mutex_unlock(&lock);
    if (!changed) return kAudioHardwareNoError;
    store();
    const AudioObjectPropertyAddress moved[] = {
        {object == kMute ? kAudioBooleanControlPropertyValue : kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}};
    if (host) (*host).PropertiesChanged(host, object, object == kMute ? 1 : 2, moved);
    return kAudioHardwareNoError;
}

static OSStatus StartIO(AudioServerPlugInDriverRef self, AudioObjectID device, UInt32 client)
{
    (void)self; (void)client;
    Clock *const clock = clockOf(device);
    if (!clock) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&doorLock);
    if (!clock->users) (device == kMic ? listen : device == kScreen ? show : run)();
    pthread_mutex_lock(&lock);
    if (!clock->users++) { clock->since = mach_absolute_time(); clock->periods = 0; }
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&doorLock);
    return kAudioHardwareNoError;
}

static OSStatus StopIO(AudioServerPlugInDriverRef self, AudioObjectID device, UInt32 client)
{
    (void)self; (void)client;
    Clock *const clock = clockOf(device);
    if (!clock) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&doorLock);
    pthread_mutex_lock(&lock);
    const bool last = clock->users && !--clock->users;
    pthread_mutex_unlock(&lock);
    if (last) (device == kMic ? unlisten : device == kScreen ? unshow : rest)();
    pthread_mutex_unlock(&doorLock);
    return kAudioHardwareNoError;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef self, AudioObjectID device, UInt32 client, Float64 *sample, UInt64 *hostTime, UInt64 *seed)
{
    (void)self; (void)client;
    Clock *const clock = clockOf(device);
    if (!clock) return kAudioHardwareBadObjectError;
    const Float64 ticks = ticksPerFrame * kPeriod;
    pthread_mutex_lock(&lock);
    const UInt64 passed = (UInt64)((Float64)(mach_absolute_time() - clock->since) / ticks);
    if (passed > clock->periods) clock->periods = passed;
    *sample = (Float64)clock->periods * kPeriod;
    *hostTime = clock->since + (UInt64)((Float64)clock->periods * ticks);
    *seed = 1;
    pthread_mutex_unlock(&lock);
    return kAudioHardwareNoError;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef self, AudioObjectID device, UInt32 client, UInt32 operation, Boolean *will, Boolean *inPlace)
{
    (void)self; (void)client;
    if (!clockOf(device)) return kAudioHardwareBadObjectError;
    if (will) *will = operation == (device == kMic ? kAudioServerPlugInIOOperationReadInput : kAudioServerPlugInIOOperationWriteMix);
    if (inPlace) *inPlace = true;
    return kAudioHardwareNoError;
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef self, AudioObjectID device, AudioObjectID stream, UInt32 client, UInt32 operation, UInt32 frames,
                              const AudioServerPlugInIOCycleInfo *cycle, void *samples, void *second)
{
    (void)self; (void)client; (void)cycle; (void)second;
    if (device == kMic && stream == kMicStream) {
        if (operation == kAudioServerPlugInIOOperationReadInput && samples) hear(samples, frames);
        return kAudioHardwareNoError;
    }
    if (device == kScreen && stream == kScreenStream) {
        if (operation == kAudioServerPlugInIOOperationWriteMix && samples) playToScreen(samples, frames);
        return kAudioHardwareNoError;
    }
    if (device != kDevice || stream != kStream) return kAudioHardwareBadObjectError;
    if (operation == kAudioServerPlugInIOOperationWriteMix && samples) play(samples, frames);
    return kAudioHardwareNoError;
}

static OSStatus AroundIOOperation(AudioServerPlugInDriverRef self, AudioObjectID device, UInt32 client, UInt32 operation, UInt32 frames,
                                  const AudioServerPlugInIOCycleInfo *cycle)
{
    (void)self; (void)client; (void)operation; (void)frames; (void)cycle;
    return clockOf(device) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

static OSStatus Initialize(AudioServerPlugInDriverRef self, AudioServerPlugInHostRef given)
{
    (void)self;
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    ticksPerFrame = 1e9 * base.denom / base.numer / kRate;
    host = given;
    CFPropertyListRef kept = NULL;
    Float32 value;
    if (host && !(*host).CopyFromStorage(host, CFSTR("level"), &kept) && kept) {
        if (CFGetTypeID(kept) == CFNumberGetTypeID() && CFNumberGetValue(kept, kCFNumberFloat32Type, &value)) {
            level.mute = value < 0;
            level.volume = clamp(value < 0 ? -1 - value : value, 0, 1);
        }
        CFRelease(kept);
    }
    // Not from here, as macOS waits for this call.
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, watchKernel);
    return kAudioHardwareNoError;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef self, CFDictionaryRef description, const AudioServerPlugInClientInfo *client, AudioObjectID *out)
{
    (void)self; (void)description; (void)client; (void)out;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus DestroyDevice(AudioServerPlugInDriverRef self, AudioObjectID device)
{
    (void)self; (void)device;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus DeviceClient(AudioServerPlugInDriverRef self, AudioObjectID device, const AudioServerPlugInClientInfo *client)
{
    (void)self; (void)client;
    return clockOf(device) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}
static OSStatus ConfigurationChange(AudioServerPlugInDriverRef self, AudioObjectID device, UInt64 action, void *info)
{
    (void)self; (void)action; (void)info;
    return clockOf(device) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

static HRESULT QueryInterface(void *self, REFIID wanted, LPVOID *out);
static ULONG Hold(void *self) { (void)self; return 1; }      // there is one, and it stays

static AudioServerPlugInDriverInterface interface = {
    NULL, QueryInterface, Hold, Hold, Initialize, CreateDevice, DestroyDevice, DeviceClient, DeviceClient, ConfigurationChange, ConfigurationChange,
    HasProperty, IsPropertySettable, GetPropertyDataSize, GetPropertyData, SetPropertyData, StartIO, StopIO, GetZeroTimeStamp, WillDoIOOperation,
    AroundIOOperation, DoIOOperation, AroundIOOperation};
static AudioServerPlugInDriverInterface *interfacePointer = &interface;

static HRESULT QueryInterface(void *self, REFIID wanted, LPVOID *out)
{
    (void)self;
    if (!out) return E_POINTER;
    *out = NULL;
    CFUUIDRef uuid = CFUUIDCreateFromUUIDBytes(NULL, wanted);
    if (!uuid) return E_NOINTERFACE;
    if (CFEqual(uuid, IUnknownUUID) || CFEqual(uuid, kAudioServerPlugInDriverInterfaceUUID)) *out = &interfacePointer;
    CFRelease(uuid);
    return *out ? S_OK : E_NOINTERFACE;
}

// Info.plist names it.
__attribute__((visibility("default"))) void *A14OutputCreate(CFAllocatorRef allocator, CFUUIDRef type)
{
    (void)allocator;
    return CFEqual(type, kAudioServerPlugInTypeUUID) ? &interfacePointer : NULL;
}
