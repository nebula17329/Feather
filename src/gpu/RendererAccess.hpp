#pragma once

#include "AppleMetal.hpp"

#if defined(GEODE_IS_WINDOWS) || defined(FEATHER_MOBILE_REPLAY)
#include "GpuStaticRenderer.hpp"
#else
#include <cstddef>

class GJBaseGameLayer;
namespace cocos2d { class CCNode; }

namespace gdopti::gpu {

struct InactiveRenderer {
    bool isActive() const { return false; }
    bool isFeatherExtrapCompiled() const { return false; }
    bool ownsLayer(const GJBaseGameLayer*) const { return false; }
    bool ownsExtrapolationRoot(const cocos2d::CCNode*) const { return false; }
    std::size_t promotedCount() const { return 0; }
    std::size_t classifiedCount() const { return 0; }
    void onFeatherExtrapTick(int, bool) {}
    void beginFeatherExtrapDraw(double, double) {}
    void endFeatherExtrapDraw() {}
    void reportFeatherExtrapDiag() const {}
};

inline constexpr InactiveRenderer* activeRenderer() { return nullptr; }
}
#endif
