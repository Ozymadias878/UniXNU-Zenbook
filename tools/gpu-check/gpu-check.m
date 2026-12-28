// SPDX-License-Identifier: BSD-2-Clause-Patent
// Draws what windows are made of on the GPU and compares every pixel with the value it must have: a smooth gradient, the same enlarged
// through a texture filter, and a soft shadow blended over it, first directly and then by way of a transparent layer. Prints one line per format. The emulator has no GPU, so this runs on the
// laptop after the login, once per setting of the driver (session.sh in tools/make-account-addon.py):
//   NATIVE_METAL_DISABLE_UBWC=0|1          compressed render targets, or not
//   NATIVE_METAL_X145_TP_FLAG_HINT=0|1     how the texture units read the flags of compressed surfaces
// It also fills the mip levels of a shared depth and stencil texture one from another, as the sky in Weather does, and reads them back.
// Core Image draws a white square with a black shadow next to those: Safari uses it for the CSS filter that YouTube puts on its buttons.
// With the argument "gl" it reads depths back through OpenGL instead, which is how Chess finds the square under the pointer, and with
// "modes" it lists the display modes that macOS offers.
#define GL_SILENCE_DEPRECATION
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreImage/CoreImage.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl.h>
#import <OpenGL/glext.h>

static NSString *const kSource = @"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct V { float4 at [[position]]; };\n"
"vertex V corner(uint i [[vertex_id]]) { return { float4(i == 1 ? 3.0 : -1.0, i == 2 ? 3.0 : -1.0, 0, 1) }; }\n"
"fragment float4 gradient(V v [[stage_in]], constant float2 &size [[buffer(0)]]) {\n"
"    float2 p = v.at.xy / size; return float4(p.x, p.y, (p.x + p.y) * 0.5, 1);\n"
"}\n"
"fragment float4 enlarge(V v [[stage_in]], constant float2 &size [[buffer(0)]], texture2d<float> t [[texture(0)]]) {\n"
"    constexpr sampler s(filter::linear, address::clamp_to_edge); return t.sample(s, v.at.xy / size);\n"
"}\n"
"fragment half4 shadow(V v [[stage_in]], constant float2 &size [[buffer(0)]]) {\n"
"    float2 d = (v.at.xy / size - 0.5) * 2; return half4(0, 0, 0, half(saturate(1 - dot(d, d)) * 0.5));\n"
"}\n";

// On its own, so that trouble with it leaves the other checks alone.
// One library each: the compiler crashed on them when they were in one, and the step names the one it is at.
#define DEPTH_COMMON @"#include <metal_stdlib>\n" "using namespace metal;\n" "struct V { float4 at [[position]]; };\n" "struct D { float depth [[depth(any)]]; };\n"
static NSString *const kDepthSources[][2] = {
    {@"corner", DEPTH_COMMON "vertex V corner(uint i [[vertex_id]]) {\n"
        "    V v; v.at = float4(i == 1 ? 3.0 : -1.0, i == 2 ? 3.0 : -1.0, 0.0, 1.0); return v;\n}\n"},
    {@"one", DEPTH_COMMON "fragment float4 one(V v [[stage_in]]) { return float4(1.0); }\n"},
    {@"depthFirst", DEPTH_COMMON "fragment D depthFirst(V v [[stage_in]]) {\n"
        "    float2 p = floor(v.at.xy); D d; d.depth = 0.125 + (p.x + 2.0 * p.y) / 8192.0; return d;\n}\n"},
    {@"depthNext", DEPTH_COMMON "fragment D depthNext(V v [[stage_in]], depth2d<float, access::read> t [[texture(0)]]) {\n"
        "    uint2 p = uint2(v.at.xy) * 2; D d; d.depth = t.read(p) + 0.0625; return d;\n}\n"},
    {@"depthRead", DEPTH_COMMON "fragment float4 depthRead(V v [[stage_in]], constant uint &level [[buffer(0)]], depth2d<float, access::read> t [[texture(0)]]) {\n"
        "    uint2 p = uint2(v.at.xy); float d = t.read(p, level); return float4(d, 0.0, 0.0, 1.0);\n}\n"}};

// What WindowServer draws its layers in (RGB10A8_2P_XR10; not in the SDK). The driver keeps it as BGRA8.
static const MTLPixelFormat kLayer = (MTLPixelFormat)550;
static const NSUInteger kWidth = 640, kHeight = 480;

static float component(const uint8_t *row, MTLPixelFormat format, NSUInteger x, unsigned c)
{
    if (format == MTLPixelFormatRGBA16Float) return (float)((const __fp16 *)row)[4 * x + c];
    if (format == MTLPixelFormatBGR10A2Unorm) return (((const uint32_t *)row)[x] >> (20 - 10 * c) & 1023) / 1023.f;
    return row[4 * x + 2 - c] / 255.f;
}

@interface Check : NSObject
@end

@implementation Check {
    id<MTLDevice> _device;
    id<MTLCommandQueue> _queue;
    id<MTLLibrary> _library;
    MTLPixelFormat _format;
    NSMutableString *_line;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device library:(id<MTLLibrary>)library format:(MTLPixelFormat)format {
    if ((self = [super init])) {
        _device = device; _queue = [device newCommandQueue]; _library = library; _format = format; _line = [NSMutableString string];
    }
    return self;
}

- (id<MTLRenderPipelineState>)pipeline:(NSString *)fragment blend:(BOOL)blend {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [_library newFunctionWithName:@"corner"];
    d.fragmentFunction = [_library newFunctionWithName:fragment];
    d.colorAttachments[0].pixelFormat = _format;
    if (blend) {
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationRGBBlendFactor = d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    }
    NSError *error = nil;
    id<MTLRenderPipelineState> state = [_device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!state) [_line appendFormat:@" %@: no pipeline (%@)", fragment, error.localizedDescription];
    return state;
}

- (id<MTLTexture>)target:(NSUInteger)width height:(NSUInteger)height {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:_format width:width height:height mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    return [_device newTextureWithDescriptor:d];
}

- (void)draw:(id<MTLCommandBuffer>)commands into:(id<MTLTexture>)target from:(id<MTLTexture>)source with:(id<MTLRenderPipelineState>)state clear:(BOOL)clear {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    const float size[2] = {(float)target.width, (float)target.height};
    [encoder setRenderPipelineState:state];
    [encoder setFragmentBytes:size length:sizeof size atIndex:0];
    if (source) [encoder setFragmentTexture:source atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
}

// want: the red, green and blue of the pixel at x, y, both from 0 to 1.
- (void)compare:(NSString *)name texture:(id<MTLTexture>)texture tolerance:(float)tolerance want:(void (^)(float, float, float *))want {
    const NSUInteger width = texture.width, height = texture.height, bytes = _format == MTLPixelFormatRGBA16Float ? 8 : 4, pitch = width * bytes;
    id<MTLBuffer> buffer = [_device newBufferWithLength:pitch * height options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> commands = [_queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                 toBuffer:buffer destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:pitch * height];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.error || !buffer) { [_line appendFormat:@" %@: %@", name, commands.error.localizedDescription ?: @"no buffer"]; return; }
    NSUInteger wrong = 0, firstX = 0, firstY = 0;
    float worst = 0;
    for (NSUInteger y = 0; y < height; ++y)
        for (NSUInteger x = 0; x < width; ++x) {
            float rgb[3], off = 0;
            want((x + .5f) / width, (y + .5f) / height, rgb);
            for (unsigned c = 0; c < 3; ++c) off = MAX(off, fabsf(component((const uint8_t *)buffer.contents + y * pitch, _format, x, c) - rgb[c]));
            worst = MAX(worst, off);
            if (!(off <= tolerance) && !wrong++) { firstX = x; firstY = y; }
        }
    [_line appendFormat:@" %@ wrong=%lu worst=%.1f/255", name, (unsigned long)wrong, worst * 255];
    if (wrong) [_line appendFormat:@" first=%lu,%lu", (unsigned long)firstX, (unsigned long)firstY];
}

- (NSString *)run {
    id<MTLRenderPipelineState> gradient = [self pipeline:@"gradient" blend:NO], enlarge = [self pipeline:@"enlarge" blend:NO], shadow = [self pipeline:@"shadow" blend:YES], cover = [self pipeline:@"enlarge" blend:YES];
    id<MTLTexture> small = [self target:kWidth height:kHeight], large = [self target:3 * kWidth height:2 * kHeight], layer = [self target:3 * kWidth height:2 * kHeight];
    if (!gradient || !enlarge || !shadow || !cover || !small || !large || !layer) return [_line stringByAppendingString:@" FAIL"];
    id<MTLCommandBuffer> commands = [_queue commandBuffer];
    [self draw:commands into:small from:nil with:gradient clear:YES];
    [self draw:commands into:large from:small with:enlarge clear:YES];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.error) return [_line stringByAppendingFormat:@" draw: %@", commands.error.localizedDescription];
    const float step = 1.6f / 255;
    [self compare:@"gradient" texture:small tolerance:step want:^(float x, float y, float *rgb) { rgb[0] = x; rgb[1] = y; rgb[2] = (x + y) / 2; }];
    // Clamping changes the outermost half pixel of the small texture.
    [self compare:@"enlarged" texture:large tolerance:step want:^(float x, float y, float *rgb) {
        x = MIN(MAX(x, .5f / kWidth), 1 - .5f / kWidth); y = MIN(MAX(y, .5f / kHeight), 1 - .5f / kHeight);
        rgb[0] = x; rgb[1] = y; rgb[2] = (x + y) / 2;
    }];
    commands = [_queue commandBuffer];
    [self draw:commands into:large from:nil with:gradient clear:NO];
    [self draw:commands into:large from:nil with:shadow clear:NO];
    [commands commit];
    [commands waitUntilCompleted];
    void (^shaded)(float, float, float *) = ^(float x, float y, float *rgb) {
        const float dx = 2 * x - 1, dy = 2 * y - 1, keep = 1 - MAX(0, 1 - dx * dx - dy * dy) * .5f;
        rgb[0] = x * keep; rgb[1] = y * keep; rgb[2] = (x + y) / 2 * keep;
    };
    [self compare:@"shadow" texture:large tolerance:1.5f * step want:shaded];
    if (_format == MTLPixelFormatBGR10A2Unorm) return _line;   // 2 bits of alpha cannot hold a shadow
    commands = [_queue commandBuffer];
    [self draw:commands into:layer from:nil with:shadow clear:YES];
    [self draw:commands into:large from:nil with:gradient clear:NO];
    [self draw:commands into:large from:layer with:cover clear:NO];
    [commands commit];
    [commands waitUntilCompleted];
    [self compare:@"layer" texture:large tolerance:1.5f * step want:shaded];
    return _line;
}
@end

// A white picture of Photo Booth's size, blurred so that the GPU has some milliseconds of work, taken out as Photo Booth does it. Rows that
// are not white were copied before the GPU had drawn them (black upper parts of two photos, a14-usb-65).
static NSString *checkPictures(id<MTLDevice> device)
{
    const size_t width = 1440, height = 960;
    CIContext *context = [CIContext contextWithMTLDevice:device];
    NSMutableData *white = [NSMutableData dataWithLength:width * height * 4];
    memset(white.mutableBytes, 255, white.length);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CIImage *source = [CIImage imageWithBitmapData:white bytesPerRow:width * 4 size:CGSizeMake(width, height) format:kCIFormatRGBA8 colorSpace:space];
    if (!context || !source) { CGColorSpaceRelease(space); return @" could not start"; }
    const CGRect all = CGRectMake(0, 0, width, height);
    NSMutableString *line = [NSMutableString string];
    // One thread, then two that share the context.
    for (int threads = 1; threads <= 2; ++threads) {
        const int rounds = 12;
        __block _Atomic int missing = 0, incomplete = 0;
        __block _Atomic long worst = 0, slowest = 0;
        dispatch_apply(threads, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t thread) {
            for (int round = 0; round < rounds; ++round) @autoreleasepool {
                CIImage *image = [[[source imageByClampingToExtent] imageByApplyingGaussianBlurWithSigma:20 + round + thread] imageByCroppingToRect:all];
                const CFAbsoluteTime began = CFAbsoluteTimeGetCurrent();
                CGImageRef picture = [context createCGImage:image fromRect:all];
                CFDataRef pixels = picture ? CGDataProviderCopyData(CGImageGetDataProvider(picture)) : NULL;
                const long took = (long)((CFAbsoluteTimeGetCurrent() - began) * 1e6);
                if (took > slowest) slowest = took;
                if (!pixels || CGImageGetBitsPerPixel(picture) != 32) ++missing;
                else {
                    const size_t row = CGImageGetBytesPerRow(picture);
                    long bad = 0;
                    for (size_t y = 0; y < height; ++y)
                        for (size_t x = 0; x < width; x += 16)
                            if (CFDataGetBytePtr(pixels)[y * row + x * 4 + 1] < 250) { ++bad; break; }
                    if (bad) ++incomplete;
                    if (bad > worst) worst = bad;
                }
                if (pixels) CFRelease(pixels);
                if (picture) CGImageRelease(picture);
            }
        });
        [line appendFormat:@" threads=%d pictures=%d missing=%d incomplete=%d worst=%ld rows slowest=%ld us;", threads, threads * rounds, missing, incomplete,
            worst, slowest];
    }
    CGColorSpaceRelease(space);
    return line;
}

// What the depth check is doing, for the crash report below.
// The same white picture drawn into an IOSurface, which is locked and copied while the GPU may still draw, as QuartzCore does for a picture
// that a program saves. The lock has to wait for the GPU (package/yoga-usb/A14SurfaceLock.h).
static NSString *checkLock(id<MTLDevice> device)
{
    const size_t width = 1440, height = 960;
    CIContext *context = [CIContext contextWithMTLDevice:device];
    CIImage *white = [[CIImage imageWithColor:CIColor.whiteColor] imageByCroppingToRect:CGRectMake(0, 0, width, height)];
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height),
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((unsigned)'BGRA')});
    if (!context || !white || !surface) return @" could not start";
    const size_t row = IOSurfaceGetBytesPerRow(surface);
    NSMutableData *copy = [NSMutableData dataWithLength:row * height];
    const int rounds = 12;
    int missing = 0, incomplete = 0;
    long worst = 0, slowest = 0;
    for (int round = 0; round < rounds; ++round) @autoreleasepool {
        CIImage *image = [[[white imageByClampingToExtent] imageByApplyingGaussianBlurWithSigma:20 + round]
            imageByCroppingToRect:CGRectMake(0, 0, width, height)];
        IOSurfaceLock(surface, 0, NULL);
        memset(IOSurfaceGetBaseAddress(surface), 0, row * height);
        IOSurfaceUnlock(surface, 0, NULL);
        CIRenderDestination *to = [[CIRenderDestination alloc] initWithIOSurface:(__bridge IOSurface *)surface];
        CIRenderTask *task = to ? [context startTaskToRender:image toDestination:to error:NULL] : nil;
        if (!task) { ++missing; continue; }
        const CFAbsoluteTime began = CFAbsoluteTimeGetCurrent();
        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
        const long took = (long)((CFAbsoluteTimeGetCurrent() - began) * 1e6);
        memcpy(copy.mutableBytes, IOSurfaceGetBaseAddress(surface), row * height);
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
        [task waitUntilCompletedAndReturnError:NULL];
        long bad = 0;
        for (size_t y = 0; y < height; ++y)
            for (size_t x = 0; x < width; x += 16)
                if (((const uint8_t *)copy.bytes)[y * row + x * 4 + 1] < 250) { ++bad; break; }
        if (bad) ++incomplete;
        if (bad > worst) worst = bad;
        if (took > slowest) slowest = took;
    }
    CFRelease(surface);
    return [NSString stringWithFormat:@" locked=%d missing=%d incomplete=%d worst=%ld rows, longest lock %ld us", rounds, missing, incomplete, worst, slowest];
}

// A white square from 16 to 48 of 80, whose blurred shadow lies 12 to the right and below it, once into a bitmap and once into an IOSurface.
static CVPixelBufferRef videoPicture(size_t width, size_t height, OSType format)
{
    CVPixelBufferRef buffer = NULL;
    NSDictionary *attributes = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (id)kCVPixelBufferMetalCompatibilityKey: @YES};
    if (CVPixelBufferCreate(NULL, width, height, format, (__bridge CFDictionaryRef)attributes, &buffer) != kCVReturnSuccess) return NULL;
    CVBufferSetAttachment(buffer, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(buffer, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(buffer, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    return buffer;
}

// Photo Booth records video by letting Core Image write each frame into a 4:2:0 picture. In a14-usb-65 the program for that was missing, the
// frames stayed empty, and an empty 4:2:0 picture is green. Here a light grey picture goes the same way and must arrive as light grey.
static NSString *checkVideo(id<MTLDevice> device)
{
    CIContext *context = [CIContext contextWithMTLDevice:device];
    NSMutableString *line = [NSMutableString string];
    const struct { size_t fromWidth, fromHeight; OSType from; size_t width, height; } runs[] = {
        {1280, 720, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1440, 960}, {1280, 720, kCVPixelFormatType_32BGRA, 1440, 960},
        {1920, 1080, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, 1280, 720}, {1440, 960, kCVPixelFormatType_32BGRA, 1440, 960}};
    for (unsigned i = 0; i < sizeof(runs) / sizeof(*runs); ++i) @autoreleasepool {
        const size_t width = runs[i].width, height = runs[i].height;
        CVPixelBufferRef from = videoPicture(runs[i].fromWidth, runs[i].fromHeight, runs[i].from);
        CVPixelBufferRef to = videoPicture(width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        if (!from || !to) { [line appendFormat:@" %zux%zu no buffer;", width, height]; if (from) CFRelease(from); if (to) CFRelease(to); continue; }
        CVPixelBufferLockBaseAddress(from, 0);
        if (CVPixelBufferIsPlanar(from)) {
            memset(CVPixelBufferGetBaseAddressOfPlane(from, 0), 180, CVPixelBufferGetBytesPerRowOfPlane(from, 0) * runs[i].fromHeight);
            memset(CVPixelBufferGetBaseAddressOfPlane(from, 1), 128, CVPixelBufferGetBytesPerRowOfPlane(from, 1) * (runs[i].fromHeight / 2));
        } else memset(CVPixelBufferGetBaseAddress(from), 190, CVPixelBufferGetBytesPerRow(from) * runs[i].fromHeight);
        CVPixelBufferUnlockBaseAddress(from, 0);
        // Mirrored and enlarged, as Photo Booth shows it.
        const CGFloat scale = MAX((CGFloat)width / runs[i].fromWidth, (CGFloat)height / runs[i].fromHeight);
        CIImage *image = [[CIImage imageWithCVPixelBuffer:from] imageByCroppingToRect:CGRectMake(0, 0, runs[i].fromWidth, runs[i].fromHeight)];
        image = [image imageByApplyingTransform:CGAffineTransformMake(-scale, 0, 0, scale, runs[i].fromWidth * scale, 0)];
        const CFAbsoluteTime began = CFAbsoluteTimeGetCurrent();
        [context render:image toCVPixelBuffer:to];
        const long took = (long)((CFAbsoluteTimeGetCurrent() - began) * 1e6);
        CVPixelBufferLockBaseAddress(to, kCVPixelBufferLock_ReadOnly);
        long empty = 0, strange = 0, colour = 0;
        const uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(to, 0), *chroma = CVPixelBufferGetBaseAddressOfPlane(to, 1);
        const size_t lumaRow = CVPixelBufferGetBytesPerRowOfPlane(to, 0), chromaRow = CVPixelBufferGetBytesPerRowOfPlane(to, 1);
        for (size_t y = 0; y < height; y += 8)
            for (size_t x = 0; x < width; x += 8) {
                const uint8_t l = luma[y * lumaRow + x];
                if (l == 0) ++empty; else if (l < 150 || l > 215) ++strange;
                const uint8_t *c = chroma + y / 2 * chromaRow + x / 2 * 2;
                if (c[0] < 124 || c[0] > 132 || c[1] < 124 || c[1] > 132) ++colour;
            }
        const uint8_t *middle = chroma + height / 4 * chromaRow + width / 4 * 2;
        [line appendFormat:@" %zux%zu from %s empty=%ld strange=%ld colour=%ld of %zu middle=%u/%u/%u %ld us;", width, height,
            CVPixelBufferIsPlanar(from) ? "420" : "BGRA", empty, strange, colour, (width / 8) * (height / 8), luma[height / 2 * lumaRow + width / 2],
            middle[0], middle[1], took];
        CVPixelBufferUnlockBaseAddress(to, kCVPixelBufferLock_ReadOnly);
        CFRelease(from);
        CFRelease(to);
    }
    return line;
}

static NSString *checkCoreImage(id<MTLDevice> device)
{
    const size_t size = 80;
    CIContext *context = [CIContext contextWithMTLDevice:device options:@{kCIContextWorkingColorSpace: NSNull.null}];
    CIImage *square = [[CIImage imageWithColor:CIColor.whiteColor] imageByCroppingToRect:CGRectMake(16, 32, 32, 32)];
    CIImage *shadow = [square imageByApplyingFilter:@"CIColorMatrix" withInputParameters:@{
        @"inputRVector": [CIVector vectorWithX:0 Y:0 Z:0 W:0], @"inputGVector": [CIVector vectorWithX:0 Y:0 Z:0 W:0],
        @"inputBVector": [CIVector vectorWithX:0 Y:0 Z:0 W:0], @"inputAVector": [CIVector vectorWithX:0 Y:0 Z:0 W:0.5]}];
    shadow = [[shadow imageByApplyingGaussianBlurWithSigma:2] imageByApplyingTransform:CGAffineTransformMakeTranslation(12, -12)];
    CIImage *image = [square imageByCompositingOverImage:shadow];
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(size), (id)kIOSurfaceHeight: @(size),
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((unsigned)'BGRA')});
    if (!context || !image || !surface) return @" could not start";
    NSMutableData *bitmap = [NSMutableData dataWithLength:size * size * 4];
    const CGRect all = CGRectMake(0, 0, size, size);
    [context render:image toBitmap:bitmap.mutableBytes rowBytes:size * 4 bounds:all format:kCIFormatBGRA8 colorSpace:nil];
    [context render:image toIOSurface:surface bounds:all colorSpace:nil];
    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
    const struct { const char *name; const uint8_t *bytes; size_t row; } results[] = {
        {"bitmap", bitmap.bytes, size * 4}, {"surface", IOSurfaceGetBaseAddress(surface), IOSurfaceGetBytesPerRow(surface)}};
    // Rows count from the top: the square's middle, the shadow's right part, and an empty corner.
    const struct { size_t x, y; uint8_t colour, alpha; } places[] = {{32, 32, 255, 255}, {54, 50, 0, 128}, {4, 4, 0, 0}};
    NSMutableString *line = [NSMutableString string];
    for (int i = 0; i < 2; ++i) {
        unsigned wrong = 0;
        [line appendFormat:@" %s", results[i].name];
        for (int k = 0; k < 3; ++k) {
            const uint8_t *pixel = results[i].bytes + places[k].y * results[i].row + places[k].x * 4;
            wrong += abs(pixel[1] - places[k].colour) > 3 || abs(pixel[3] - places[k].alpha) > 3;
            [line appendFormat:@" %u/%u", pixel[1], pixel[3]];
        }
        [line appendFormat:@" wrong=%u", wrong];
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    CFRelease(surface);
    return line;
}

static const char *volatile gStep = "the first checks";

// The log keeps what the program prints, but not macOS's crash reports.
static void crashed(int signal, siginfo_t *info, void *context)
{
    void *frames[24];
    const int count = backtrace(frames, 24);
    printf("A14 GPU check: signal %d at %p during %s\n", signal, info->si_addr, gStep);
    for (int i = 2; i < count; ++i) {
        Dl_info where = {0};
        const int known = dladdr(frames[i], &where);
        const char *file = known && where.dli_fname ? strrchr(where.dli_fname, '/') : NULL;
        printf("A14 GPU check: frame %d %s+%lx %s\n", i, file ? file + 1 : "?", known ? (unsigned long)frames[i] - (unsigned long)where.dli_fbase : (unsigned long)frames[i],
               known && where.dli_sname ? where.dli_sname : "");
    }
    fflush(stdout);
    _exit(128 + signal);
}

static id<MTLRenderPipelineState> depthPipeline(id<MTLDevice> device, NSDictionary<NSString *, id<MTLFunction>> *shaders, NSString *fragment, BOOL colour, BOOL depth)
{
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = shaders[@"corner"];
    d.fragmentFunction = shaders[fragment];
    if (colour) d.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
    if (depth) d.depthAttachmentPixelFormat = d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    return [device newRenderPipelineStateWithDescriptor:d error:nil];
}

// Each level is the one above it at half the size, plus 1/16. The first one is also sampled and drawn against its stencil.
static NSString *checkDepthLevels(id<MTLDevice> device)
{
    NSMutableDictionary<NSString *, id<MTLFunction>> *shaders = [NSMutableDictionary dictionary];
    for (unsigned i = 0; i < sizeof(kDepthSources) / sizeof(kDepthSources[0]); ++i) {
        NSString *name = kDepthSources[i][0];
        gStep = name.UTF8String;
        NSError *error = nil;
        shaders[name] = [[device newLibraryWithSource:kDepthSources[i][1] options:nil error:&error] newFunctionWithName:name];
        if (!shaders[name]) return [NSString stringWithFormat:@" no shader %@: %@ FAIL", name, error.localizedDescription];
    }
    gStep = "making the depth texture";
    enum { WIDTH = 1000, HEIGHT = 700, LEVELS = 4 };
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:WIDTH height:HEIGHT mipmapped:NO];
    d.mipmapLevelCount = LEVELS;
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [device newSharedTextureWithDescriptor:d];
    if (!texture) return @" no texture FAIL";
    gStep = "making the depth pipelines";
    id<MTLRenderPipelineState> first = depthPipeline(device, shaders, @"depthFirst", NO, YES), next = depthPipeline(device, shaders, @"depthNext", NO, YES),
                               read = depthPipeline(device, shaders, @"depthRead", YES, NO), one = depthPipeline(device, shaders, @"one", YES, YES);
    MTLDepthStencilDescriptor *w = [MTLDepthStencilDescriptor new];
    w.depthWriteEnabled = YES;
    id<MTLDepthStencilState> writes = [device newDepthStencilStateWithDescriptor:w];
    w.depthWriteEnabled = NO;
    w.frontFaceStencil = w.backFaceStencil = [MTLStencilDescriptor new];
    w.frontFaceStencil.stencilCompareFunction = w.backFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
    id<MTLDepthStencilState> matches = [device newDepthStencilStateWithDescriptor:w];
    if (!first || !next || !read || !one || !writes || !matches) return @" no pipeline FAIL";
    gStep = "drawing the depth levels";
    NSMutableString *line = [NSMutableString string];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    for (unsigned level = 0; level < LEVELS; ++level) {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.depthAttachment.texture = texture;
        pass.depthAttachment.level = level;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        if (level == 0) {
            pass.stencilAttachment.texture = texture;
            pass.stencilAttachment.loadAction = MTLLoadActionClear;
            pass.stencilAttachment.storeAction = MTLStoreActionStore;
            pass.stencilAttachment.clearStencil = 5;
        }
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) return [line stringByAppendingFormat:@" level %u: no encoder FAIL", level];
        [encoder setRenderPipelineState:level ? next : first];
        [encoder setDepthStencilState:writes];
        if (level) [encoder setFragmentTexture:[texture newTextureViewWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 textureType:MTLTextureType2D
                                                                              levels:NSMakeRange(level - 1, 1) slices:NSMakeRange(0, 1)] atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
    }
    // One picture per level, then one of the stencil.
    id<MTLBuffer> buffers[LEVELS + 1];
    for (unsigned i = 0; i <= LEVELS; ++i) {
        const uint32_t level = i % LEVELS;
        const NSUInteger width = WIDTH >> level, height = HEIGHT >> level, pitch = (width * 4 + 255) & ~255ul;
        MTLTextureDescriptor *c = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:width height:height mipmapped:NO];
        c.storageMode = MTLStorageModePrivate;
        c.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> picture = [device newTextureWithDescriptor:c];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = picture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        if (i == LEVELS) {
            pass.depthAttachment.texture = pass.stencilAttachment.texture = texture;
            pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = MTLLoadActionLoad;
            pass.depthAttachment.storeAction = pass.stencilAttachment.storeAction = MTLStoreActionStore;
        }
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) return [line stringByAppendingFormat:@" picture %u: no encoder FAIL", i];
        [encoder setRenderPipelineState:i == LEVELS ? one : read];
        if (i == LEVELS) {
            [encoder setDepthStencilState:matches];
            [encoder setStencilReferenceValue:5];
        } else {
            [encoder setFragmentTexture:texture atIndex:0];
            [encoder setFragmentBytes:&level length:sizeof level atIndex:0];
        }
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        buffers[i] = [device newBufferWithLength:pitch * height options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromTexture:picture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                     toBuffer:buffers[i] destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:pitch * height];
        [blit endEncoding];
    }
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.error) return [line stringByAppendingFormat:@" %@ FAIL", commands.error.localizedDescription];
    for (unsigned i = 0; i <= LEVELS; ++i) {
        const unsigned level = i % LEVELS;
        const NSUInteger width = WIDTH >> level, height = HEIGHT >> level, pitch = (width * 4 + 255) & ~255ul;
        NSUInteger wrong = 0;
        for (NSUInteger y = 0; y < height; ++y)
            for (NSUInteger x = 0; x < width; ++x) {
                const float want = i == LEVELS ? 1 : .125f + (float)((x << level) + 2 * (y << level)) / 8192 + .0625f * level;
                const float got = ((const float *)((const uint8_t *)buffers[i].contents + y * pitch))[x];
                if (!(fabsf(got - want) < 1e-4f) && !wrong++) [line appendFormat:@" first=%lu,%lu got=%.4f want=%.4f", (unsigned long)x, (unsigned long)y, got, want];
            }
        if (i == LEVELS) [line appendFormat:@" stencil wrong=%lu", (unsigned long)wrong];
        else [line appendFormat:@" %lux%lu wrong=%lu", (unsigned long)width, (unsigned long)height, (unsigned long)wrong];
    }
    return line;
}

// Reads the 16x16 pixels around the middle of a quarter of the picture. x and y count quarters.
static void readDepth(NSMutableString *line, const char *name, int x, int y, float want)
{
    float depth[256];
    for (unsigned i = 0; i < 256; ++i) depth[i] = -1;
    glReadPixels(64 + 128 * x, 64 + 128 * y, 16, 16, GL_DEPTH_COMPONENT, GL_FLOAT, depth);
    const GLenum error = glGetError();
    unsigned wrong = 0;
    for (unsigned i = 0; i < 256; ++i) wrong += !(fabsf(depth[i] - want) <= .001f);
    [line appendFormat:@" %s wrong=%u got=%.4f want=%.4f", name, wrong, depth[0], want];
    if (error) [line appendFormat:@" error=%x", error];
}

static GLuint frame(GLsizei samples)
{
    GLuint buffers[2], made = 0;
    glGenFramebuffersEXT(1, &made);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, made);
    glGenRenderbuffersEXT(2, buffers);
    for (unsigned i = 0; i < 2; ++i) {
        glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, buffers[i]);
        glRenderbufferStorageMultisampleEXT(GL_RENDERBUFFER_EXT, samples, i ? GL_DEPTH_COMPONENT24 : GL_RGBA8, 256, 256);
        glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, i ? GL_DEPTH_ATTACHMENT_EXT : GL_COLOR_ATTACHMENT0_EXT, GL_RENDERBUFFER_EXT, buffers[i]);
    }
    return made;
}

// The depth is cleared to 0.75, and the right half covered at 0.25 with a gradient over it.
static int checkGL(void)
{
    const CGLPixelFormatAttribute wanted[] = {kCGLPFAAccelerated, kCGLPFAColorSize, 24, kCGLPFADepthSize, 24, 0};
    CGLPixelFormatObj format = NULL;
    CGLContextObj context = NULL;
    GLint count = 0, most = 0;
    CGLError error = CGLChoosePixelFormat(wanted, &format, &count);
    if (!error && format) error = CGLCreateContext(format, NULL, &context);
    if (error || !context) { printf("A14 GL check: no context: %s\n", CGLErrorString(error)); return 1; }
    CGLSetCurrentContext(context);
    glGetIntegerv(GL_MAX_SAMPLES_EXT, &most);
    printf("A14 GL check: %s, %s, up to %d samples\n", glGetString(GL_RENDERER), glGetString(GL_VERSION), most);
    fflush(stdout);
    const GLuint plain = frame(0);
    for (GLsizei samples = 0; samples <= 8; samples = samples ? 2 * samples : 2) {
        NSMutableString *line = [NSMutableString string];
        const GLuint target = samples ? frame(samples) : plain;
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, target);
        const GLenum status = glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT);
        if (status != GL_FRAMEBUFFER_COMPLETE_EXT) {
            printf("A14 GL check: samples=%d framebuffer status %x error=%x\n", samples, status, glGetError());
            fflush(stdout);
            continue;
        }
        glViewport(0, 0, 256, 256);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_ALWAYS);
        glClearColor(0, 0, 0, 1);
        glClearDepth(.75);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        // OpenGL's depths go from -1 to 1 before they are stored as 0 to 1: -0.5 is 0.25.
        glBegin(GL_QUADS);
        glColor3f(1, 0, 0); glVertex3f(0, -1, -.5f); glVertex3f(1, -1, -.5f);
        glColor3f(0, 1, 0); glVertex3f(1, 1, -.5f); glVertex3f(0, 1, -.5f);
        // In front of what OpenGL shows, so the left half has to stay as it was cleared.
        glColor3f(0, 0, 1); glVertex3f(-1, -1, -1.5f); glVertex3f(0, -1, -1.5f); glVertex3f(0, 1, -1.5f); glVertex3f(-1, 1, -1.5f);
        glEnd();
        if (samples) {
            glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, target);
            glBindFramebufferEXT(GL_DRAW_FRAMEBUFFER_EXT, plain);
            glClearDepth(.5);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            glBlitFramebufferEXT(0, 0, 256, 256, 0, 0, 256, 256, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, GL_NEAREST);
            glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, plain);
        }
        uint8_t colour[4] = {0};
        glReadPixels(192, 254, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, colour);
        [line appendFormat:@" colour=%u,%u,%u", colour[0], colour[1], colour[2]];
        readDepth(line, "cleared", 0, 0, .75f);
        readDepth(line, "drawn", 1, 1, .25f);
        printf("A14 GL check: samples=%d%s\n", samples, line.UTF8String);
        fflush(stdout);
    }
    return 0;
}

@protocol Screens
+ (id)mainScreen;
@end

static int listModes(void)
{
    const CGDirectDisplayID display = CGMainDisplayID();
    printf("A14 modes: display %x vendor=%x product=%x builtin=%d\n", display, CGDisplayVendorNumber(display), CGDisplayModelNumber(display),
           CGDisplayIsBuiltin(display));
    NSArray *modes = CFBridgingRelease(CGDisplayCopyAllDisplayModes(display, (__bridge CFDictionaryRef)@{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES}));
    CGDisplayModeRef now = CGDisplayCopyDisplayMode(display);
    for (id item in modes) {
        CGDisplayModeRef mode = (__bridge CGDisplayModeRef)item;
        printf("A14 modes: %zux%zu pixels=%zux%zu flags=%x usable=%d%s\n", CGDisplayModeGetWidth(mode), CGDisplayModeGetHeight(mode),
               CGDisplayModeGetPixelWidth(mode), CGDisplayModeGetPixelHeight(mode), CGDisplayModeGetIOFlags(mode),
               CGDisplayModeIsUsableForDesktopGUI(mode), now && CGDisplayModeGetIODisplayModeID(mode) == CGDisplayModeGetIODisplayModeID(now) ? " now" : "");
    }
    if (now) CGDisplayModeRelease(now);
    // What macOS keeps free for a camera housing. AppKit is loaded here only, so that the Metal checks do without it.
    if (dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_LAZY)) {
        fflush(stdout);
        id screen = [(Class<Screens>)NSClassFromString(@"NSScreen") mainScreen];
        for (NSString *key in @[@"frame", @"safeAreaInsets", @"auxiliaryTopLeftArea", @"auxiliaryTopRightArea"])
            printf("A14 modes: screen %s=%s\n", key.UTF8String, [[screen valueForKey:key] description].UTF8String ?: "none");
    }
    // Which Mac's screen macOS takes this one for.
    void *gestalt = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
    CFTypeRef (*answer)(CFStringRef) = gestalt ? (CFTypeRef (*)(CFStringRef))dlsym(gestalt, "MGCopyAnswer") : NULL;
    for (NSString *key in @[@"ArtworkDeviceSubType", @"ArtworkTraits", @"HWModelStr", @"ProductType"])
        printf("A14 modes: %s=%s\n", key.UTF8String, [[[CFBridgingRelease(answer ? answer((__bridge CFStringRef)key) : NULL) description]
               stringByReplacingOccurrencesOfString:@"\n" withString:@" "] UTF8String] ?: "none");
    return modes.count ? 0 : 1;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        struct sigaction action = {.sa_sigaction = crashed, .sa_flags = SA_SIGINFO | SA_RESETHAND};
        for (int i = 0; i < 4; ++i) sigaction((const int[]){SIGSEGV, SIGBUS, SIGABRT, SIGTRAP}[i], &action, NULL);
        if (argc > 1) return strcmp(argv[1], "gl") ? listModes() : checkGL();
        const char *ubwc = getenv("NATIVE_METAL_DISABLE_UBWC"), *hint = getenv("NATIVE_METAL_X145_TP_FLAG_HINT");
        NSString *title = [NSString stringWithFormat:@"A14 GPU check: compression=%s hint=%s", !ubwc ? "default" : *ubwc == '0' ? "on" : "off", hint ? hint : "default"];
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        if (!library) { printf("%s: no %s: %s\n", title.UTF8String, device ? "shaders" : "GPU", error.localizedDescription.UTF8String ?: ""); return 1; }
        const struct { MTLPixelFormat format; const char *name; } formats[] = {
            {MTLPixelFormatBGRA8Unorm, "BGRA8"}, {MTLPixelFormatRGBA16Float, "RGBA16F"}, {MTLPixelFormatBGR10A2Unorm, "BGR10A2"},
            {kLayer, "RGB10A8_2P"}};
        for (unsigned i = 0; i < 4; ++i) {
            Check *check = [[Check alloc] initWithDevice:device library:library format:formats[i].format];
            printf("%s %s%s\n", title.UTF8String, formats[i].name, [check run].UTF8String);
            fflush(stdout);
        }
        gStep = "Core Image";
        printf("%s Core Image%s\n", title.UTF8String, checkCoreImage(device).UTF8String);
        fflush(stdout);
        gStep = "the large pictures";
        printf("%s pictures%s\n", title.UTF8String, checkPictures(device).UTF8String);
        fflush(stdout);
        gStep = "the locked pictures";
        printf("%s lock%s\n", title.UTF8String, checkLock(device).UTF8String);
        fflush(stdout);
        gStep = "the video pictures";
        printf("%s video%s\n", title.UTF8String, checkVideo(device).UTF8String);
        fflush(stdout);
        printf("%s depth levels%s\n", title.UTF8String, checkDepthLevels(device).UTF8String);
    }
    return 0;
}
