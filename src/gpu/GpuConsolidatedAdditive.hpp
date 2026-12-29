#pragma once

#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
namespace gdopti::gpu {
struct GpuConsolidatedAdditive {
    void setEnabled(bool) {}
    constexpr bool enabled() const { return false; }
    constexpr bool hasPending() const { return false; }
    void reset() {}
};
}
#else

#include "GLFunctions.hpp"

#include <array>
#include <cstdint>
#include <functional>

namespace gdopti::gpu {

struct NodeBatchGroup;

class GpuConsolidatedAdditive {
public:
    struct Stats {
        uint64_t batchesDeferred = 0;
        uint64_t flushes = 0;
        uint64_t depthMaskedPasses = 0;
        uint64_t skippedSmallViewport = 0;
    };

    void setEnabled(bool enabled) { enabled_ = enabled; }
    bool enabled() const { return enabled_; }
    bool hasPending() const { return active_; }
    GLint pendingTargetFbo() const { return targetFbo_; }

    bool canDefer(const NodeBatchGroup& group, const GLint viewport[4]) const;

    bool beginAccumulate(uint32_t frameId, GLint targetFbo, const GLint targetViewport[4], bool targetScissorOn,
                         bool hasDepthBlockers, bool depthFlipped,
                         const std::function<void()>& drawBlockersFn,
                         GLuint restoreVao);
    void endBatch(GLint targetFbo, const GLint targetViewport[4]);
    void flush(GLint currentFbo, GLuint restoreVao);
    void reset();

    const Stats& stats() const { return stats_; }

private:
    bool ensureResources(GLsizei targetW, GLsizei targetH, GLint restoreFbo);
    bool initCompositeProgram();

    bool enabled_ = false;
    bool active_ = false;
    bool complete_ = false;
    bool depthActive_ = false;
    bool depthFlipped_ = false;
    bool targetScissorEnabled_ = false;
    std::array<GLint, 4> targetScissorBox_{};

    GLint targetFbo_ = 0;
    uint32_t depthPopulatedFrame_ = UINT32_MAX;
    GLint depthPopulatedFbo_ = -1;
    std::array<GLint, 4> targetViewport_{};
    GLsizei halfW_ = 0;
    GLsizei halfH_ = 0;

    GLuint fbo_ = 0;
    GLuint colorTex_ = 0;
    GLuint depthRb_ = 0;
    GLuint program_ = 0;
    GLuint emptyVao_ = 0;

    mutable Stats stats_{};
};

}
#endif
