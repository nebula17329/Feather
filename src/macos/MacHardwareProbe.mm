#include "../ios/IosHardwareProbe.hpp"
#include "../ios/IosGles.hpp"

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>

#include <cctype>
#include <cstdio>

namespace gdopti::ios {
namespace {

int appleFamily(id<MTLDevice> device) {

    for (int i = MTLGPUFamilyApple9; i >= MTLGPUFamilyApple1; --i) {
        if ([device supportsFamily:static_cast<MTLGPUFamily>(i)]) return i - MTLGPUFamilyApple1 + 1;
    }
    return 0;
}

const char* glString(GLenum key) {
    if (NSOpenGLContext.currentContext) {
        if (auto* s = glGetString(key)) return reinterpret_cast<const char*>(s);
    }
    return "unknown";
}

std::string smokeTest(id<MTLDevice> device) {
    NSString* source = @"#include <metal_stdlib>\n"
        @"kernel void smoke(device uint* out [[buffer(0)]], uint i [[thread_position_in_grid]]) {"
        @"    out[i] = 42u + i; }";
    NSError* error = nil;
    auto library = [device newLibraryWithSource:source options:nil error:&error];
    auto kernel = [library newFunctionWithName:@"smoke"];
    auto pipeline = kernel ? [device newComputePipelineStateWithFunction:kernel error:&error] : nil;
    if (!pipeline) return error ? error.localizedDescription.UTF8String : "compile-fail";
    auto queue = [device newCommandQueue];
    auto buffer = [device newBufferWithLength:4 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    auto command = [queue commandBuffer];
    auto encoder = [command computeCommandEncoder];
    if (!buffer.contents || !encoder) return "setup-fail";
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:buffer offset:0 atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) return "exec-fail";
    auto* values = static_cast<const uint32_t*>(buffer.contents);
    for (unsigned i = 0; i < 4; ++i) if (values[i] != 42 + i) return "readback-fail";
    return "PASS";
}

std::string metalSummary() {
    auto device = MTLCreateSystemDefaultDevice();
    if (!device) return "unavailable";
    const auto threads = device.maxThreadsPerThreadgroup;
    char text[768];
    std::snprintf(text, sizeof(text),
        "%s appleFam=%d mac2=%d unified=%d recWorkSet=%lluMB maxBuf=%luMB maxTG=%lux%lux%lu computeSmoke=%s",
        device.name.UTF8String, appleFamily(device), [device supportsFamily:MTLGPUFamilyMac2],
        device.hasUnifiedMemory, device.recommendedMaxWorkingSetSize >> 20, device.maxBufferLength >> 20,
        threads.width, threads.height, threads.depth, smokeTest(device).c_str());
    return text;
}

}

DeviceProfile deviceProfile() {
    static const DeviceProfile profile{
        NSProcessInfo.processInfo.physicalMemory >> 20, appleFamily(MTLCreateSystemDefaultDevice())};
    return profile;
}

std::string macAdapter() {
    auto device = MTLCreateSystemDefaultDevice();
    std::string name = device.name.length ? device.name.UTF8String : glString(GL_RENDERER);
    for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return name;
}

uint64_t availableMemoryMb() {

    return deviceProfile().physicalMemoryMb;
}

uint32_t memoryWarningCount() { return 0; }

std::string hardwareProbeSummary() {
    @autoreleasepool {
        static const auto metal = metalSummary();
        const bool context = NSOpenGLContext.currentContext != nil;
        auto screen = NSScreen.mainScreen;
        const auto pixels = [screen convertRectToBacking:screen.frame].size;
        double hz = 0;
        if (@available(macOS 12.0, *)) {
            hz = screen.maximumFramesPerSecond;
        } else {
            auto display = [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
            if (auto mode = CGDisplayCopyDisplayMode(display)) {
                hz = CGDisplayModeGetRefreshRate(mode);
                CGDisplayModeRelease(mode);
            }
        }
        char text[1536];
        std::snprintf(text, sizeof(text),
            "NSOpenGL(context=%d vendor='%s' renderer='%s' ver='%s' glsl='%s' "
            "APPLE_vao=%d ARB_fbo=%d EXT_fbo=%d vertexUniformComponents=%d)\n"
            "Metal: %s\nDevice: ram=%lluMB display=%.0fx%.0f@%.2fx maxHz=%.1f",
            context, glString(GL_VENDOR), glString(GL_RENDERER), glString(GL_VERSION),
            glString(GL_SHADING_LANGUAGE_VERSION), context && gles::hasVao(), context && gles::hasFramebuffer(),
            context && gles::hasExtension("GL_EXT_framebuffer_object"),
            context ? gles::integer(GL_MAX_VERTEX_UNIFORM_COMPONENTS) : 0, metal.c_str(),
            deviceProfile().physicalMemoryMb, pixels.width, pixels.height, screen.backingScaleFactor, hz);
        return text;
    }
}

}
