#pragma once

#include "../gpu/ComputeBackend.hpp"
#include <span>
#include <string>

namespace gdopti::ios { class MetalTrace; }

#ifdef GEODE_IS_ANDROID
namespace gdopti::gpu::mobile {
#else
namespace gdopti::gpu { namespace metal {} namespace mobile = metal; }
namespace gdopti::gpu::metal {

std::string libraryPath();
#endif
bool finishFrame();
void resetFrame();
void trimStaging();
bool healthy();

void diagnostics(bool enabled);
#ifdef FEATHER_APPLE_METAL
void reportFailure(const char* stage, const char* message);
#endif

struct AtlasRun {
    unsigned start;
    unsigned first, count;
};
bool drawAtlas(const ReplayBuffers&, std::span<const AtlasRun>, const void* nativeQuads,
               unsigned count, unsigned visible, const ios::MetalTrace* trace = nullptr);
}
