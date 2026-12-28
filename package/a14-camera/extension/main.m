// SPDX-License-Identifier: GPL-2.0-only
// The laptop's camera for macOS's apps: a CoreMediaIO camera extension, the same kind of program as Apple's own for USB cameras.
// It owns no hardware. While an app wants pictures it holds the kernel's camera service (package/a14-camera) open, which switches the
// sensor and its light on, copies each finished colour picture into a pixel buffer and hands it on. When the last app stops, or this
// program ends for any reason, the kernel switches sensor and light off.
// It writes no picture anywhere but into the buffers it hands on, and logs counts only.
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <mach/mach.h>
#import <mach/mach_time.h>
#import <os/log.h>
#include "../A14CamShare.h"

static os_log_t gLog;

@interface A14Stream : NSObject <CMIOExtensionStreamSource>
@property(atomic, strong) CMIOExtensionStream *stream;
@end

@implementation A14Stream {
    CMIOExtensionStreamFormat *_format;
    CMFormatDescriptionRef _description;
    CVPixelBufferPoolRef _pool;
    io_connect_t _camera;
    const uint8_t *_pictures;
    mach_vm_size_t _mapped;
    BOOL _running;
    dispatch_queue_t _queue;
    uint64_t _sent;
}

- (instancetype)init {
    if (!(self = [super init])) return nil;
    CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCVPixelFormatType_32BGRA, kA14CameraWidth, kA14CameraHeight, NULL, &_description);
    const CMTime frame = CMTimeMake(1, kA14CameraPerSecond);
    _format = [[CMIOExtensionStreamFormat alloc] initWithFormatDescription:_description maxFrameDuration:frame minFrameDuration:frame validFrameDurations:nil];
    NSDictionary *wanted = @{
        (id)kCVPixelBufferWidthKey: @(kA14CameraWidth), (id)kCVPixelBufferHeightKey: @(kA14CameraHeight),
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA), (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL, (__bridge CFDictionaryRef)wanted, &_pool);
    _queue = dispatch_queue_create("a14-camera-pictures", DISPATCH_QUEUE_SERIAL);
    return self;
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats { return @[_format]; }
- (NSSet<CMIOExtensionProperty> *)availableProperties {
    return [NSSet setWithObjects:CMIOExtensionPropertyStreamActiveFormatIndex, CMIOExtensionPropertyStreamFrameDuration, nil];
}
- (CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)outError {
    CMIOExtensionStreamProperties *answer = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) answer.activeFormatIndex = @0;
    if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration]) {
        answer.frameDuration = CFBridgingRelease(CMTimeCopyAsDictionary(CMTimeMake(1, kA14CameraPerSecond), kCFAllocatorDefault));
    }
    return answer;
}
- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties error:(NSError **)outError { return YES; }   // one format, one rate
- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client { return YES; }     // the system has asked the user before it gets here

- (BOOL)fail:(NSError **)outError code:(kern_return_t)code {
    if (outError) *outError = [NSError errorWithDomain:NSMachErrorDomain code:code userInfo:nil];
    return NO;
}

// Closing the connection is what switches the camera off, whatever state it is in.
- (void)close {
    if (_pictures && _camera) IOConnectUnmapMemory64(_camera, 0, mach_task_self(), (mach_vm_address_t)_pictures);
    _pictures = NULL;
    if (_camera) IOServiceClose(_camera);
    _camera = IO_OBJECT_NULL;
}

- (BOOL)startStreamAndReturnError:(NSError **)outError {
    @synchronized (self) {
        if (_running) return YES;
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(A14_CAMERA_SERVICE));
        if (!service) return [self fail:outError code:kIOReturnNoDevice];
        kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, &_camera);
        IOObjectRelease(service);
        if (result != KERN_SUCCESS) { _camera = IO_OBJECT_NULL; return [self fail:outError code:result]; }
        mach_vm_address_t at = 0;
        result = IOConnectMapMemory64(_camera, 0, mach_task_self(), &at, &_mapped, kIOMapAnywhere | kIOMapReadOnly);
        if (result == KERN_SUCCESS && _mapped < kA14CameraMemoryBytes) result = kIOReturnNoMemory;
        if (result == KERN_SUCCESS) {
            _pictures = (const uint8_t *)at;
            result = IOConnectCallScalarMethod(_camera, kA14CameraStart, NULL, 0, NULL, NULL);
        }
        os_log(gLog, "camera start: %x", result);
        if (result != KERN_SUCCESS) { [self close]; return [self fail:outError code:result]; }
        _running = YES;
        _sent = 0;
        dispatch_async(_queue, ^{ [self pictures]; });
        return YES;
    }
}

- (BOOL)stopStreamAndReturnError:(NSError **)outError {
    @synchronized (self) {
        if (!_running) return YES;
        _running = NO;
        if (_camera) IOConnectCallScalarMethod(_camera, kA14CameraStop, NULL, 0, NULL, NULL);    // sensor and light off now
    }
    dispatch_sync(_queue, ^{});     // the loop has seen it
    @synchronized (self) {
        if (!_running) [self close];
        os_log(gLog, "camera stop after %llu pictures", _sent);
    }
    return YES;
}

- (void)pictures {
    uint64_t seen = 0;
    unsigned misses = 0;
    while (_running) {
        uint64_t in = seen, out[2] = {0, 0};
        uint32_t count = 2;
        const kern_return_t result = IOConnectCallScalarMethod(_camera, kA14CameraNext, &in, 1, out, &count);
        if (result != KERN_SUCCESS || count != 2 || out[1] > 1) {
            // No picture in time. A camera that has gone quiet for three seconds is given up, so that the light does not stay on for nothing.
            if (result != kIOReturnTimeout || ++misses > 12) {
                os_log(gLog, "camera lost: %x", result);
                @synchronized (self) { _running = NO; [self close]; }
                return;
            }
            continue;
        }
        misses = 0;
        seen = out[0];
        CVPixelBufferRef buffer = NULL;
        if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, _pool, &buffer) != kCVReturnSuccess) continue;
        CVPixelBufferLockBaseAddress(buffer, 0);
        const uint8_t *from = _pictures + out[1] * kA14CameraPlaceBytes;
        uint8_t *to = CVPixelBufferGetBaseAddress(buffer);
        const size_t stride = CVPixelBufferGetBytesPerRow(buffer);
        for (uint32_t y = 0; y < kA14CameraHeight; ++y) memcpy(to + y * stride, from + y * kA14CameraWidth * 4, kA14CameraWidth * 4);
        CVPixelBufferUnlockBaseAddress(buffer, 0);
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        CMSampleTimingInfo timing = {CMTimeMake(1, kA14CameraPerSecond), CMTimeMake((int64_t)now, 1000000000), kCMTimeInvalid};
        CMSampleBufferRef sample = NULL;
        if (CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, buffer, _description, &timing, &sample) == noErr) {
            [self.stream sendSampleBuffer:sample discontinuity:CMIOExtensionStreamDiscontinuityFlagNone hostTimeInNanoseconds:now];
            CFRelease(sample);
            ++_sent;
        }
        CVPixelBufferRelease(buffer);
    }
}
@end

@interface A14Device : NSObject <CMIOExtensionDeviceSource>
@end
@implementation A14Device
- (NSSet<CMIOExtensionProperty> *)availableProperties { return [NSSet setWithObjects:CMIOExtensionPropertyDeviceTransportType, CMIOExtensionPropertyDeviceModel, nil]; }
- (CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)outError {
    CMIOExtensionDeviceProperties *answer = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) answer.transportType = @(0x626c746eu);     // 'bltn': built in
    if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) answer.model = @"OV02C10";
    return answer;
}
- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError **)outError { return YES; }
@end

@interface A14Provider : NSObject <CMIOExtensionProviderSource>
@end
@implementation A14Provider
- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError **)outError { return YES; }
- (void)disconnectClient:(CMIOExtensionClient *)client {}
- (NSSet<CMIOExtensionProperty> *)availableProperties { return [NSSet setWithObjects:CMIOExtensionPropertyProviderManufacturer, CMIOExtensionPropertyProviderName, nil]; }
- (CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)outError {
    CMIOExtensionProviderProperties *answer = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) answer.manufacturer = @"UniXNU";
    if ([properties containsObject:CMIOExtensionPropertyProviderName]) answer.name = @"Zenbook A14 camera";
    return answer;
}
- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError **)outError { return YES; }
@end

int main(void) {
    @autoreleasepool {
        gLog = os_log_create("org.unixnu.a14.camera", "extension");
        static A14Provider *providerSource;
        static A14Device *deviceSource;
        static A14Stream *streamSource;
        providerSource = [A14Provider new];
        deviceSource = [A14Device new];
        streamSource = [A14Stream new];
        CMIOExtensionProvider *provider = [CMIOExtensionProvider providerWithSource:providerSource clientQueue:nil];
        // Fixed names, so that apps remember the camera from one start to the next.
        CMIOExtensionDevice *device = [[CMIOExtensionDevice alloc] initWithLocalizedName:@"Zenbook Camera"
            deviceID:[[NSUUID alloc] initWithUUIDString:@"5A14CA00-0001-4000-8000-0000A14CA001"] legacyDeviceID:nil source:deviceSource];
        CMIOExtensionStream *stream = [[CMIOExtensionStream alloc] initWithLocalizedName:@"Zenbook Camera"
            streamID:[[NSUUID alloc] initWithUUIDString:@"5A14CA00-0002-4000-8000-0000A14CA002"] direction:CMIOExtensionStreamDirectionSource
            clockType:CMIOExtensionStreamClockTypeHostTime source:streamSource];
        streamSource.stream = stream;
        NSError *error = nil;
        if (![device addStream:stream error:&error] || ![provider addDevice:device error:&error]) {
            os_log_error(gLog, "no camera device: %{public}@", error);
            return 1;
        }
        [CMIOExtensionProvider startServiceWithProvider:provider];
        CFRunLoopRun();
    }
    return 0;
}
