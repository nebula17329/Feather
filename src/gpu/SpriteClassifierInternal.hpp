#pragma once

#include "SpriteClassifier.hpp"
#include "ClassifierStages.hpp"
#include "GpuInitContext.hpp"
#include "ObjectCensus.hpp"
#include "PotatoShader.hpp"

#include <Geode/cocos/extensions/GUI/CCControlExtension/CCControlUtils.h>
#include "ParticleBatch.hpp"
#include "../ScaleOptimization.hpp"
#include "../Benchmark.hpp"
#include "../LoadProfile.hpp"
#include "../MiniStatsHud.hpp"
#include "../RotationOptimization.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/AudioEffectsLayer.hpp>
#include <Geode/binding/ColorAction.hpp>
#include <Geode/binding/EffectGameObject.hpp>
#include <Geode/binding/EnhancedGameObject.hpp>
#include <Geode/binding/EnterEffectObject.hpp>
#include <Geode/cocos/support/CCPointExtension.h>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/binding/GameManager.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/GameToolbox.hpp>
#include <Geode/binding/GJEffectManager.hpp>
#include <Geode/binding/GJSpriteColor.hpp>
#include <Geode/binding/LabelGameObject.hpp>
#include <Geode/binding/ParticleGameObject.hpp>
#include <Geode/binding/TextGameObject.hpp>
#include <Geode/binding/TransformTriggerGameObject.hpp>
#include <Geode/utils/string.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fmt/format.h>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_set>

namespace gdopti::gpu {
namespace classifier {

using namespace geode::prelude;
using namespace setup;

inline bool hasHiddenObjectFlag(const GameObject& object) {
    return object.m_isHide || object.m_isInvisible || object.m_isDisabled ||
        object.m_isDisabled2 || object.m_isInvisibleBlock;
}

inline CCSprite* activeColorSprite(const GameObject* object) {

    if (!object || !object->m_colorSprite) return nullptr;
    if (object->m_unk28c && !object->m_colorSprite->getParent()) return nullptr;
    return object->m_colorSprite;
}

struct SpriteTree {
    CCSprite* sprite;
    std::vector<SpriteTree> children;
};

bool seedsSyncedCombo(int objectId);
bool supportsFixedFrameDecoration(EnhancedGameObject& object, bool anyRunningActions);
CCPoint skewTangents(CCSprite* sprite);
CCAffineTransform readBuildTransform(CCNode* node, bool keepNativeDecorations);

class PotatoDecorationFilter {
public:
    PotatoDecorationFilter() {
        auto* frames = CCSpriteFrameCache::sharedSpriteFrameCache()->m_pSpriteFrames;
        for (auto [name, frame] : CCDictionaryExt<std::string_view, CCSpriteFrame*>(frames)) {
            if (name.starts_with("d_gradient_")) {
                additiveOnlyFrames_.insert(key(frame->getTexture(), frame->isRotated(), frame->getRect()));
            } else if (name.starts_with("d_glow_") || name.contains("bloom") ||
                name.contains("_fog_") || name.contains("_shine_") || name.contains("_beam_")) {
                frames_.insert(key(frame->getTexture(), frame->isRotated(), frame->getRect()));
            }
        }
    }

    bool isOverlay(GameObject& object, bool additive) const {
        if (object.m_isSolidColorBlock || !object.getTexture() || object.m_colorSprite) return false;
        const auto rect = object.getTextureRect();
        const float width = std::abs(rect.size.width * object.getScaleX());
        const float height = std::abs(rect.size.height * object.getScaleY());
        if (!(width * height >= 900.0f || std::max(width, height) >= 90.0f)) return false;
        const auto k = key(object.getTexture(), object.isTextureRectRotated(), rect);
        return frames_.contains(k) || (additive && additiveOnlyFrames_.contains(k));
    }

private:
    using Key = std::tuple<const CCTexture2D*, bool, float, float, float, float>;

    static Key key(const CCTexture2D* texture, bool rotated, const CCRect& rect) {
        return {texture, rotated, rect.origin.x, rect.origin.y, rect.size.width, rect.size.height};
    }

    std::set<Key> frames_;
    std::set<Key> additiveOnlyFrames_;

};

struct HsvColorKey {
    uint32_t baseSlot = 0;
    uint32_t hBits = 0;
    uint32_t sBits = 0;
    uint32_t vBits = 0;
    bool absSat = false;
    bool absBri = false;
    uint32_t opacitySlot = UINT32_MAX;

    bool operator==(const HsvColorKey& o) const noexcept {
        return baseSlot == o.baseSlot && hBits == o.hBits && sBits == o.sBits &&
               vBits == o.vBits && absSat == o.absSat && absBri == o.absBri && opacitySlot == o.opacitySlot;
    }
};

struct GroupPulseKey {
    uint32_t baseSlot = 0;
    bool mainColor = true;
    GroupComboKey groups;

    bool operator==(const GroupPulseKey& o) const noexcept {
        return baseSlot == o.baseSlot && mainColor == o.mainColor && groups == o.groups;
    }
};

struct GroupPulseKeyHash {
    size_t operator()(const GroupPulseKey& k) const noexcept {
        size_t h = std::hash<uint32_t>{}(k.baseSlot * 2 + k.mainColor);
        for (int16_t g : std::span(k.groups.ids).first(k.groups.count)) {
            h ^= std::hash<int16_t>{}(g) + 0x9e3779b9u + (h << 6) + (h >> 2);
        }
        return h;
    }
};

struct HsvColorKeyHash {
    size_t operator()(const HsvColorKey& k) const noexcept {
        uint64_t h = 0xcbf29ce484222325ull;
        auto mix = [&](uint64_t v) { h = (h ^ v) * 0x100000001b3ull; };
        mix(k.baseSlot);
        mix(k.hBits);
        mix(k.sBits);
        mix(k.vBits);
        mix((k.absSat ? 1u : 0u) | (k.absBri ? 2u : 0u));
        mix(k.opacitySlot);

        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdull;
        h ^= h >> 33;
        return static_cast<size_t>(h);
    }
};
struct ObjectGroups {
    GroupComboKey key;
    uint64_t repeatedGroups = 0;
    uint32_t effects = 0;
    uint16_t membership = 0;
    uint8_t motionCount = 0;
    uint8_t rotationCount = 0;
};

}

template <bool Observe>
struct GpuStaticRenderer::ClassificationPass {
    GpuStaticRenderer& renderer;
    setup::InitContext& ctx;
    setup::census::Census* audit;
    ClassificationPass(GpuStaticRenderer& renderer, setup::InitContext& ctx, setup::census::Census* audit)
        : renderer(renderer), ctx(ctx), audit(audit) {}

    using ObjectGroups = classifier::ObjectGroups;
    using SpriteTree = classifier::SpriteTree;
    using LiveDecoration = setup::LiveDecoration;
    using HsvColorKey = classifier::HsvColorKey;
    using HsvColorKeyHash = classifier::HsvColorKeyHash;
    using GroupPulseKey = classifier::GroupPulseKey;
    using GroupPulseKeyHash = classifier::GroupPulseKeyHash;

    std::unordered_set<int> randomAreaToggles;
    std::unordered_map<HsvColorKey, uint32_t, HsvColorKeyHash> hsvColorMap;
    std::unordered_map<GroupPulseKey, uint32_t, GroupPulseKeyHash> groupPulseMap;
    std::vector<uint16_t> groupMembership;
    std::vector<uint32_t> groupEffects;
    std::array<uint8_t, kEnterChannelCount> enterMembership{};
    static constexpr uint8_t kAuthoredEnter = 1;
    static constexpr uint8_t kNativeEnter = 2;
    struct ObjectRoute {
        ObjectGroups groups;
        setup::ColorRoute color;
        setup::GroupStage groupStage;
        setup::AreaModes area;
        uint32_t effects = 0, linkedModes = 0;
        bool nativeArea = false, routedDirect = false, nativeLinked = false;
        const setup::MotionTarget* motion = nullptr;
        std::span<const setup::LinkedAreaRoute> links;
        bool gameplay = false, representative = false, protectedTarget = false;
        bool optimized = false, hidden = false, authoredEnter = false, nativeEnter = false;
    };

    using ComboEntry = std::pair<const setup::ReplayComboKey, uint32_t>;
    std::array<const ComboEntry*, 256> recentCombos{};
    struct SplitDepth {
        GroupComboKey first;
        bool seen = false, heterogeneous = false, overlap = false;
        std::vector<std::pair<double, double>> movingSpans;
        std::vector<int> columns;
        std::vector<int> mobileColumns;
        std::vector<int> lateColumns;
    };

    std::map<std::pair<uint64_t, GLuint>, SplitDepth> splitDepths;
    std::unordered_set<int> movingSplitToggles;
    const ObjectRoute* objectRoute;
    ObjectRoute classifyRoute(GameObject* object) const;
    std::map<std::tuple<int, GLuint, int, bool, bool, float, float, int>, std::optional<uint32_t>> syncedFrameTables;
    struct GlowSeamInset {
        CCTexture2D* texture;
        bool rotated;
        CCRect rect;
        std::array<float, 4> uvInsets;
        std::array<float, 4> geomTrims;
    };
    struct BleedKey {
        CCTexture2D* texture;
        bool rotated;
        int x, y, w, h;
        bool operator==(const BleedKey&) const = default;
    };
    struct BleedKeyHash {
        size_t operator()(const BleedKey& k) const {
            size_t h = std::hash<const void*>{}(k.texture);
            h ^= static_cast<size_t>(k.x) * 0x9e3779b9u + (h << 6) + (h >> 2);
            h ^= static_cast<size_t>(k.y) * 0x85ebca6bu + (h << 6) + (h >> 2);
            h ^= (static_cast<size_t>(k.w) << 16) ^ static_cast<size_t>(k.h) ^ (k.rotated ? 1u : 0u);
            return h;
        }
    };
    std::vector<CCSpriteFrame*> gradientFrames;
    std::vector<GlowSeamInset> glowSeamInsets;
    std::unordered_map<BleedKey, std::array<float, 4>, BleedKeyHash> atlasBleedInsets;
    std::optional<classifier::PotatoDecorationFilter> potatoFilter;
    size_t stalePoses = 0;
    bool skipHsv, skipGrouped, skipUngrouped;
    bool analyzeSectionOrder;
    struct SectionOrderCandidate {
        GameObject* object;
        uint32_t combo;
        size_t row;
        bool moving;
    };
    std::vector<SectionOrderCandidate> sectionOrderCandidates;
    std::vector<GameObject*> hiddenSectionOrderCandidates;

    std::vector<GameObject*> latePromotions;

    struct DelayedLayout {
        size_t index;
        LiveDecoration fallback;
    };
    std::vector<DelayedLayout> delayedLayouts;

    size_t i;
    GameObject* obj;
    std::vector<CCSprite*> childSprites;

    GameObjectType type;
    bool gameplay;
    bool potatoDecoration;
    bool representative;
    bool relaxedRounding;
    ObjectGroups groups;
    bool authoredEnter;
    bool nativeEnter;
    bool keepNativeObject;
    bool enhanced;
    bool sharedComboOnly;
    LiveDecoration layoutFallback;
    bool disabledRotation;
    EnhancedGameObject* rotatingDecoration;
    EnhancedGameObject* syncedDecoration;
    EnhancedGameObject* pendingHeldFrame;
    bool nativeMotion;
    bool audioScale;

    CCSprite* detailSprite;
    CCSprite* glowSprite;
    float rotationX;
    float rotationY;
    bool pulseNeedsDetachment;
    bool rootSkewed;
    bool glowSkewed;
    bool detailSkewed;
    bool nestedGlow;
    bool rotatesGlowChildren;
    bool detailHasTree;
    bool customGlow;
    bool hsvGlow;
    size_t enterChannel;
    bool replaysBasicEnter;
    bool replaysClassicGeometry;
    bool easedClassicEnter;
    bool obliqueAxes;
    bool orientedClassicMotion;
    CCTexture2D* tex;
    bool rootVertexMod;
    bool openingMove;
    bool staticLayout;

    bool detachedLayout;
    bool blackChildren;
    std::unordered_map<CCSprite*, std::vector<SpriteTree>> mainTree;
    std::vector<SpriteTree> detailTree;
    bool hasRotatedChild;
    CCSpriteBatchNode* glowBatch;
    std::vector<CCSprite*> glowChildren;
    std::vector<SpriteTree> glowTree;
    int colorID;
    int detailColorID;
    bool blending;
    bool isDynBlend;
    const GJSpriteColor* detailColor;
    bool shadedDetail;
    bool detailDynamicBlend;
    bool detailBlending;
    bool independentBlend;
    bool canBlend;
    bool additiveIntrinsicNoFade;
    bool dynamicAdditiveBlock;
    bool replayAdditiveBlock;
    bool additiveBlockEdge;
    int cachedParentMode;
    int parentMode;
    CCSpriteBatchNode* splitDetailBatch;
    bool splitNormalDetail;
    bool detachedDetail;
    CCSpriteBatchNode* splitAdditiveBatch;
    CCSpriteBatchNode* attachedAdditiveBatch;
    CCSpriteBatchNode* targetBatch;
    CCSpriteBatchNode* normalBatch;
    CCSpriteBatchNode* blendBatch;

    bool hasEnterTriggers;
    bool affectedEnter;
    bool stackedEnterScaleFade;
    bool requiresEnterDetachment;
    bool usesEnterVariance;
    bool classicKeyframeScale;
    bool journalScaledEnter;
    bool usesEnter;
    bool usesEnterAffine;
    bool shadedDetailNeedsDetachment;
    CCArray* linkedTargets;
    bool linkedTintTarget;
    bool usesScale;
    bool usesPivotScale;
    bool usesReflectivePivotScale;
    bool usesSelfPivotDivideScale;
    bool rotates;
    bool usesArea;
    bool requireAreaDetachment;
    bool routedDirectTarget;
    bool linkedArea;
    bool usesAreaVariance;
    uint32_t objectAreaModes;
    bool areaGeometry;
    bool areaTint;
    bool areaRotate;
    bool areaScale;
    CCArray* motionArray;
    bool sharedMotion;
    bool optimizedMove;
    bool keyframeEnterReplay;
    bool replayKeyframe;
    bool sampleFollowY;
    bool journalFollowY;
    bool sampleNativePose;
    bool enterFadeUsesGroupScale;
    bool scaledEnterGeometry;
    bool toggledShaderPivot;
    bool rebuildPivotAffine;
    bool directAreaEdgeFade;
    bool exactAreaEdgeFade;
    uint32_t geometryModes;
    bool noFadeOnly;
    bool journalAreaRotate;
    bool areaMoveRotate;
    bool areaWithInstantMove;
    bool journalAreaScale;
    bool simpleAreaTintGlow;
    bool compositeAreaTintGlow;
    bool exactMovingScaledTint;
    bool scaleEnterChild;
    bool attachedBasicGlowDetail;
    bool replayBasicGlow;
    bool replayBlackBasicEnter;
    bool hasOpacityOverride;
    bool additiveShaderFade;
    bool compositeShaderGlowFade;
    bool pivotScaleFade;
    bool exactOrdinaryFade;
    bool extendedGlowOpacity;
    bool intrinsicChannelFade;
    bool exactEdgeFade;
    setup::AuthoredAreaMoveRoute areaMoves;
    bool settledToggleFrame;
    EnhancedGameObject* prepareHeldFrame;
    bool journalPosition;
    bool mixedAreaGeometry;
    bool detachArea;
    bool selfPivotMoveRotate;
    bool enterChangesGeometry;
    bool enterResetsAngle;

    bool customBounds;
    bool retainedScaleMoveAffine;
    bool sampleAreaAffine;
    bool tracksAreaVisits;
    bool asymmetric;
    bool skewed;
    bool composite;
    bool extendedScale;
    bool stableInitialAngles;
    bool usesScaleRotate;
    bool usesRotatedScale;
    bool offsetBounds;
    bool outerBounds;
    bool enterRotatingBounds;
    bool replaysCenteredRotatingBounds;
    bool fixedOffsetBounds;
    bool usesOffsetBounds;
    bool usesOrientedBounds;
    bool pendingBounds;
    bool usesExactSkew;
    bool transfersHeldEnter;
    uint32_t colorSlot;
    uint32_t detailSlot;

    bool movingObliqueLeaf;
    bool individualMovePosition;
    bool ownKeyframeAxes;

    bool animationUsesReplayAxes;
    bool fixedRotationBounds;
    bool fixedAreaBounds;
    std::optional<uint32_t> syncedMainFrames;
    std::optional<uint32_t> syncedDetailFrames;
    std::array<std::optional<uint32_t>, 2> syncedChildFrames;
    uint32_t syncedOpacityIndex;
    int syncedOffset;
    CCSprite* syncedMain;
    CCSprite* syncedDetail;

    FontGuard* guard;
    bool retainsFontAttachment;

    std::span<const setup::LinkedAreaRoute> linkedLists;
    uint32_t comboIndex;
    bool newCombo;
    bool anyRunningActions = false;
    uint8_t objRunningActions = 2;

    bool hasGroup(uint16_t flags) const { return (groups.membership & flags) != 0; }
    bool hasRunningActions(CCNode* node) const { return anyRunningActions && node->numberOfRunningActions() != 0; }
    bool objHasRunningActions() {
        if (objRunningActions == 2) objRunningActions = hasRunningActions(obj) ? 1 : 0;
        return objRunningActions != 0;
    }

    ObjectGroups inspectGroups(const GameObject* object) const;
    uint32_t resolveHsvSlot(uint32_t colorSlot, const ccHSVValue& hsv, uint32_t opacitySlot = UINT32_MAX);
    void registerLiveSprites(GameObject* obj, bool standalone);
    bool registerLiveObject(GameObject* obj);
    bool registerLiveAtlasObject(GameObject* obj, LiveDecoration category);
    bool registerLiveFallback(GameObject* obj, LiveDecoration category);
    void useLiveMotion();
    void useLiveAudioScale();
    bool useLiveLayout(std::string_view reason);
    void useLiveEffect(bool area, bool scale, bool enter, bool edgeFade = false);
    void prepareGroups();
    std::generator<float> run(double* classifyTime);
    bool layout();
    bool bounds();
    bool finishGeometry();
    bool effects();
    bool selectCombo();
    bool needsDetachment() const;
    bool requiresNativeOrder() const;
    bool movingGroups(const ObjectGroups& info) const;
    bool moves(const GameObject* object) const;
    bool stationaryText(GameObject* obj, const ObjectGroups& groups) const;
    void prepareRetention();
    void prepareFont();
    void retain();
    void finishRetention();
    void emit();
};

}
