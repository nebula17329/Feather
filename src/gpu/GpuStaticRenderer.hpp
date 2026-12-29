#pragma once

#include "GpuOverdrawPass.hpp"
#include "GpuConsolidatedAdditive.hpp"
#include "ComputeBackend.hpp"
#include "GroupTransformTracker.hpp"
#include "GpuElapsedQueries.hpp"
#include "GpuStageProfile.hpp"

#include <Geode/binding/PlayLayer.hpp>
#include <Geode/utils/cocos.hpp>

#include <array>
#ifdef GEODE_IS_WINDOWS
#include <generator>
#endif
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cocos2d {
class CCSpriteBatchNode;
class CCTextureAtlas;
}

namespace gdopti::gpu {

#ifdef FEATHER_MOBILE_REPLAY

struct ReplayScalar {
    float hi, lo;
    static ReplayScalar pack(double x) {
        const auto hi = static_cast<float>(x);
        return {hi, static_cast<float>(x - static_cast<double>(hi))};
    }
    double value() const { return static_cast<double>(hi) + lo; }
};
static_assert(sizeof(ReplayScalar) == 8);
#else
using ReplayScalar = double;
void setHeldFrameHook(bool enabled);
bool setUiPivotHook(bool enabled);
#endif

struct alignas(16) GpuSprite {

    float localP[8];
    float uv[8];
    float startCenter[2];
    uint32_t comboIndex;
    uint32_t flags;
    uint32_t colorChannel;
    float baseOpacity;
    uint32_t baseColorAndVariance;

    float radius;
    ReplayScalar liveCenter[2];
    float positionOffset[2];
    float startAngle;
    float liveAngle;
    float scale[2];
    alignas(8) float stockUnrotatedSize[2];
    alignas(16) float childTransform[4];
    float cachedPosition[2];
    float cachedTranslation[2];
    float cachedAngle;
    float intrinsicOpacity;

    alignas(8) float stockTextureSize[2];

    float boundsFactorOrAngles[2];
    float cachedScale[2];
    alignas(8) float rotationOffset[2];

    alignas(8) float childCross[2];
    uint32_t cachedColor;
    int32_t latchedEnterMode;
    uint32_t blendAndOpacity;
    uint32_t beforeAreaColor;
};
static_assert(sizeof(GpuSprite) == 240);
static_assert(offsetof(GpuSprite, liveCenter) == 96);

enum class TransformOperation : uint32_t {
    Move, RotateAroundPivot, RotateInPlace, ScaleAroundPivot, ScaleInPlace,
    SampleAnchorPose, SampleAnchorPoseAndPosition,
    ResetAreaScale, ApplyAreaScale, SampleAnchorPosition, ResetAreaRotate, ApplyAreaRotate,
    VisitAreaGeometry, FinishAreaGeometry, FollowPlayerY,
};

struct alignas(16) TransformStep {
    ReplayScalar move[2];
    float affine[4];
    float translation[2];
    float pivot[2];
    float returnOffset[2];
    float angle;
    TransformOperation operation;
};
static_assert(sizeof(TransformStep) == 64);
static_assert(offsetof(TransformStep, move) == 0);

struct TransformRange {
    uint32_t start;
    uint32_t count;
};

struct ReplayChunk {
    TransformRange sprites;
    TransformRange commands;
};
static_assert(sizeof(ReplayChunk) == 16);

struct alignas(16) AreaStep {
    float range[4];
    float shape[4];
    float values[3];
    uint32_t flags;
    float variance[4];
    float easingAndFactorVariance[4];
    std::array<int32_t, 4> sections;
};
static_assert(sizeof(AreaStep) == 96);

struct alignas(16) GroupComboGpuState {
    float posMat[4];
    float posOffset[2];
    uint32_t areaModes;
    uint32_t areaGeometryCount;
    float rotMat[4];
    float opacity;
    uint32_t visible;
    uint32_t areaStart;
    uint32_t areaCount;
};
static_assert(sizeof(GroupComboGpuState) == 64);

struct ComboPatch {
    GroupComboGpuState state;
    uint32_t index;
    uint32_t padding[3]{};
};
static_assert(sizeof(ComboPatch) == 80);

#ifdef FEATHER_MOBILE_REPLAY
}
#include "../ios/IosReplay.hpp"
#else
enum class AnchorPose : uint8_t { None, Axes, Full, Position, Affine };

struct GroupComboCpuState {
    GameObject* rep = nullptr;
    uint32_t areaModes = 0;
    bool linkedArea = false;
    bool journalsAreaScale = false;
    bool journalsAreaRotate = false;
    bool tracksAreaVisits = false;
    bool tracksAreaMove = false;
    bool journalsPosition = false;
    bool orderedLinkedRotate = false;
    bool tracksScaleBounds = false;
    bool sampleActivation = false;
    bool linkedVisibility = false;
    bool precisePivotRotation = false;
    bool absoluteAnchorPollAlways = false;
    AnchorPose anchorPose = AnchorPose::None;
    std::array<double, 2> areaMoveLimit{};

    double m00 = 1.0;
    double m01 = 0.0;
    double m10 = 0.0;
    double m11 = 1.0;
    double tx = 0.0;
    double ty = 0.0;
    double rotDeg = 0.0;
    std::vector<int16_t> groups;
    uint64_t repeatedGroups = 0;
    double repStartX = 0.0;
    double repStartY = 0.0;
    bool scales = false;
    bool hasRotated = false;
    bool optimizedMove = false;
    bool savesCenter = false;
};

struct OrderedChunk {
    uint32_t first;
    uint32_t endOrVertexCount;
};
static_assert(sizeof(OrderedChunk) == 8);

struct NodeBatchGroup {
    struct ReplaySplit {
        uint32_t stockEnd;
        uint32_t replayEnd;
    };

    cocos2d::CCSpriteBatchNode* targetBatch = nullptr;
    GLuint textureId = 0;
    cocos2d::ccBlendFunc blend{GL_ONE, GL_ONE_MINUS_SRC_ALPHA};
    bool premultipliedAlpha = true;
    uint32_t spriteOffset = 0;
    uint32_t spriteCount = 0;
    uint32_t firstOrderedChunk = 0;
    uint32_t orderedChunkCount = 0;
    uint32_t firstStitchedCommand = 0;
    uint32_t stitchedCommandCount = 0;
    OrderedChunk directStock{};
    bool nativeOnly = false;
    bool nativeAtlasOnOverflow = false;
    const cocos2d::ccV3F_C4B_T2F_Quad* atlasQuads = nullptr;
    uint32_t atlasQuadCount = 0;
    uint64_t atlasRevision = 0;
    geode::Ref<cocos2d::CCTextureAtlas> pendingNativeAtlas;
    std::vector<uint64_t> flatStockOrder;
    std::vector<ReplaySplit> flatReplaySplits;

    bool hasDraws() const { return orderedChunkCount || directStock.endOrVertexCount; }
};

struct ExtraColorSlot {
    bool isGroupPulse = false;
    uint32_t baseSlot = 0;
    cocos2d::ccHSVValue hsv{};
    std::vector<int16_t> pulseGroups;
    bool mainColor = true;
    uint32_t opacitySlot = UINT32_MAX;
};

struct BoundsFixtureActivity {
    bool active;
    cocos2d::CCRect rectangle;
};

namespace setup {
struct InitContext;
struct SortedBatch;
struct HeldInput;
namespace census { struct Census; }
struct SpriteClassification;
}

class GpuStaticRenderer {
public:
    static constexpr float kLinkProgress = 99.5f;

    std::generator<float> initSteps(PlayLayer* layer, bool keepNativeDecorations, bool forceReplay, bool staged);
    void shutdown();
    void reportStageProfile();
    void reportOverdrawPass();
    GpuStageProfile* stageProfile() { return profileStages_ ? &stageProfile_ : nullptr; }

    void beginReset(PlayLayer* layer);
    void finishReset();
    void syncVisibilityWarp();
    void savePracticeCheckpoint(PlayLayer* layer, CheckpointObject* checkpoint, bool fromCreate = false);
    void onCheckpointStored(PlayLayer* layer, CheckpointObject* checkpoint);
    void restorePracticeCheckpoint(PlayLayer* layer, CheckpointObject* checkpoint);
    void populateSerializedCheckpoint(PlayLayer* layer, CheckpointObject* checkpoint);
    void prunePracticeCheckpoints(const PlayLayer* layer);
    bool detachedMultiTarget(const GJBaseGameLayer* layer, int group) const;
    void onVisibility(const PlayLayer* layer);
    void invalidateReplay() {
        lastComputedFrame_ = UINT32_MAX;
        replayCache_.valid = false;
    }
    void onEffectUpdate(const GJEffectManager* effects);
    void noteResolvedHeldFrame(EnhancedGameObject* object);
    void reportHeldFrames() const;
    void finishVisibility(PlayLayer* layer, float dt);
    void finishAreaGeometry(const GJBaseGameLayer* layer, bool visibleFrame);
    void beginArea(const GJBaseGameLayer* layer, GJAreaActionType type);
    void onArea(const GJBaseGameLayer* layer, const EnterEffectInstance& instance, cocos2d::CCPoint center,
                GJAreaActionType type, bool targetGroups, std::optional<std::array<int32_t, 4>> sections = std::nullopt);
    bool hasLinkedMove(int route) const { return linkedMoveRoutes_.contains(route); }
    void onLinkedMove(cocos2d::CCArray* targets, float dx, float dy);
    void onLinkedArea(const GJBaseGameLayer* layer, cocos2d::CCArray* targets, GJAreaActionType type, float angle);
    void onLinkedVisual(const GJBaseGameLayer* layer, EnterEffectInstance& instance,
                        cocos2d::CCPoint center, GJAreaActionType type);
    void onAreaFade(const GJBaseGameLayer* layer, std::vector<EnterEffectInstance>& effects);
    void onGroupMoved(cocos2d::CCArray* objects, double dx, double dy);
    void onGroupMovedById(int groupId, double dx, double dy);
    void markGroupPositionAnchorsDirty(int groupId);
    void onGroupRotated(cocos2d::CCArray* objects, const float* affine, const float* params);
    void onGroupRotatedInPlace(cocos2d::CCArray* objects, float angle);
    void journalPlayerFollow(float dt);
    void onGroupScaled(cocos2d::CCArray* objects, const TransformStep& step);

    enum class EmptyAtlasVisit { native, replay, skip };
    EmptyAtlasVisit emptyAtlasVisit(cocos2d::CCSpriteBatchNode* batchNode);
    bool suppressNativeAtlasAttachment(const cocos2d::CCNode* sprite) const;
    bool hasStandaloneLiveSpriteAncestor(const cocos2d::CCNode* node) const;
    bool drawInterleaved(cocos2d::CCSpriteBatchNode* batchNode);
    void restoreNativeAtlases();
    void dumpDiagnostics() const;
    void dumpLiveDiffDiagnostics(int attempt, double levelTime, uint32_t diffPixels,
                                 const std::array<float, 4>& worldBox, bool hasWorldBox) const;
    std::unordered_map<uint32_t, BoundsFixtureActivity> readBoundsFixtureActivity() const;

    bool isActive() const noexcept { return active_; }
    bool lastFrameReusedCache() const noexcept { return lastFrameReusedCache_; }
    bool isFeatherExtrapCompiled() const noexcept { return featherExtrapCompiled_; }
    bool ownsLayer(const GJBaseGameLayer* layer) const noexcept { return layer_ == layer; }
    bool ownsExtrapolationRoot(const cocos2d::CCNode* node) const noexcept { return active_ && isPromotedRoot(node); }
    void onFeatherExtrapTick(int ticksRan, bool snapped);
    void beginFeatherExtrapDraw(double alpha, double subTickSec);
    void endFeatherExtrapDraw();
    void reportFeatherExtrapDiag() const;
    size_t pendingBoundsCount() const noexcept { return pendingBounds_.size(); }
    size_t promotedCount() const noexcept { return promotedCount_; }
    size_t classifiedCount() const noexcept { return classifiedCount_; }

private:
    friend struct setup::SpriteClassification;

    bool checkInitPreconditions(setup::InitContext& ctx);
    void snapshotChannelBlending(setup::InitContext& ctx);
    void readInitCapabilities(setup::InitContext& ctx);
    void buildTriggerGraph(setup::InitContext& ctx);
    void prepareClassification(setup::InitContext& ctx);
    template <bool Observe> struct ClassificationPass;
    std::generator<float> classifySprites(setup::InitContext& ctx);
    template <bool Observe>
    std::generator<float> classifySpritesImpl(setup::InitContext& ctx, setup::census::Census* audit);
    bool acceptReplayCoverage(setup::InitContext& ctx);
    bool prepareReplayPrograms(setup::InitContext& ctx);
    void detachPromotedObjects(setup::InitContext& ctx);
    void buildComboRoutes(setup::InitContext& ctx);
    void detachGroupRoutes(setup::InitContext& ctx);
    std::generator<float> packSprites(setup::InitContext& ctx);
    void registerPendingHeldFrames(setup::InitContext& ctx);
    void indexReplayRoots(setup::InitContext& ctx);
    void buildNodeGroups(setup::InitContext& ctx);
    std::generator<float> uploadReplayBuffers(setup::InitContext& ctx, bool useStitch, bool usePatches);
    std::generator<float> prepareOverdrawPass(setup::InitContext& ctx);
    void logInitSummary(setup::InitContext& ctx);

    bool areProgramsReady() const;
    bool finishComputePrograms();
    bool submitComputePrograms(bool rotatedScale, bool affineChildren, bool customGlow,
                               bool specialBounds, bool areaVariance, bool screenFlip, bool audioScale,
                               bool classicScaleHandoff, bool spritePatches, bool fractionalCorners, bool blackChildOpacity,
                               bool rotatingDetail);
    NodeBatchGroup* findNodeGroup(cocos2d::CCSpriteBatchNode* batchNode);
    const NodeBatchGroup* findNodeGroup(cocos2d::CCSpriteBatchNode* batchNode) const;
    void drawChunks(const NodeBatchGroup& group);
    bool shouldFlushConsolidatedAdditive(const NodeBatchGroup& group) const;
    void ensureFrameComputed(bool visibilityOnly);
    struct FrameInput {
        ComputeBuffer handle;
        size_t capacity = 0;
        uint32_t lastReadFrame = UINT32_MAX;
        std::vector<std::byte> uploaded;

        void update(std::span<const std::byte> bytes, uint32_t frame);
    };
    struct AreaInput : FrameInput {
        uint64_t tableVersion = 0;
    };
    struct AtlasUpload {
        uint64_t revision = 0;
        uint32_t firstQuad = 0;
        bool complete = false;
    };
    using ColorValue = std::array<float, 4>;
    struct ColorInput {
        ComputeBuffer handle;
        uint32_t lastReadFrame = UINT32_MAX;
        std::vector<uint8_t> dirty;
        std::vector<uint32_t> dirtyPages;
        std::vector<ColorValue> denseSources;

        void markChanged(uint32_t slot);
        size_t update(std::span<const ColorValue> colors, size_t denseSlots, uint32_t frame);
    };
    struct FrameBuffers : ReplayBuffers {
        size_t stockQuadCapacity = 0;
        size_t orderedChunkCapacity = 0;
        FrameInput stitchRanges;
        FrameInput orderedChunks;
        ColorInput color;
        FrameInput blend;
        AreaInput area;
        AreaInput areaJournal;
        FrameInput enter;
        std::vector<cocos2d::ccV3F_C4B_T2F_Quad> uploadedQuads;
        std::vector<AtlasUpload> atlasUploads;
    };
    struct QuadIndexRange {
        uint32_t firstChunk;
        uint32_t chunkCount;
        uint32_t firstQuad;
        uint32_t destination = 0;
    };
    static_assert(sizeof(QuadIndexRange) == 16);
    void allocateFrameBuffers(FrameBuffers& buffers);
    void prepareOrderedChunks(FrameBuffers& buffers);
    struct AreaDispatch;
    void journalAreaStep(GJAreaActionType type, const AreaDispatch& dispatch, const EnterEffectInstance* side = nullptr);
    void recordAreaDispatch(const EnterEffectInstance& instance, cocos2d::CCPoint center,
                            GJAreaActionType type, std::span<const uint32_t> combos,
                            std::optional<std::array<int32_t, 4>> sections = std::nullopt,
                            std::optional<float> linkedProgress = std::nullopt);
    void buildSectionBounds(std::span<const GpuSprite> sprites, std::span<const setup::SortedBatch> batches);
    void updateSectionBoundsFromJournal();
    void updateAreaMoveBounds();
    std::array<double, 2> linkedAreaPadding(uint32_t combo, const std::array<double, 4>& center) const;
    void markSectionTileDirty(uint32_t index);
    void refreshSectionTileMargin(uint32_t index);
    void setSectionTileSections(uint32_t index, const std::array<GLint, 4>& sections);
    void updateDirtySectionTiles();
    void selectSectionTiles();
    void uploadOrderedChunks(FrameBuffers& buffers, uint32_t frame);
    void stitchDrawCommands(FrameBuffers& buffers, uint32_t frame, GpuElapsedScope& elapsed);
    void restoreNativeAtlas(NodeBatchGroup& group);
    std::vector<uint32_t> packDenseColorSlots();
    void buildColorDependencies();
    void queueColorSlot(uint32_t slot, bool forceQueue = false);
    void activateTileColors(uint32_t tileIndex);
    void deactivateTileColors(uint32_t tileIndex);
    void updateColorSlot(uint32_t slot, cocos2d::ccColor3B rgb, float opacity);
    void updateColors(GJEffectManager& effects, bool selectedOnly = false);
    void updateDenseColors(ColorInput& input, bool useCocosProgramCache);
    void updateComboInputs(GJEffectManager* effects, bool selectedOnly);
    void uploadComboInputs(bool useCocosProgramCache);
    enum class AnchorVisit { Draw, Visibility, Checkpoint };
    void sampleReplayAnchors(AnchorVisit visit);
    void sampleExtrapDrawAnchors();
    void clearExtrapOffsets();
    void applyFeatherExtrapGpuState();
    void restoreFeatherExtrapCpuMirrors();
    void clearFeatherExtrapHistory();
    struct PackedComboRef;
    void recordComboExtrapRot(PackedComboRef ref, float dAngleDeg, float orbitRad, float pivotX, float pivotY);
    void recordComboExtrapScale(PackedComboRef ref, float sx, float sy, bool hasPivot, float pivotX, float pivotY);
    void indexPromotedRoots(const std::vector<const cocos2d::CCNode*>& roots, std::span<const setup::HeldInput> held);
    void addPromotedRoot(const cocos2d::CCNode* root);
    bool isPromotedRoot(const cocos2d::CCNode* root) const;
    struct LiveSpriteRoot {
        uint32_t id;
        bool standalone;
    };
    struct IndexedLiveSpriteRoot {
        const cocos2d::CCNode* node = nullptr;
        LiveSpriteRoot root{};
    };
    void indexLiveSpriteRoots(std::span<const IndexedLiveSpriteRoot> roots);
    const LiveSpriteRoot* findLiveSpriteRoot(const cocos2d::CCNode* node) const;
    void dispatchTransformReplay(bool useCocosProgramCache);
    void flushCheckpointTransforms();
    void prepareEnter(GJEffectManager* effects);
    void prepareAreaCombos();
    void clearAreaResets();
    void refreshAreaTables();
    void uploadAreaSteps(AreaInput& input, std::span<const AreaStep> steps, uint32_t frame);
    void refreshVariance();
    std::vector<GpuSprite> readSprites() const;
    void recordTransformStep(uint32_t combo, const TransformStep& step, unsigned repeats);
    void queueTransformStep(uint32_t combo, const TransformStep& step);
    void clearTransformJournal();
    void syncReplayAnchor(uint32_t combo);

    struct HeldReplayQuad {
        cocos2d::CCSprite* sprite;
        cocos2d::CCNode* parent;
        cocos2d::CCTexture2D* texture;
        cocos2d::CCSize size;
        cocos2d::CCSize content;
        cocos2d::CCPoint offset;
        cocos2d::CCPoint anchor;
        cocos2d::CCAffineTransform transform;
        uint32_t index;
        bool radius;
    };
    void resolveHeldFrames(PlayLayer* layer, bool atDraw = false);
    void detachResolvedHeldFrames(PlayLayer* layer);
    void dispatchHeldFramePatches(bool useCocosProgramCache);
    using SpritePatch = std::array<uint32_t, 2>;
    void dispatchSpritePatches(std::span<const SpritePatch> patches, bool useCocosProgramCache);
    void flushBoundsPatches();
    struct PendingBounds {
        GameObject* object;
        uint32_t spriteIndex;
    };

    struct alignas(16) ResetSeed {

        static constexpr uint32_t absolutePose = 1u << 31u;
        static constexpr uint32_t resetDetailAffine = 1u << 30u;
        static constexpr uint32_t slotCenter = 1u << 29u;
        static constexpr uint32_t slotAngles = 1u << 28u;
        static constexpr uint32_t slotScale = 1u << 27u;
        static constexpr uint32_t slotExtra = 1u << 26u;
        static constexpr uint32_t slotOffsetMask = (1u << 26u) - 1u;
        static constexpr uint32_t noSlot = slotOffsetMask;

        double center[2];
        float scale[2], rounded[2], angles[2], baseAngles[2], rotationOffset[2], cachedScale[2];
        float margin;
        uint32_t color, beforeArea, route;
    };
    static_assert(sizeof(ResetSeed) == 80);
    static_assert(offsetof(ResetSeed, center) == 0);
    struct SectionSnapshot {
        std::vector<std::array<double, 4>> centers;
        std::vector<uint8_t> disks;
        std::vector<uint32_t> unbounded;
    };
    enum class ReplayAction : uint32_t { Restart, Save, Restore };
    void dispatchReset(ReplayAction action, ComputeBuffer snapshot);
    void saveSectionSnapshot(SectionSnapshot& state) const;
    void restoreSectionSnapshot(const SectionSnapshot& state);
    void rebuildSectionBoundsFromCenters(std::span<const std::array<double, 2>> centers,
                                         std::span<const uint8_t> scaledSprites, SectionSnapshot& out);

    struct ReplayCenter { double x, y; };
    struct CpuTransform {
        double m00, m01, m10, m11, tx, ty, rotDeg;
        bool hasRotated;
    };
    struct PendingDeferredMove {
        cocos2d::CCArray* objects;
        double dx, dy;
    };
    struct RendererCheckpoint {
        RendererCheckpoint() = default;
        RendererCheckpoint(const RendererCheckpoint&) = delete;
        RendererCheckpoint& operator=(const RendererCheckpoint&) = delete;
        ~RendererCheckpoint();

        ComputeBuffer snapshot;
        std::vector<uint32_t> spilledDelta;
        ComputeBuffer readback;
        ComputeFence readbackFence = nullptr;
        const uint32_t* readbackWords = nullptr;
        uint64_t lastUse = 0;
        SectionSnapshot sections;
        std::vector<ReplayCenter> centers;
        std::vector<uint32_t> displaced;
        std::vector<CpuTransform> transforms;
        std::vector<PendingDeferredMove> pendingDeferredMoves;
        uint32_t syncedVisit = 0;
        bool serializedPopulated = false;
    };

    static constexpr size_t kHotPracticeCheckpoints = 1;
    void spillPracticeCheckpoints();
    bool promotePracticeCheckpoint(RendererCheckpoint& checkpoint);
    void completePracticeSpills();
    void encodeSpilledCheckpoint(RendererCheckpoint& checkpoint, const uint32_t* words, size_t count);
    bool readCheckpointWords(RendererCheckpoint& checkpoint, std::vector<uint32_t>& words);
    void restoreExternalCheckpoint(PlayLayer* layer, CheckpointObject* checkpoint);
    size_t pendingPracticeSpills_ = 0;
    std::vector<uint32_t> baselineCheckpoint_;

    std::unordered_map<const CheckpointObject*, RendererCheckpoint> practiceCheckpoints_;
    uint64_t practiceCheckpointUses_ = 0;
    SectionSnapshot initialSections_;
    GLuint resetProgram_ = 0;
    GLint uResetRangesLoc_ = -1;
    GLint uResetModeLoc_ = -1, uResetCountLoc_ = -1, uResetClocksLoc_ = -1, uResetClockBaseLoc_ = -1;
    ComputeBuffer resetSeedSsbo_;
    ComputeBuffer resetClockSsbo_;
    uint32_t clockCount_ = 0;
    uint32_t checkpointWords_ = 0;
    uint32_t areaPositionCount_ = 0;

    using AreaSideRoutes = std::unordered_map<uint32_t, uint32_t>;
    std::unordered_map<const EnterEffectObject*, AreaSideRoutes> areaSideRoutes_;
    std::vector<SpritePatch> variancePatches_;
    bool resetPending_ = false;
    PlayLayer* layer_ = nullptr;
    bool active_ = false;
    bool profileStages_ = false;
    bool profileGpuElapsed_ = false;
    GpuElapsedQueries elapsedQueries_;
    bool stageProfileReported_ = false;
    GpuStageProfile stageProfile_;
    bool ordinaryEdgeFade_ = false;
    bool skipGuards_ = false;
    bool fixRenderBugs_ = false;
    bool stripGlow_ = false;
    bool cullDeco_ = false;
    bool potatoMode_ = false;
    bool keepNativeDecorations_ = false;
    std::vector<uint8_t> suppressAttachmentById_;
    std::vector<const cocos2d::CCNode*> suppressAttachmentOverflow_;

    std::vector<std::vector<GameObject*>> emitterStacks_;

    std::unordered_set<const GameObject*> sectionOrderResidents_;
    size_t sectionOrderRetained_ = 0;

    std::vector<GameObject*> sectionOrderParked_;
    void parkSectionOrderObjects();

    std::vector<std::pair<double, double>> emitterTravel_;
    std::vector<GameObject*> orderFollowers_;
    bool followersInSections_ = false;
    void updateFollowerSections(bool reset = false);
    void orderEmitterSections();
    struct FontGuard {
        struct Root {
            cocos2d::CCRect rect;
            GameObject* object;
            unsigned quads;
        };
        std::vector<Root> roots;
        size_t budget = 0;
        float safeWidth = 0;
    };
    std::vector<FontGuard> fontGuards_;
    void checkFontVisibility();
    bool shaderLevel_ = false;
    bool replayTransforms_ = false;
    bool trackCpuTransforms_ = false;
    size_t promotedCount_ = 0;
    size_t classifiedCount_ = 0;
    uint32_t totalSprites_ = 0;
    uint32_t totalPromotedQuads_ = 0;
    uint32_t totalChunks_ = 0;
    unsigned int lastComputedFrame_ = 0xFFFFFFFFu;
    unsigned int lastSaveCkptFrame_ = 0xFFFFFFFFu;
    bool lastFrameReusedCache_ = false;
    bool lastSaveCkptRanVisOnly_ = false;
    size_t moveCallCount_ = 0;
    size_t rotCallCount_ = 0;
    size_t scaleCallCount_ = 0;

    std::vector<NodeBatchGroup> nodeGroups_;
    std::unique_ptr<GpuSprite[]> cpuSprites_;
    std::vector<std::pair<uint32_t, GameObject*>> varianceSprites_;
    bool areaUsesVariance_ = false;
    std::vector<std::vector<TransformStep>> pendingTransforms_;
    std::vector<uint32_t> pendingTransformCombos_;
    std::vector<uint8_t> pendingComboBoundsFlags_;
    std::vector<TransformStep> transformSteps_;
    std::vector<TransformRange> replaySpriteRanges_;
    std::vector<ReplayChunk> replayChunks_;
    std::vector<std::array<std::vector<AreaStep>, 5>> pendingAreas_;
    std::vector<uint8_t> activeAreaModes_;
    struct AreaDispatch {
        AreaStep step;
        std::span<const uint32_t> combos;

        int targetGroup = 0;
    };
    std::array<std::vector<AreaDispatch>, 5> areaDispatches_;
    uint8_t changedAreaDispatches_ = 0;
    uint32_t lastAreaFadeCounter_ = 0;
    std::unordered_map<cocos2d::CCArray*, std::vector<uint32_t>> linkedAreaCombos_;
    std::unordered_set<int> linkedMoveRoutes_;
    struct LinkedSample {
        GameObject* pivot;
        std::span<const uint32_t> combos;
    };
    std::unordered_map<int, std::vector<LinkedSample>> linkedVisuals_;
    std::unordered_map<cocos2d::CCArray*, std::vector<uint32_t>> linkedVisualCombos_;
    std::unordered_map<cocos2d::CCArray*, std::vector<uint32_t>> linkedMotionCombos_;
    std::array<std::vector<uint32_t>, 5> activeAreaCombos_;
    std::vector<AreaStep> areaSteps_;
    std::vector<AreaStep> areaJournalSteps_;
    std::vector<uint32_t> areaScaleJournalCombos_;
    std::vector<uint32_t> areaRotateJournalCombos_;
    std::vector<uint8_t> areaResetModes_;
    std::vector<uint32_t> areaVisits_;
    std::vector<uint32_t> previousAreaVisits_;
    std::vector<float> areaTables_;
    uint64_t areaTableVersion_ = 0;
    bool areaUsesEasing_ = false;
    bool areaAxesDeferred_ = false;
    std::optional<float> areaVarianceLimit_;
    std::vector<int> spriteObjIds_;
    std::vector<GameObject*> spriteObjects_;
    std::unordered_set<const GameObject*> detachedSectionObjects_;
    std::unordered_set<const GameObject*> detachedGroupObjects_;
    std::vector<uint64_t> spriteOrder_;
    std::unordered_set<const cocos2d::CCNode*> potatoNativeDecorations_;
    std::vector<PendingBounds> pendingBounds_;
    std::unordered_set<GameObject*> boundsReady_;
    std::unordered_set<GameObject*> boundsDetachedReady_;
    std::unordered_set<cocos2d::CCArray*> boundsAffectedGroups_;
    std::unordered_map<EnhancedGameObject*, std::vector<HeldReplayQuad>> pendingHeldFrames_;
    std::vector<EnhancedGameObject*> readyHeldFrames_;
    std::vector<EnhancedGameObject*> pendingHeldById_;
    uint32_t firstPendingHeldId_ = 0;
    std::vector<GameObject*> heldFramesToDetach_;
    unsigned heldDetachAge_ = 0;
    std::vector<SpritePatch> heldFramePatches_;
    std::vector<SpritePatch> boundsPatches_;
    struct HeldCenterSample {
        GameObject* object;
        uint32_t index;
        size_t firstWord;
    };
    std::vector<HeldCenterSample> heldCenterSamples_;
    size_t resolvedHeldFrames_ = 0;
    size_t resolvedAreaHeldFrames_ = 0;
    size_t incompatibleHeldFrames_ = 0;
    uint32_t firstPromotedRootId_ = 0;
    std::vector<const cocos2d::CCNode*> promotedRootsById_;
    std::vector<const cocos2d::CCNode*> promotedRootOverflow_;
    std::vector<OrderedChunk> promotedChunks_;
    struct SectionBounds {
        std::array<double, 4> center;
        std::array<double, 2> totalPad;
        std::array<GLint, 4> cachedSections;
        uint32_t tile;
        uint32_t linkedCombo;
        uint8_t motionFlags;
        std::array<float, 4> pivotOffset;
        double padding;
    };
    struct SectionTile {
        TransformRange sprites;
        TransformRange bounds;
        TransformRange combos;
        TransformRange extraColors{};
        std::array<GLint, 4> sections;
        std::array<GLint, 4> staticSections = {INT_MAX, INT_MAX, INT_MIN, INT_MIN};
        uint32_t unboundedAreaMoves = 0;
        bool dirty = false;
        bool wasInSections = false;
        bool colorSelected = false;
        bool refreshMargin = false;
        bool activationOnly = false;
        uint16_t activeMembers = 0;
    };
    struct SectionTileWord {
        uint64_t wide = 0;
        uint64_t areaUnbounded = 0;
        uint64_t active = 0;
        uint64_t refresh = 0;
        uint64_t candidates = 0;
    };
    struct SectionBucketWord {
        uint32_t index;
        uint64_t tiles;
    };
    std::vector<SectionBounds> sectionBounds_;
    std::vector<SectionTile> sectionTiles_;
    struct ActivationCombo {
        GameObject* representative;
        std::vector<uint32_t> tiles;
        bool linkedVisibility;
        bool enabled = false;
    };
    std::vector<ActivationCombo> activationCombos_;
    std::vector<std::vector<uint32_t>> affineTilesByCombo_;
    void updateTileActivation(std::span<const uint32_t> tiles, bool enabled);
    std::vector<uint32_t> dirtySectionTiles_;
    std::unordered_map<GLint, std::vector<SectionBucketWord>> sectionTileBuckets_;
    std::vector<SectionTileWord> sectionTileWords_;
    std::vector<TransformRange> keptSectionRanges_;
    std::vector<uint32_t> chunkCombos_;
    std::vector<uint32_t> chunkExtraColors_;
    std::vector<uint32_t> alwaysActiveExtraColorSlots_;
    std::vector<uint32_t> retiringColorTiles_;
    std::vector<uint32_t> comboSeenFrame_;
    std::vector<uint32_t> selectedCombos_;
    std::vector<uint32_t> selectedAffineCombos_;
    std::vector<uint32_t> allAffineCombos_;
    std::vector<uint32_t> selectedAreaCombos_;
    uint32_t comboSelection_ = 0;
    std::vector<std::array<double, 2>> activeAreaMoveBounds_;
    std::vector<uint32_t> unboundedAreaMoves_;
    std::vector<uint32_t> nextUnboundedAreaMoves_;
    std::vector<std::pair<size_t, bool>> areaMoveEasings_;
    bool areaMoveBoundsDirty_ = false;
    bool sectionTilesDirty_ = true;
    bool selectedSectionsValid_ = false;
    std::array<GLint, 4> selectedSections_{};
    std::array<GLint, 4> selectedSectionWindow_{};
    std::vector<TransformRange> comboBoundRanges_;
    std::vector<uint32_t> tileBoundIndices_;
    std::vector<uint8_t> comboHasMarginBounds_;
    struct ScaleMarginEntry {
        GameObject* rep;
        uint32_t combo;
        uint8_t visible;
    };
    std::vector<ScaleMarginEntry> scaleMarginEntries_;
    bool hasUnboundedTiles_ = false;
    std::array<float, 2> staticSectionFactors_{};
    std::array<GLint, 4> lastChunkSections_{};
    bool hasScreenSprites_ = false;
    bool buildSectionBounds_ = false;
    bool chunkSectionsValid_ = false;
    std::vector<OrderedChunk> orderedChunks_;

    std::vector<OrderedChunk> chunkUpload_;
    GpuOverdrawPass overdrawPass_;
    GpuConsolidatedAdditive consolidatedAdditive_;
    bool overdrawPassWanted_ = false;
    bool overdrawPassReported_ = false;
    std::vector<uint64_t> flatStockOrder_;
    std::vector<QuadIndexRange> stitchRanges_;
    struct DetailDepth { uint32_t first, end; };
    std::vector<DetailDepth> detailDepths_;
    std::vector<QuadIndexRange> detailRanges_;
    ComputeBuffer arrivalSsbo_;
    GLuint arrivalProgram_ = 0;
    GLint uArrivalPass_ = -1, uArrivalStart_ = -1;
    uint32_t arrivalPass_ = 1, arrivalSlots_ = 0;
    bool hasDualBlend_ = false;
    bool hasArrivalSort_ = false;
    std::vector<TransformRange> dirtyStockQuads_;
    uint32_t stockQuadCount_ = 0;
    std::unordered_map<const cocos2d::CCNode*, LiveSpriteRoot> liveSpriteRoots_;
    uint32_t firstLiveSpriteRootId_ = 0;
    std::vector<IndexedLiveSpriteRoot> liveSpriteRootsById_;
    size_t liveOnlyBatches_ = 0;
    size_t stockQuadCapacity_ = 0;
    size_t orderedChunkCapacity_ = 0;
    std::vector<ExtraColorSlot> extraColorSlots_;
    struct FlatColorSlot {
        uint32_t baseSlot = 0;
        uint32_t opacitySlot = UINT32_MAX;
        uint32_t pulseFirst = 0;
        uint16_t pulseCount = 0;
        uint8_t isGroupPulse = 0;
        uint8_t mainColor = 1;
        cocos2d::ccHSVValue hsv{};
    };
    struct PulseSlotEntry {
        int group;
        const std::vector<uint32_t>* slots;
    };
    std::vector<FlatColorSlot> flatColorSlots_;
    std::vector<int16_t> pulseGroupStorage_;
    std::vector<int> activeColorChannels_;
    std::vector<std::vector<uint32_t>> colorDependents_;
    std::unordered_map<int, std::vector<uint32_t>> pulseColorSlots_;
    std::vector<const std::vector<uint32_t>*> pulseColorSlotsByGroup_;
    std::vector<PulseSlotEntry> previousPulseGroups_;
    std::vector<uint8_t> activePulseGroups_;
    struct PulseColorMemo {
        uint64_t key = 0;
        uint32_t visit = 0;
        cocos2d::ccColor3B result{};
    };
    std::array<PulseColorMemo, 2048> pulseColorMemo_{};
    uint32_t pulseColorVisit_ = 0;
    std::vector<std::vector<uint32_t>> pendingColorSlots_;
    std::vector<uint32_t> colorSlotDepth_;

    std::vector<uint8_t> colorSlotState_;
    std::vector<uint32_t> slotOnScreenCount_;
    std::vector<uint64_t> pulseOrderBits_;
    bool forceQueueColors_ = false;
    std::vector<cocos2d::ccColor3B> slotColors_;
    std::vector<uint32_t> hsvInputs_;
    std::vector<ColorValue> colorBuffer_;
    std::vector<uint32_t> colorBlending_;
    struct DenseColorRange {
        uint32_t sourceSlot;
        TransformRange slots;
    };
    struct alignas(32) DenseColorUpdate {
        std::array<double, 4> hsv;
        ColorValue color;
        std::array<uint32_t, 4> range;
    };
    static_assert(sizeof(DenseColorUpdate) == 64);
    std::vector<DenseColorRange> denseColorRanges_;
    std::vector<DenseColorUpdate> denseColorUpdates_;
    size_t denseColorSlots_ = 0;
    GLuint denseColorProgram_ = 0;
    ComputeBuffer denseColorSsbo_;
    ComputeBuffer denseColorUpdateSsbo_;
    GLint uDenseCountLoc_ = -1;
    GLint uDenseFirstGroupLoc_ = -1;
    std::vector<GroupComboCpuState> comboCpu_;
    std::vector<GroupComboGpuState> comboGpu_;
    std::vector<uint32_t> representativeCombos_;
    struct PositionAnchorRoute {
        GameObject* rep;
        uint32_t comboIndex;
        bool areaMoved;
        bool journaledTranslation;
        bool pollAlways;
    };
    struct AbsoluteAnchorRoute {
        GameObject* rep;
        uint32_t comboIndex;
        bool sampleActivation;
        bool pollAlways;
        bool active = false;
        double x = 0.0, y = 0.0;
    };
    struct PoseAnchorRoute {
        GameObject* rep;
        uint32_t comboIndex;
        bool sampleCenter;
        std::array<float, 6> pose{};
    };
    double anchorLevelTime_ = -1.0;
    uint32_t anchorCommand_ = 0;
    std::array<float, 4> anchorPose_{};
    std::vector<ReplayCenter> replayCenters_;
    struct ComboRepRoute {
        GameObject* rep;
        float opacity = 1.0f;
        AnchorPose anchorPose{};
        bool hasArea = false;
        bool sampleActivation = false;
        bool nativeActive : 1 = false;
        bool affineActive : 1 = false;
        bool linkedVisibility : 1 = false;
        bool visible : 1 = true;
    };
    static_assert(sizeof(PositionAnchorRoute) == 16);
    static_assert(sizeof(AbsoluteAnchorRoute) == 32);
    static_assert(sizeof(PoseAnchorRoute) == 40);
    static_assert(sizeof(ComboRepRoute) == 16);
    std::vector<PositionAnchorRoute> positionAnchorRoutes_;
    size_t pollAlwaysAnchorCount_ = 0;
    std::vector<uint32_t> positionAnchorByCombo_;
    std::vector<uint32_t> dirtyPositionAnchors_;
    std::vector<uint8_t> positionAnchorDirty_;
    bool pollAllPositionAnchorsNext_ = true;
    void markComboPositionAnchorDirty(uint32_t comboIndex);
    std::vector<AbsoluteAnchorRoute> absoluteAnchorRoutes_;
    size_t sampleActivationAbsAnchorCount_ = 0;
    size_t pollAlwaysAbsAnchorCount_ = 0;
    std::vector<uint32_t> absoluteAnchorByCombo_;
    std::vector<uint32_t> dirtyAbsoluteAnchors_;
    std::vector<uint8_t> absoluteAnchorDirty_;
    std::vector<PoseAnchorRoute> poseAnchorRoutes_;
    std::vector<ComboRepRoute> comboRepRoutes_;
    struct GroupOpacitySample {
        float value;
        uint32_t visit;
    };
    std::vector<GroupOpacitySample> groupOpacitySamples_;
    uint32_t groupOpacityVisit_ = 0;
    std::vector<uint32_t> areaCombos_;
    std::vector<uint32_t> dirtyCombos_;
    std::vector<uint8_t> comboDirty_;
    std::vector<ComboPatch> comboPatches_;
    bool initializeGroupBuffer_ = true;
    std::unordered_map<int16_t, std::vector<uint32_t>> groupToCombos_;
    std::unordered_map<int, std::vector<uint32_t>> followYCombos_;

    std::unordered_map<int, std::vector<uint32_t>> areaGroupToCombos_;
    template <typename Value>
    class FlatPtrMap {
    public:
        struct Entry {
            const void* key = nullptr;
            Value value{};
        };

        void clear() {
            entries_.clear();
            mask_ = 0;
            shift_ = 64;
        }

        template <typename Emit>
        void build(size_t count, Emit&& emit) {
            entries_.clear();
            mask_ = 0;
            shift_ = 64;
            if (!count) return;
            size_t cap = 16;
            unsigned bits = 4;
            while (cap < count * 2) {
                cap <<= 1;
                ++bits;
            }
            entries_.resize(cap);
            mask_ = cap - 1;
            shift_ = 64u - bits;
            emit([this](const void* key, Value value) {
                if (!key) return;
                size_t slot = hash(key);
                while (entries_[slot].key && entries_[slot].key != key) slot = (slot + 1) & mask_;
                entries_[slot] = {key, value};
            });
        }

        const Value* find(const void* key) const noexcept {
            if (!mask_ || !key) return nullptr;
            size_t slot = hash(key);
            for (;;) {
                const auto& entry = entries_[slot];
                if (entry.key == key) return &entry.value;
                if (!entry.key) return nullptr;
                slot = (slot + 1) & mask_;
            }
        }

    private:
        size_t hash(const void* key) const noexcept {
            return (reinterpret_cast<uintptr_t>(key) * 11400714819323198485ull) >> shift_;
        }

        std::vector<Entry> entries_;
        size_t mask_ = 0;
        unsigned shift_ = 64;
    };

    static constexpr uint16_t kPackedJournaledTranslation = 1u << 0;
    static constexpr uint16_t kPackedFixedX = 1u << 1;
    static constexpr uint16_t kPackedPrecisePivot = 1u << 2;
    static constexpr uint16_t kPackedSkipAnchor = 1u << 3;
    static constexpr uint16_t kPackedDirtyAbsAnchor = 1u << 4;
    struct PackedComboRef {
        uint32_t comboIdx;
        uint16_t repeats;
        uint16_t flags;
    };
    static_assert(sizeof(PackedComboRef) == 8);
    struct FlatMoveRoute {
        uint32_t ordStart = 0;
        uint32_t ordCount = 0;
        uint32_t lnkStart = 0;
        uint32_t lnkCount = 0;
    };
    struct FlatComboRange {
        uint32_t start = 0;
        uint32_t count = 0;
    };
    struct MoveComboRoute {
        std::span<const uint32_t> ordinary;
        std::span<const uint32_t> linked;
        int16_t group = 0;
    };
    std::unordered_map<cocos2d::CCArray*, MoveComboRoute> moveArrayToCombos_;

    std::vector<std::vector<uint32_t>> ordinaryMotionRoutes_;
    std::unordered_map<cocos2d::CCArray*, int16_t> rotArrayToGroup_;
    std::unordered_set<int> multiTargetGroups_;
    std::unordered_map<cocos2d::CCArray*, int16_t> scaleArrayToGroup_;
    std::vector<PackedComboRef> flatMoveCombos_;
    FlatPtrMap<FlatMoveRoute> flatMoveRoutes_;
    std::vector<PackedComboRef> flatRotCombos_;
    FlatPtrMap<FlatComboRange> flatRotRoutes_;
    std::vector<PackedComboRef> flatScaleCombos_;
    FlatPtrMap<FlatComboRange> flatScaleRoutes_;
    std::vector<uint8_t> initBlending_;

    GLuint computeProgram_ = 0;
    cocos2d::CCGLProgram* standardBatchProgram_ = nullptr;
    GLint standardBatchMvpLoc_ = -1;
    struct TransformProgram {
        GLuint handle = 0;
        GLint firstChunk = -1, sectionFactor = -1;
    };
    TransformProgram transformProgram_, positionProgram_;
    GLuint stitchProgram_ = 0;
    GLuint comboPatchProgram_ = 0;
    GLuint spritePatchProgram_ = 0;
    GLint uSpritePatchCount_ = -1;
    ComputeBuffer transformStepSsbo_;
    ComputeBuffer replayChunkSsbo_;
    ComputeBuffer replayIndexSsbo_;
    ComputeBuffer scaleOffsetSsbo_;
    uint32_t areaJournalModes_ = 0;
    bool retainedAreaRects_ = false;
    bool movingAreaOrigin_ = false;
    bool signedCustomBounds_ = false;
    bool areaFadeChannel_ = false;
    bool jointAreaAxes_ = false;
    bool movingSelfPivot_ = false;
    bool overlappingRotations_ = false;
    bool scaledAnimation_ = false;
    bool wideAreaHue_ = false;
    bool tintPivotScale_ = false;
    bool tintDetailState_ = false;
    ComputeBuffer spriteSsbo_;
    ComputeBuffer promotedChunkSsbo_;
    ComputeBuffer groupSsbo_;
    ComputeBuffer comboPatchSsbo_;
    ComputeBuffer quadIndices_;
    bool hasArea_ = false;
    bool hasAreaFadeState_ = false;
    uint32_t areaFadeStateBase_ = 0;
    bool hasEnter_ = false;
    bool hasZeroLengthEnter_ = false;
    bool hasClassicEnter_ = false;
    bool hasScreenFlip_ = false;
    bool hasAudioScale_ = false;
    bool hasCustomGlow_ = false;
    uint32_t computeShaderFlags_ = 0;
    uint32_t transformShaderFlags_ = 0;
    uint32_t positionShaderFlags_ = 0;

    std::array<uint32_t, 4> enterRotationState_{};
    bool hasRandomEnter_ = false;
    ComputeBuffer randomEnterRootsSsbo_;
    uint32_t randomEnterSeed_ = 0;

    std::vector<GameObject*> randomEnterAngleSources_;
    ComputeBuffer spriteTreeSsbo_;
    ComputeBuffer syncedFramesSsbo_;
    ComputeBuffer animationStateSsbo_;
    std::vector<uint32_t> initialAnimationState_;
    static constexpr size_t kFrameRingSize = 3;
    std::array<FrameBuffers, kFrameRingSize> frameBuffers_;
    size_t frameBufferIndex_ = kFrameRingSize - 1;
    unsigned int frameBufferFrame_ = UINT32_MAX;
    GLuint drawRestoreVao_ = 0;

    GLint uSectionsLoc_ = -1;
    GLint uVisibilityOnlyLoc_ = -1;
    GLint uAreaFadeStateLoc_ = -1;
    GLint uPreviousSectionsLoc_ = -1;
    GLint uSectionFactorLoc_ = -1;
    GLint uStockViewLoc_ = -1;
    GLint uGlowBackgroundLoc_ = -1;
    GLint uGlowLightBackgroundLoc_ = -1;
    GLint uEnterCameraLoc_ = -1;
    GLint uClassicEnterMidYLoc_ = -1;
    GLint uAudioPulseLoc_ = -1;
    std::optional<float> audioPulse_;
    GLint uRotationStepLoc_ = -1;
    std::optional<float> rotationStep_;
    bool hasRotatingDecorations_ = false;
    GLint uSyncedClockLoc_ = -1;
    GLint uSyncedVisitLoc_ = -1;
    uint32_t syncedVisit_ = 0;
    std::optional<float> syncedClock_;
    bool visibilityPending_ = false;
    std::vector<int> enterChannels_;
    std::vector<std::array<float, 4>> enterBuffer_;
    std::vector<int> enterEasingBuffers_;
    std::vector<uint32_t> enterEasingIndex_;
    uint32_t enterPreparedFrame_ = UINT32_MAX;
    std::array<GLint, 4> previousSections_{};
    struct VisibilitySnapshot {
        bool valid = false;
        std::array<GLint, 4> sections{};
        cocos2d::CCPoint cameraLastPosition{};
        cocos2d::CCPoint cameraPosition{};
        cocos2d::CCPoint player1Position{};
        float cameraWidth = 0.0f;
        float cameraHeight = 0.0f;
        float halfCameraWidth = 0.0f;
        float cameraWidthOffset = 0.0f;
        float cameraHeightOffset = 0.0f;
        float cameraZoom = 1.0f;
        float cameraAngle = 0.0f;
    };
    VisibilitySnapshot visSnapshot_{};
    bool externalExtrapolation_ = false;
    bool visAnchorsCaptured_ = false;
    std::vector<uint32_t> extrapOffsetCombos_;
    bool featherExtrapCompiled_ = false;
    GLint uExtrapSubTickSecLoc_ = -1;
    bool featherExtrapActive_ = false;
    double featherExtrapAlpha_ = 0.0;
    double featherExtrapSubTickSec_ = 0.0;
    bool featherExtrapHistoryValid_ = false;
    struct ComboExtrapVel {
        uint32_t combo = 0;
        float vx = 0.0f, vy = 0.0f;
        float dAngleDeg = 0.0f;
        float orbitRad = 0.0f;
        float rotPivotX = 0.0f, rotPivotY = 0.0f;
        float scaleDeltaX = 0.0f, scaleDeltaY = 0.0f;
        float scalePivotX = 0.0f, scalePivotY = 0.0f;
        bool hasTransform = false;
        bool hasScalePivot = false;
    };
    struct PendingComboExtrapDelta {
        float dAngleDeg = 0.0f;
        float orbitRad = 0.0f;
        float rotPivotX = 0.0f, rotPivotY = 0.0f;
        float scaleMulX = 1.0f, scaleMulY = 1.0f;
        float scalePivotX = 0.0f, scalePivotY = 0.0f;
        bool hasScale = false;
        bool hasScalePivot = false;
    };
    struct ColorExtrapDelta {
        uint32_t slot = 0;
        ColorValue curr{};
        ColorValue vel{};
    };
    struct OpacityExtrapDelta {
        uint32_t combo = 0;
        float curr = 1.0f;
        float vel = 0.0f;
    };
    std::vector<ReplayCenter> extrapCurrCenters_;
    std::vector<uint32_t> extrapMovedCombos_;
    std::vector<uint8_t> extrapMovedFlags_;
    std::vector<ComboExtrapVel> extrapComboVels_;
    std::vector<PendingComboExtrapDelta> tickComboDeltas_;
    std::vector<uint32_t> touchedTickComboDeltas_;
    std::vector<uint8_t> touchedTickComboFlags_;
    std::vector<ColorValue> extrapCurrColors_;
    std::vector<uint32_t> extrapTouchedColorSlots_;
    std::vector<uint8_t> extrapTouchedColorFlags_;
    std::vector<ColorExtrapDelta> extrapColorDeltas_;
    struct SavedExtrapColor {
        uint32_t slot = 0;
        ColorValue color{};
        cocos2d::ccColor3B rgb{255, 255, 255};
    };
    std::vector<SavedExtrapColor> savedExtrapColors_;
    std::vector<uint32_t> extrapOpacityCombos_;
    bool extrapOpacityCombosBuilt_ = false;
    std::vector<float> extrapCurrOpacities_;
    std::vector<OpacityExtrapDelta> extrapOpacityDeltas_;
    std::vector<std::pair<uint32_t, float>> savedExtrapOpacities_;
    uint64_t diagGpuExtrapDraws_ = 0;
    uint64_t diagGpuExtrapCombos_ = 0;
    uint64_t diagGpuExtrapRotScale_ = 0;
    uint64_t diagGpuExtrapColors_ = 0;
    uint64_t diagGpuExtrapOpacities_ = 0;
    float enterRight_ = 0.0f;
    float visibilityWarp_ = 1.0f;
    bool visibilityWarpChanged_ = false;
    GLint uChunkOffsetLoc_ = -1;
    GLint uComboPatchCountLoc_ = -1;
    GLint uScreenSizeLoc_ = -1;
    GLint uViewRectLoc_ = -1;
    GLint uPotatoClipXLoc_ = -1;
    GLint uPotatoClipYLoc_ = -1;
    GLint uPotatoHalfViewportLoc_ = -1;
    GLint uScreenFlipLoc_ = -1;
    bool mirrorReset_ = false;
    GLint uStockOffsetLoc_ = -1;
    GLint uOcclusionTableLoc_ = -1;
    GLint uBlockerCapacityLoc_ = -1;
    GLint uBlockerRectBaseLoc_ = -1;
    GLint uBlockerMarginsLoc_ = -1;
    GLint uTightQuadOffsetLoc_ = -1;
    GLint uQuadOffsetBaseLoc_ = -1;

    struct ReplayStockSpan {
        uint32_t srcStart = 0;
        uint32_t dstStart = 0;
        uint32_t count = 0;
    };
    struct ReplayRootCheck {
        const cocos2d::CCNode* root = nullptr;
        uint64_t orderKey = 0;
    };
    struct ReplayGroupLayout {
        uint32_t totalQuads = 0;
        uint32_t walkEnd = 0;
        uint32_t stockStart = 0;
        uint32_t stockCount = 0;
        uint32_t firstSpan = 0;
        uint32_t spanCount = 0;
        uint32_t firstDesc = 0;
        uint32_t firstRoot = 0;
        uint32_t rootCount = 0;
        bool nativeOnly = false;
        bool emptyAtlas = false;
        bool hasReplay = false;
        bool flatAtlas = false;
        bool contiguousStock = false;
    };
    struct ReplayCache {
        bool valid = false;
        bool selectedOnly = false;
        bool hasMvp = false;
        bool hasGlowBg = false;
        double levelTime = -1.0;
        int progress = -1;
        std::array<float, 6> camera{};
        std::array<float, 2> player1{};
        std::array<float, 4> cameraDims{};
        std::array<GLint, 4> sections{};
        std::array<float, 2> sectionFactors{};
        std::array<float, 16> mvp{};
        std::array<float, 2> viewport{};
        std::array<float, 2> winSize{};
        float flipProgress = 0.0f;
        double extrapAlpha = 0.0;
        std::optional<float> audioPulse;
        uint32_t glowBgPacked = 0;
        uint32_t glowLbgPacked = 0;
        std::vector<ReplayGroupLayout> groups;
        std::vector<ReplayStockSpan> stockSpans;
        std::vector<const void*> nonFlatDescendants;
        std::vector<ReplayRootCheck> nonFlatRoots;
    };
    ReplayCache replayCache_{};
    bool tryReuseCachedFrame(unsigned int frame, bool& overdrawBegun, float* outMvp, bool& outHasMvp);
    void recordReplayCache(bool selectedOnly, const float* mvp, bool hasMvp,
                           const std::array<float, 2>& viewport, const std::array<float, 2>& winSize);
};

GpuStaticRenderer* activeRenderer();
void setActiveRenderer(GpuStaticRenderer* renderer);

void prewarmUtilityPrograms();

void beginStartupShaderPrewarm();

bool pollStartupShaderPrewarm(size_t& done, size_t& total);

}
#endif
