#pragma once

#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
namespace gdopti::gpu {
struct GpuOverdrawPass {
    static constexpr bool available(int, int) { return false; }
    constexpr bool enabled() const { return false; }
    constexpr bool frameActive() const { return false; }
    void reset() {}
};
}
#else

#include <Geode/cocos/include/cocos2d.h>
#include "ComputeBackend.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <generator>
#include <limits>
#include <span>
#include <vector>

namespace gdopti::gpu {

struct GpuSprite;
struct NodeBatchGroup;
struct OrderedChunk;

void logEmptyAlphaAudit(std::span<const GpuSprite> sprites, std::span<const NodeBatchGroup> groups);

class GpuOverdrawPass {
public:
    static constexpr GLuint kRectBinding = 14;
    static constexpr GLuint kBlockerBinding = 15;

    static constexpr uint32_t kOrderedDepth = 1u;
    static constexpr uint32_t kMayBlock = 2u;

    struct Stats {
        size_t eligibleGroups = 0;
        size_t blockerSprites = 0;
        size_t uniqueBlockerRects = 0;
        size_t tightHullSprites = 0;
        size_t tightHullExtraQuads = 0;
        double tightHullMeanArea = 1.0;
        size_t analyzedTextures = 0;
        size_t analyzedRects = 0;

        size_t cachedRects = 0;
        double analysisMs = 0.0;
        uint64_t activeFrames = 0;
        uint64_t inactiveFrames = 0;
        uint64_t testedDraws = 0;
        uint64_t untestedDraws = 0;

        uint64_t orderChanges = 0;

        uint64_t unsafeFrames = 0;

        uint64_t routingChanges = 0;

        uint64_t depthPasses = 0;
        uint64_t noDepthPasses = 0;
        uint64_t skippedPasses = 0;
        uint64_t emptySegments = 0;

        uint64_t targetChanges = 0;

        uint64_t targetDepthAttached = 0;
        uint64_t targetDepthRefused = 0;

        double coverageSum = 0.0;
        uint64_t coverageSamples = 0;

        uint64_t lowCoverageFrames = 0;
    };

    static bool available(GLint storageBindings, GLint computeStorageBlocks);

    static GLuint submitBlockerProgram();
    static bool checkBlockerProgram(GLuint program);
    void enable(GLuint program);

    std::generator<float> prepare(std::span<const GpuSprite> sprites, std::span<const NodeBatchGroup> groups,
                 const cocos2d::CCNode* uiLayer, bool buildTightHulls = false,
                 std::span<const std::array<uint32_t, 2>> skipTightRanges = {});
    void reset();
    bool enabled() const { return enabled_; }
    bool hasTightHulls() const noexcept { return tightHullOffset_ != UINT32_MAX; }
    uint32_t tightHullOffset() const noexcept { return tightHullOffset_; }
    uint32_t quadOffsetBase() const noexcept { return quadOffsetBase_; }
    uint32_t totalPromotedQuads() const noexcept { return totalPromotedQuads_; }
    std::span<const uint32_t> spriteQuadOffsets() const noexcept { return spriteQuadOffsets_; }
    void bindTightHulls(GLint tightOffsetLoc, GLint quadOffsetLoc);

    void beginFrame(std::span<const NodeBatchGroup> groups, float viewportWidth, float viewportHeight,
                    const float* precomputedMvp = nullptr, bool allowLowCoverageProbe = true);

    void appendChunkTable(std::span<const NodeBatchGroup> groups, std::span<const OrderedChunk> chunks,
                          std::vector<OrderedChunk>& upload);

    void recordInactiveDispatch();

    bool canReuseBlockers() const;

    void reuseBlockers(std::span<const NodeBatchGroup> groups);
    bool frameActive() const { return frameActive_; }

    void bindCompute(GLint capacityLoc, GLint rectBaseLoc, GLint marginsLoc, bool table);
    void unbindCompute();

    void afterDispatch(bool table);

    bool beginGroupDraw(size_t group, const cocos2d::CCGLProgram* program, GLuint restoreVao,
                        const float* precomputedMvp = nullptr, bool skipDepthEnable = false);

    bool segmentDepthActive(size_t group, GLint framebuffer, const float* mvpMat, bool& outFlipped) const;

    bool cachedPassViewport(GLint framebuffer, std::array<GLint, 4>& outViewport, bool& outScissor) const;

    void drawBlockersToCurrentFbo(size_t group, GLuint restoreVao);

    void recordSkippedGroupDraw(size_t group);
    void endGroupDraw(bool tested);

    const Stats& stats() const { return stats_; }

private:

    struct Routing {
        bool active = false;
        bool uiInside = false;
        GLint innerFramebuffer = 0;
        int minZOrder = 0;
        int maxZOrder = 0;

        GLuint innerTexture = 0;
        int innerWidth = 0;
        int innerHeight = 0;
        bool scaled = false;
        bool operator==(const Routing&) const = default;
    };

    struct Segment {
        GLint framebuffer = 0;
        uint32_t firstOrder = 0;
        uint32_t endOrder = 0;
        bool hasPossibleBlocker = false;
        bool started = false;

        bool depth = false;

        bool flipped = false;

        bool scissor = false;
        float mvp[16]{};
    };

    struct PassInfo {
        GLint framebuffer = 0;
        std::array<int, 4> scaleKey{};
        uint32_t deletions = 0;
        uint64_t frame = 0;
        GLint depthBits = 0;
        std::array<GLint, 4> viewport{};
        GLboolean scissor = GL_FALSE;
    };

    struct TargetDepth {
        GLint framebuffer = 0;
        GLuint texture = 0;
        int width = 0;
        int height = 0;
        uint32_t deletions = 0;
        GLuint renderbuffer = 0;
    };

    struct NativeDepthState {
        GLenum depthFunc = GL_LESS;
        GLboolean depthMask = GL_TRUE;
        GLfloat clearDepth = 1.0f;
    };

    static Routing liveRouting();
    void drawBlockers(const Segment& segment, GLuint restoreVao);
    const PassInfo& passInfo(GLint framebuffer);
    bool compactDepthOrders(std::span<const NodeBatchGroup> groups);
    PassInfo& queryPassInfo(PassInfo& info, const std::array<int, 4>& key, uint32_t deletions);

    bool ensureTargetDepth(GLint framebuffer);
    void releaseTargetDepth();
    void readCoverage();

    struct GroupState {
        bool mayBlock = false;
        bool uiBatch = false;
        int32_t rank = -1;
        uint32_t segment = 0;
        uint32_t depthBase = 0;
        bool frameBlocks = false;

        bool pendingBlockers = false;
    };

    bool enabled_ = false;
    bool frameActive_ = false;
    bool frameUnsafe_ = false;
    int32_t lastDrawnRank_ = -1;
    std::vector<Segment> segments_;
    Routing routing_, previousRouting_, olderRouting_;

    GLint runFramebuffer_ = -1;
    float runMvp_[16]{};

    float marginScale_ = 0.0f;
    double viewArea_ = 0.0;
    float frameMinPixelsPerUnit_ = std::numeric_limits<float>::infinity();
    float lastMinPixelsPerUnit_ = std::numeric_limits<float>::infinity();
    const cocos2d::CCGLProgram* standardProgram_ = nullptr;
    std::vector<GroupState> groups_;

    std::vector<uint32_t> drawn_, previous_, older_;
    std::vector<uint8_t> drawnSameMatrix_, previousSameMatrix_, olderSameMatrix_;

    std::vector<GLint> drawnFramebuffer_, previousFramebuffer_, olderFramebuffer_;
    float margins_[3]{};
    uint64_t frameNumber_ = 0;
    float viewportWidth_ = 0.0f;
    float viewportHeight_ = 0.0f;
    std::vector<PassInfo> passInfos_;
    TargetDepth targetDepth_;
    NativeDepthState native_;
    ComputeBuffer coverageBuffer_;
    const uint32_t* coverageHeaders_ = nullptr;
    struct CoverageSample {
        ComputeFence fence = nullptr;
        uint64_t frame = 0;
        double viewArea = 0.0;
    };
    std::array<CoverageSample, 4> coverageSamples_{};
    uint64_t coverageFrame_ = 0;
    double coverage_ = 1.0;
    ComputeBuffer rectBuffer_;
    ComputeBuffer blockerBuffer_;
    GLuint program_ = 0;
    GLuint emptyVao_ = 0;
    GLint mvpLoc_ = -1;
    GLint capacityLoc_ = -1;
    GLint zRangeLoc_ = -1;
    uint32_t capacity_ = 0;
    uint32_t blockerRectBase_ = 0;
    bool cachedBlockersValid_ = false;
    bool cachedFrameActive_ = false;
    Routing cachedRouting_{};
    float cachedMarginScale_ = 0.0f;
    float cachedMargins_[3]{};
    std::vector<uint32_t> cachedOrder_;
    std::vector<uint8_t> cachedSameMatrix_;
    std::vector<GLint> cachedFramebuffer_;
    std::vector<uint8_t> cachedFrameBlocks_;
    uint32_t tightHullOffset_ = UINT32_MAX;
    uint32_t quadOffsetBase_ = UINT32_MAX;
    uint32_t totalPromotedQuads_ = 0;
    std::vector<uint32_t> spriteQuadOffsets_;
    Stats stats_;
};

}
#endif
