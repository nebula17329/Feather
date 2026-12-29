#pragma once

#include "IosMetalTrace.hpp"
#include "IosHardwareProbe.hpp"
#include "ReplayBudget.hpp"
#include "CheckpointPositions.hpp"
#include <Geode/binding/CheckpointObject.hpp>

namespace gdopti::gpu {
namespace setup { struct TriggerGraph; }

struct alignas(16) ResetSeed {
    ReplayScalar center[2];
    float scale[2], rounded[2], angles[2], baseAngles[2], rotationOffset[2], cachedScale[2];
    float margin;
    uint32_t color, beforeArea, route;
};
static_assert(sizeof(ResetSeed) == 80 && offsetof(ResetSeed, center) == 0);
static_assert(offsetof(GpuSprite, cachedColor) == 224 && offsetof(GpuSprite, latchedEnterMode) == 228);
static_assert(offsetof(GpuSprite, beforeAreaColor) == 236);

struct alignas(16) MobileCombo {
    ReplayScalar x, y;
    uint32_t enabled;
    float opacity;
    uint32_t areaBegin, areaEnd;
};
static_assert(sizeof(MobileCombo) == 32 && offsetof(MobileCombo, enabled) == 16);
static_assert(offsetof(MobileCombo, opacity) == 20 && offsetof(MobileCombo, areaBegin) == 24);

struct alignas(16) LivePose {
    float a, b, c, d, tx, ty;
    uint32_t rgba, visible;
};
static_assert(sizeof(LivePose) == 32 && offsetof(LivePose, rgba) == 24);

class GpuStaticRenderer {
    using Batch = cocos2d::CCSpriteBatchNode;
    using Sprite = cocos2d::CCSprite;
    using Color = std::array<float, 4>;
    using Order = std::pair<int, uint32_t>;
    struct Part {
        Sprite* sprite;
        GameObject* root;
        Order order;
        uint32_t channel, combo;
        bool enter, exit;
        bool detail, fixedColor, live;
        bool dynamic, additive;
    };
    struct Plan {
        geode::Ref<Batch> owner;
        geode::Ref<cocos2d::CCTexture2D> texture;
        std::vector<Part> parts;
        std::vector<Order> keys;
        std::vector<mobile::AtlasRun> runs;
        std::vector<Sprite*> roots;
        uint32_t begin = 0;
        unsigned src = 0, dst = 0;
        const char* name = "?";
        uint32_t snapFrame = 0, snapNative = 0, snapReplay = 0, snapRuns = 0;
        bool snapDrawn = false;
    };
    struct Adjustment {
        float h = 0, s = 1, v = 1;
        bool absoluteSaturation = false, absoluteBrightness = false;
        bool operator==(const Adjustment&) const = default;
    };
    struct Channel {
        int id;
        bool blend, main;
        GroupComboKey groups;
        Adjustment hsv;
        bool operator==(const Channel&) const = default;
    };
    struct ChannelHash {
        size_t operator()(const Channel& c) const noexcept {
            size_t hash = GroupComboKeyHash{}(c.groups) ^ (size_t(c.id) << 4) ^
                (c.blend << 3) ^ (c.main << 2) ^ (c.hsv.absoluteBrightness << 1) ^ c.hsv.absoluteSaturation;
            for (float f : {c.hsv.h, c.hsv.s, c.hsv.v}) hash = hash * 16777619u ^ std::hash<float>{}(f);
            return hash;
        }
    };
    struct Anchor {
        geode::Ref<GameObject> object;
        double x, y, dx = 0, dy = 0;
        bool enabled = true;
    };
    struct LivePart {
        GameObject* root;
        Sprite* sprite;
        Sprite* top;
    };
    struct ComboKey {
        GroupComboKey motion, opacity, area;
        bool live = false;
        bool operator==(const ComboKey&) const = default;
    };
    struct ComboHash {
        size_t operator()(const ComboKey& k) const noexcept {
            return GroupComboKeyHash{}(k.motion) ^ (GroupComboKeyHash{}(k.opacity) << 1) ^
                   (GroupComboKeyHash{}(k.area) << 2);
        }
    };
    struct Combo {
        std::vector<uint32_t> anchors;
        GroupComboKey opacity;
    };
    struct Member {
        geode::Ref<GameObject> object;
        double x, y;
        uint32_t combo;

        geode::Ref<Sprite> detail, glow;
        std::vector<geode::Ref<Sprite>> children;
        bool live, removed = false;
    };
    struct Removal { unsigned at; geode::Ref<cocos2d::CCObject> object; };
    struct GroupBackup {
        geode::Ref<cocos2d::CCArray> array;
        std::vector<Removal> removed;
    };
    uint32_t slotCap_ = 0, visibleCap_ = 0, indexPageCap_ = 0;
    ios::WarningState warnings_;
    bool stripGlow_ = false;
    bool pollMemory();
    PlayLayer* layer_ = nullptr;
    size_t classified_ = 0, decorations_ = 0;
    uint32_t slots_ = 0, capacity_ = 0, visible_ = 0;
    bool active_ = false, pendingShutdown_ = false, detached_ = false, debug_ = false;
    bool firstFrame_ = true, firstDraw_ = true, firstRestore_ = true;
    ios::MetalTrace trace_;
    unsigned traceDraws_ = 0, traceFrame_ = 0;
    unsigned snapFrame_ = 0;
    bool snapReported_ = false;
    unsigned frame_ = ~0u;
    uint32_t enterEpoch_ = 4;
    std::unordered_map<Batch*, Plan> batches_;
    std::unordered_set<const cocos2d::CCNode*> blocked_;
    std::vector<Member> members_;
    std::unordered_map<GameObject*, const Member*> moving_;
    ios::CheckpointPositions<CheckpointObject, GameObject> checkpoints_;
    std::vector<GroupBackup> backups_;
    std::vector<Anchor> anchors_;
    std::vector<Combo> combos_;
    std::vector<MobileCombo> offsets_;
    std::vector<LivePart> liveParts_;

    std::unordered_map<const cocos2d::CCNode*, uint32_t> firstLivePart_;
    std::vector<uint32_t> activeRoots_;
    std::vector<uint8_t> tracked_;
    std::vector<uint32_t> poseIndices_;
    void trackLive(const cocos2d::CCNode* node) {
        auto it = firstLivePart_.find(node);
        if (it != firstLivePart_.end() && !tracked_[it->second]) {
            tracked_[it->second] = 1;
            activeRoots_.push_back(it->second);
        }
    }
    ComputeBuffer poseMap_;
    std::vector<LivePose> poses_;
    ComputeBuffer livePoses_, effects_, easing_, variance_, blends_;
    std::vector<uint32_t> blendStates_;
    std::vector<uint8_t> dynamicChannels_;
    size_t easingCount_ = 0;

    using Effect = std::array<Color, 4>;
    std::vector<Color> effectData_;
    std::vector<unsigned> enterChannels_;
    std::unordered_map<int, std::vector<uint32_t>> areaTargets_;
    using AreaEffect = std::array<Color, 5>;
    std::unordered_set<uint32_t> areaCombos_;
    float enterRight_ = 0, flipCameraX_ = 0, flipZoom_ = 1;
    bool hasMirror_ = false;
    bool sampleEffects();

    struct Dispatch { int group; AreaEffect effect; };
    std::array<std::vector<Dispatch>, 5> dispatches_;
    bool areaValid_ = true;
    bool packEffect(const EnterEffectInstance&, int kind, const cocos2d::CCPoint* center, Effect&) const;
    std::vector<Channel> channels_;
    std::vector<Color> palette_;
    std::unordered_map<Channel, uint32_t, ChannelHash> channelIndex_;
    ReplayBuffers buffers_{};
    ComputeBuffer sprites_, colors_, groups_, scratch_, scratchIds_, counter_, ids_;
    uint32_t quad_ = 0, stitch_ = 0;

    bool collectBatches();
    void buildTriggerGraph(setup::TriggerGraph&);
    struct EffectRejections {
        size_t group = 0, colorGroup = 0, opacityGroup = 0, hsv = 0, enter = 0, unsupported = 0, disabled = 0;
        size_t colorCount = 0, colorMissing = 0, colorId = 0, colorBlocked = 0, colorParent = 0;
        size_t remapped = 0, pivot = 0, pivotTarget = 0, linked = 0, parent = 0, pose = 0, mirror = 0;
        size_t colorAlphaOverlap = 0;
        std::unordered_map<int, size_t> ids;
        size_t total() const { return group + colorGroup + opacityGroup + hsv + enter + unsupported + disabled; }
    };
    bool acceptsEffects(GameObject&, const setup::TriggerGraph&, ComboKey&, EffectRejections* = nullptr) const;
    bool validSectionSlot(const GameObject&) const;
    struct GeometryRejections {
        size_t hide = 0, invisible = 0, audio = 0, parent = 0, follower = 0;
        size_t particle = 0, animated = 0, linkVis = 0, other = 0;
        size_t section = 0, child = 0, sprite = 0, part = 0;
        size_t flags() const { return hide + invisible + audio + parent + follower + particle + animated + linkVis + other; }
        size_t total() const { return flags() + section + child + sprite + part; }
    };
    struct TreePart { Sprite* sprite; bool detail, fixedColor; };
    using Tree = std::vector<TreePart>;
    bool acceptsGeometry(GameObject&, Tree&, GeometryRejections* = nullptr) const;
    bool classifySprites(bool force);
    enum class Admission { Promoted, Geometry, Channel, Batch, Capacity };
    Admission queueParts(GameObject&, uint32_t, bool&, const setup::TriggerGraph&, const Tree&);
    bool emitSprite(const Part&, GpuSprite&) const;
    bool uploadReplayBuffers();
    bool submitComputePrograms();
    bool detachPromotedSections();
    void removePromotedFromGroup(cocos2d::CCArray*, const std::unordered_set<cocos2d::CCObject*>& roots);
    void restoreObjects();
    bool sampleInputs();
    bool ensureFrameComputed(unsigned frame);
    bool drawChunks(Batch&, Plan&, std::span<const uint32_t> ids, size_t first, size_t last,
                    const ios::MetalTrace* trace);
public:
    void beginArea(const GJBaseGameLayer*, GJAreaActionType);
    void recordFade(const GJBaseGameLayer*, const std::vector<EnterEffectInstance>&);
    void recordArea(const GJBaseGameLayer*, const EnterEffectInstance*, cocos2d::CCPoint, bool linked,
                    std::array<int, 4> sections = {});
    void beginVisibility(PlayLayer* layer) {
        if (!active_ || layer != layer_ || !pollMemory()) return;
        const auto& state = layer->m_gameState;
        enterRight_ = state.m_cameraLastPosition.x + layer->m_cameraWidth;
        flipCameraX_ = state.m_cameraPosition.x;
        flipZoom_ = state.m_cameraZoom;
    }
    void initSteps(PlayLayer*, bool force);
    void shutdown();
    void finishPendingShutdown(PlayLayer* layer) {
        if (pendingShutdown_ && ownsLayer(layer)) shutdown();
    }
    void snapshotCheckpoint(PlayLayer*, CheckpointObject*, bool created);
    void populateCheckpoint(CheckpointObject* cp) { checkpoints_.populate(cp); }
    void loadCheckpoint(PlayLayer* layer, CheckpointObject* cp, auto load) {
        if (active_ && ownsLayer(layer)) checkpoints_.loadNative(cp, moving_, load);
        else load();
    }
    void forgetCheckpoint(CheckpointObject* cp) { checkpoints_.forget(cp); }
    void clearCheckpoints() { checkpoints_.clear(); }
    void reconcileCheckpoints(PlayLayer*, bool restored);
    bool drawBatch(Batch*);
    bool needsVisit(Batch* batch) const {
        return active_ && batches_.contains(batch);
    }
    bool blocks(Batch*, const cocos2d::CCNode* child) {

        if (!active_ || !blocked_.contains(child)) return false;
        trackLive(child);
        return true;
    }
    bool isActive() const { return active_; }
    bool ownsLayer(const GJBaseGameLayer* layer) const { return layer_ && layer_ == layer; }
    size_t promotedCount() const { return members_.size(); }
    size_t classifiedCount() const { return classified_; }

    bool isFeatherExtrapCompiled() const { return false; }
    bool ownsExtrapolationRoot(const cocos2d::CCNode*) const { return false; }
    void onFeatherExtrapTick(int, bool) {}
    void beginFeatherExtrapDraw(double, double) {}
    void endFeatherExtrapDraw() {}
    void reportFeatherExtrapDiag() const {}
};
GpuStaticRenderer* activeRenderer();
}
