#include "IosHardwareProbe.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES2/gl.h>
#import <OpenGLES/ES2/glext.h>
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#import <Geode/cocos/platform/ios/CCDirectorCaller.h>

#include <atomic>
#include <os/proc.h>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace gdopti::ios {
namespace {

std::atomic<uint32_t> warnings{0};

void observeMemoryWarnings() {
    static dispatch_once_t once;
    dispatch_once(&once, ^{

        [NSNotificationCenter.defaultCenter
            addObserverForName:UIApplicationDidReceiveMemoryWarningNotification
            object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification*) {
                warnings.fetch_add(1, std::memory_order_relaxed);
            }];
    });
}

int appleFamily(id<MTLDevice> dev) {
    int appleFam = 0;
#ifdef __IPHONE_17_0
    if (@available(iOS 17.0, *)) {
        if ([dev supportsFamily:MTLGPUFamilyApple9]) appleFam = 9;
    }
#endif
#ifdef __IPHONE_16_0
    if (!appleFam) {
        if (@available(iOS 16.0, *)) {
            if ([dev supportsFamily:MTLGPUFamilyApple8]) appleFam = 8;
        }
    }
#endif
    if (!appleFam && [dev supportsFamily:MTLGPUFamilyApple7]) appleFam = 7;
    if (!appleFam && [dev supportsFamily:MTLGPUFamilyApple6]) appleFam = 6;
    if (!appleFam && [dev supportsFamily:MTLGPUFamilyApple5]) appleFam = 5;
    if (!appleFam && [dev supportsFamily:MTLGPUFamilyApple4]) appleFam = 4;
    if (!appleFam && [dev supportsFamily:MTLGPUFamilyApple3]) appleFam = 3;
    return appleFam;
}

__weak CADisplayLink* gGdDisplayLink;
bool highRefresh = false;
bool applyingRate = false;

struct Cadence {
    double last = 0;
    double elapsed = 0;
    unsigned intervals = 0;
    double seconds = 0;
    bool logged = false;
};
Cadence cadence;
std::string refreshSummary();

void sampleCadence(double timestamp) {
    const double dt = timestamp - cadence.last;
    cadence.last = timestamp;
    if (dt <= 0 || dt > 0.1) {
        cadence.elapsed = cadence.seconds = 0;
        cadence.intervals = 0;
        return;
    }
    cadence.elapsed += dt;
    if (++cadence.intervals < 30) return;
    cadence.seconds = cadence.elapsed / cadence.intervals;
    cadence.elapsed = 0;
    cadence.intervals = 0;
    if (!cadence.logged) {
        cadence.logged = true;
        logDisplayCadence(refreshSummary());
    }
}

Class directorCallerClass() {
    return objc_getClass("CCDirectorCaller");
}

CADisplayLink* directorLink() {
    Class callerCls = directorCallerClass();
    if (![callerCls respondsToSelector:@selector(sharedDirectorCaller)]) return nil;
    id caller = [callerCls sharedDirectorCaller];
    if (!caller) return nil;
    unsigned count = 0;
    Ivar* ivars = class_copyIvarList(callerCls, &count);
    CADisplayLink* link = nil;
    for (unsigned i = 0; i < count; ++i) {
        const char* type = ivar_getTypeEncoding(ivars[i]);
        if (!type || type[0] != '@') continue;
        id obj = object_getIvar(caller, ivars[i]);
        if ([obj isKindOfClass:[CADisplayLink class]]) {
            link = obj;
            break;
        }
    }
    std::free(ivars);
    return link;
}

void applyRate(CADisplayLink* link) {
    if (!link || applyingRate) return;
    const NSInteger maximum = UIScreen.mainScreen.maximumFramesPerSecond;
    if (maximum <= 60) return;
    const NSInteger hz = highRefresh ? maximum : 60;
    applyingRate = true;
    if (@available(iOS 15.0, *)) {
        link.preferredFrameRateRange = CAFrameRateRangeMake(hz, hz, hz);
    } else {
        link.preferredFramesPerSecond = hz;
    }
    applyingRate = false;
}

void refreshLink() {
    if (CADisplayLink* link = directorLink()) {
        if (link != gGdDisplayLink) cadence = {};
        gGdDisplayLink = link;
    }
    applyRate(gGdDisplayLink);
}

template <typename Fn, typename MakeBlock>
void intercept(Class cls, SEL selector, MakeBlock makeBlock) {
    Method method = class_getInstanceMethod(cls, selector);
    if (!method) return;
    auto original = reinterpret_cast<Fn>(method_getImplementation(method));
    class_replaceMethod(cls, selector, imp_implementationWithBlock(makeBlock(original)),
                        method_getTypeEncoding(method));
}

void installDisplayHooks() {
    Class linkClass = [CADisplayLink class];
    SEL factory = @selector(displayLinkWithTarget:selector:);
    intercept<CADisplayLink* (*)(id, SEL, id, SEL)>(object_getClass(linkClass), factory, [factory](auto original) {
        return ^CADisplayLink*(id cls, id target, SEL selector) {
            CADisplayLink* link = original(cls, factory, target, selector);
            if (![NSThread isMainThread]) return link;
            const char* name = object_getClassName(target);
            const bool director = selector == @selector(doCaller:) || std::strstr(name, "Director");
            if (director || (!gGdDisplayLink && (std::strstr(name, "EAGL") || std::strstr(name, "CC")))) {
                cadence = {};
                gGdDisplayLink = link;
                applyRate(link);
            }
            return link;
        };
    });

    for (SEL setter : {sel_registerName("setFrameInterval:"), @selector(setPreferredFramesPerSecond:)}) {
        intercept<void (*)(id, SEL, NSInteger)>(linkClass, setter, [setter](auto original) {
            return ^(CADisplayLink* link, NSInteger value) {
                original(link, setter, value);
                if ([NSThread isMainThread] && link == gGdDisplayLink) applyRate(link);
            };
        });
    }

    Class caller = directorCallerClass();
    if (caller) {
        intercept<void (*)(id, SEL, id)>(caller, @selector(doCaller:), [](auto original) {
            return ^(id self, id sender) {
                if ([NSThread isMainThread] && sender && sender == gGdDisplayLink) {
                    sampleCadence([(CADisplayLink*)sender timestamp]);
                }
                original(self, @selector(doCaller:), sender);
            };
        });
        intercept<void (*)(id, SEL)>(caller, @selector(startMainLoop), [](auto original) {
            return ^(id self) {
                original(self, @selector(startMainLoop));
                if ([NSThread isMainThread]) refreshLink();
            };
        });
        SEL interval = @selector(setAnimationInterval:);
        Method method = class_getInstanceMethod(caller, interval);
        char type[8]{};
        if (method) method_getArgumentType(method, 2, type, sizeof(type));
        if (type[0] == @encode(double)[0]) {
            intercept<void (*)(id, SEL, double)>(caller, interval, [interval](auto original) {
                return ^(id self, double seconds) {
                    original(self, interval, seconds);
                    if ([NSThread isMainThread]) refreshLink();
                };
            });
        }
    }
    [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidBecomeActiveNotification
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification*) {
            cadence = {};
            configureHighRefresh(highRefresh);
        }];
}

std::string refreshSummary() {
    CADisplayLink* link = gGdDisplayLink;
    const bool plist = [NSBundle.mainBundle.infoDictionary[@"CADisableMinimumFrameDurationOnPhone"] boolValue];
    char range[96] = "n/a";
    if (@available(iOS 15.0, *)) {
        if (link) {
            const auto r = link.preferredFrameRateRange;
            std::snprintf(range, sizeof(range), "min=%.1f max=%.1f pref=%.1f", r.minimum, r.maximum, r.preferred);
        }
    }
    char observed[80] = "cadenceMs=n/a cadenceHz=n/a";
    if (link && cadence.seconds > 0) {
        std::snprintf(observed, sizeof(observed), "cadenceMs=%.3f cadenceHz=%.2f",
                      cadence.seconds * 1000.0, 1.0 / cadence.seconds);
    }
    char out[384];
    std::snprintf(out, sizeof(out),
        "\nProMotion: plistProMotion=%d lowPower=%d CCDirectorCaller=%d CADisplayLink=%d "
        "preferredFrameRateRange(%s) preferredFramesPerSecond=%ld %s",
        plist, [NSProcessInfo.processInfo isLowPowerModeEnabled], directorCallerClass() != Nil,
        link != nil, range, static_cast<long>(link.preferredFramesPerSecond), observed);
    return out;
}

bool hasGlExtension(std::string_view exts, std::string_view name) {
    size_t pos = 0;
    while (pos < exts.size()) {
        while (pos < exts.size() && exts[pos] == ' ') ++pos;
        const size_t end = exts.find(' ', pos);
        const auto token = exts.substr(pos, end == std::string_view::npos ? exts.size() - pos : end - pos);
        if (token == name) return true;
        if (end == std::string_view::npos) break;
        pos = end + 1;
    }
    return false;
}

std::string runProbe() {
    @autoreleasepool {

        EAGLContext* ctx = [EAGLContext currentContext];
        const int eaglApi = ctx ? static_cast<int>(ctx.API) : 0;
        const char* glVer = ctx ? reinterpret_cast<const char*>(glGetString(GL_VERSION)) : nullptr;
        const char* glslVer = ctx ? reinterpret_cast<const char*>(glGetString(GL_SHADING_LANGUAGE_VERSION)) : nullptr;
        const char* glExtsRaw = ctx ? reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS)) : nullptr;
        const std::string_view glExts = glExtsRaw ? std::string_view(glExtsRaw) : std::string_view{};

        GLint maxTexSize = 0, maxTexUnits = 0, maxAttribs = 0, maxRbSize = 0;
        if (ctx) {
            glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexSize);
            glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &maxTexUnits);
            glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &maxAttribs);
            glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &maxRbSize);
        }

        const int extUint = hasGlExtension(glExts, "GL_OES_element_index_uint") ? 1 : 0;
        const int extVao = hasGlExtension(glExts, "GL_OES_vertex_array_object") ? 1 : 0;
        const int extPackedDepth = hasGlExtension(glExts, "GL_OES_packed_depth_stencil") ? 1 : 0;
        const int extDepth24 = hasGlExtension(glExts, "GL_OES_depth24") ? 1 : 0;
        const int extInstanced = hasGlExtension(glExts, "GL_EXT_instanced_arrays") ? 1 : 0;
        const int extMsaa = hasGlExtension(glExts, "GL_APPLE_framebuffer_multisample") ? 1 : 0;
        const int extFbf = hasGlExtension(glExts, "GL_EXT_shader_framebuffer_fetch") ? 1 : 0;
        const int extHalfFloat = (hasGlExtension(glExts, "GL_EXT_color_buffer_half_float") ||
                                  hasGlExtension(glExts, "GL_OES_texture_half_float")) ? 1 : 0;

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        std::string metalStr = "unavailable";
        if (dev) {
            const char* name = dev.name ? dev.name.UTF8String : "unknown";
            const int unified = dev.hasUnifiedMemory ? 1 : 0;
            unsigned long long recMb = 0;
            if (@available(iOS 16.0, *)) {
                recMb = dev.recommendedMaxWorkingSetSize / (1024ULL * 1024ULL);
            }
            const unsigned long long maxBufMb = dev.maxBufferLength / (1024ULL * 1024ULL);
            const auto tg = dev.maxThreadsPerThreadgroup;
            const unsigned long long tgMemKb = dev.maxThreadgroupMemoryLength / 1024ULL;

            const int appleFam = appleFamily(dev);

            std::string smoke = "skipped";
            NSError* err = nil;
            NSString* src =
                @"#include <metal_stdlib>\n"
                @"using namespace metal;\n"
                @"kernel void feather_smoke(device uint* outBuf [[buffer(0)]], uint gid [[thread_position_in_grid]]) {\n"
                @"    outBuf[gid] = gid + 42u;\n"
                @"}\n";
            MTLCompileOptions* opts = [MTLCompileOptions new];
            id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
            if (!lib) {
                smoke = std::string("compile-fail(") +
                    (err ? err.localizedDescription.UTF8String : "unknown") + ")";
            } else {
                id<MTLFunction> fn = [lib newFunctionWithName:@"feather_smoke"];
                id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
                id<MTLCommandQueue> queue = pso ? [dev newCommandQueue] : nil;
                id<MTLBuffer> buf = queue ? [dev newBufferWithLength:16 options:MTLResourceStorageModeShared] : nil;
                if (!pso || !queue || !buf) {
                    smoke = std::string("setup-fail(") +
                        (err ? err.localizedDescription.UTF8String : "unknown") + ")";
                } else {
                    auto* ptr = static_cast<uint32_t*>(buf.contents);
                    ptr[0] = ptr[1] = ptr[2] = ptr[3] = 0u;
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                    [enc setComputePipelineState:pso];
                    [enc setBuffer:buf offset:0 atIndex:0];
                    [enc dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    if (cb.status == MTLCommandBufferStatusCompleted &&
                        ptr[0] == 42u && ptr[1] == 43u && ptr[2] == 44u && ptr[3] == 45u) {
                        smoke = "PASS";
                    } else {
                        char sbuf[128];
                        std::snprintf(sbuf, sizeof(sbuf), "exec-fail(status=%d,vals=%u,%u,%u,%u)",
                                      static_cast<int>(cb.status), ptr[0], ptr[1], ptr[2], ptr[3]);
                        smoke = sbuf;
                    }
                }
            }

            char mbuf[512];
            std::snprintf(mbuf, sizeof(mbuf),
                          "%s | appleFam=%d unified=%d recWorkSet=%lluMB maxBuf=%lluMB maxTG=%llux%llux%llu tgMem=%lluKB computeSmoke=%s",
                          name, appleFam, unified, recMb, maxBufMb,
                          static_cast<unsigned long long>(tg.width),
                          static_cast<unsigned long long>(tg.height),
                          static_cast<unsigned long long>(tg.depth),
                          tgMemKb, smoke.c_str());
            metalStr = mbuf;
        }

        const unsigned long long ramMb = NSProcessInfo.processInfo.physicalMemory / (1024ULL * 1024ULL);
        UIScreen* screen = [UIScreen mainScreen];
        const int maxFps = screen ? static_cast<int>(screen.maximumFramesPerSecond) : 0;
        const CGSize natPx = screen ? screen.nativeBounds.size : CGSizeZero;
        const double natScale = screen ? static_cast<double>(screen.nativeScale) : 0.0;

        char out[1280];
        std::snprintf(
            out, sizeof(out),
            "EAGL(api=%d ver='%s' glsl='%s' maxTex=%d units=%d attribs=%d maxRB=%d "
            "ext[uint=%d vao=%d depth24=%d packedDS=%d instanced=%d msaa=%d fbf=%d halfFloat=%d])\n"
            "Metal: %s\n"
            "Device: ram=%lluMB display=%dx%d@%.1fx maxHz=%d",
            eaglApi,
            glVer ? glVer : "none",
            glslVer ? glslVer : "none",
            maxTexSize, maxTexUnits, maxAttribs, maxRbSize,
            extUint, extVao, extDepth24, extPackedDepth, extInstanced, extMsaa, extFbf, extHalfFloat,
            metalStr.c_str(),
            ramMb,
            static_cast<int>(natPx.width), static_cast<int>(natPx.height), natScale, maxFps
        );
        return std::string(out);
    }
}

std::string gCachedSummary;
bool gHasEaglInCache = false;

}

DeviceProfile deviceProfile() {
    observeMemoryWarnings();
    static const DeviceProfile profile{
        NSProcessInfo.processInfo.physicalMemory >> 20, appleFamily(MTLCreateSystemDefaultDevice())};
    return profile;
}

uint64_t availableMemoryMb() {
    if (@available(iOS 13.0, *)) return os_proc_available_memory() >> 20;
    return 0;
}

uint32_t memoryWarningCount() {
    return warnings.load(std::memory_order_relaxed);
}

void configureHighRefresh(bool enabled) {
    observeMemoryWarnings();
    if (![NSThread isMainThread]) {
        dispatch_async(dispatch_get_main_queue(), ^{ configureHighRefresh(enabled); });
        return;
    }
    if (enabled != highRefresh) cadence = {};
    highRefresh = enabled;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ installDisplayHooks(); });

    if (UIScreen.mainScreen.maximumFramesPerSecond > 60 && directorLink()) {
        const NSInteger hz = enabled ? UIScreen.mainScreen.maximumFramesPerSecond : 60;
        setDirectorInterval(1.0 / hz);
    }
    refreshLink();
}

std::string hardwareProbeSummary() {
    if (gCachedSummary.empty() || (!gHasEaglInCache && [EAGLContext currentContext] != nil)) {
        gHasEaglInCache = [EAGLContext currentContext] != nil;
        gCachedSummary = runProbe();
    }
    return gCachedSummary + " avail=" + std::to_string(availableMemoryMb()) +
        "MB memWarn=" + std::to_string(memoryWarningCount()) + refreshSummary();
}

}
