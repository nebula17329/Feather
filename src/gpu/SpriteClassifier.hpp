#pragma once

#include "ClassifierStages.hpp"
#include "GpuStaticRendererInternal.hpp"
#include "SpritePacker.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gdopti::gpu::setup {

enum class LiveGameplay : size_t { AnimatedHazard, Portal, Pad, Orb, Special, Modifier, SecretCoin, UserCoin, Collectible, Breakable, Count };
enum class LiveDecoration : size_t {
    Anchor, MotionTarget, Animation, AudioScale, Effect, Layout, AtlasRoute, BitmapText, Other, Count
};
enum class LiveContainer : size_t { UI, Custom, Both, Count };

struct MotionTarget {
    CCArray* array;
    int group;
    bool sharedTranslation;
};

struct ReplayComboKey {
    GroupComboKey groups;
    CCArray* linkedTargets = nullptr;
    CCArray* motionTargets = nullptr;
    bool nativeMotion = false;
    GameObject* individualPosition = nullptr;
    bool precisePivotRotation = false;
    bool optimizedMove = false;
    uint64_t repeatedGroups = 0;
    const GameObject* linkedSet = nullptr;
    bool journalPosition = false;
    int visibilityGroup = 0;
    bool operator==(const ReplayComboKey&) const = default;
};

struct ReplayComboKeyHash {
    size_t operator()(const ReplayComboKey& key) const {
        return GroupComboKeyHash{}(key.groups) ^ std::hash<const GameObject*>{}(key.linkedSet) ^
            std::hash<CCArray*>{}(key.linkedTargets) ^ (std::hash<bool>{}(key.journalPosition) << 4u) ^
            (std::hash<CCArray*>{}(key.motionTargets) << 1u) ^ std::hash<bool>{}(key.nativeMotion) ^
            std::hash<GameObject*>{}(key.individualPosition) ^ (std::hash<bool>{}(key.precisePivotRotation) << 2u) ^
            (std::hash<bool>{}(key.optimizedMove) << 3u) ^ std::hash<uint64_t>{}(key.repeatedGroups) ^
            (std::hash<int>{}(key.visibilityGroup) << 5u);
    }
};

struct SpriteClassification {

    std::unordered_map<uint64_t, bool> uniqueDepth;
    static uint64_t depth(const GameObject& obj) {
        auto layer = obj.m_zLayer == ZLayer::Default ? obj.m_defaultZLayer : obj.m_zLayer;
        if (layer == ZLayer::Default) layer = ZLayer::B1;
        return (uint64_t{static_cast<uint32_t>(layer)} << 32) |
            static_cast<uint32_t>(obj.m_zOrder ? obj.m_zOrder : obj.m_defaultZOrder);
    }

    std::unordered_set<GameObject*> protectedObjs;
    std::unordered_map<GameObject*, MotionTarget> motionTargets;
    std::unordered_set<GameObject*> groupRepresentatives;
    std::unordered_set<const GameObject*> mixedOptimizedObjects;
    std::unordered_map<ReplayComboKey, uint32_t, ReplayComboKeyHash> comboMap;
    std::vector<uint8_t> usedCombos = std::vector<uint8_t>(1);
    struct PositionAnchorCandidate {
        uint32_t combo;
        bool journaledTranslation;
        bool pollAlways;
    };
    std::vector<PositionAnchorCandidate> positionAnchorCandidates;
    std::unordered_set<GameObject*> sampledAffineObjects;
    std::unordered_map<uint32_t, std::vector<int>> linkedGroupsByCombo;

    std::vector<SortEntry> entries;
    std::vector<SpriteQuadInput> quadInputs;
    std::optional<PromotedObjects> promoted;
    std::vector<GameObject*> nativeObjectsWithReplayedVisuals;
    std::vector<size_t> deferredRepresentatives;
    std::vector<GpuStaticRenderer::IndexedLiveSpriteRoot> liveRoots;
    std::unordered_set<CCArray*> detachedMotionArrays;
    std::unordered_set<GameObject*> detachedMotionObjects;
    std::unordered_set<GameObject*> nativeOverflowText;
    std::unordered_set<GameObject*> nativeOrderMotion;
    std::vector<SpriteTreeTransform> spriteTreeSteps;
    std::map<std::array<float, 4>, uint32_t> vertexWeights;
    bool blackChildOpacity = false;
    bool rotatingDetail = false;
    std::unordered_map<uint64_t, uint32_t> audioRanges;
    std::vector<SyncedAtlasFrame> syncedFrames;
    std::vector<GradientTile> gradientTiles;

    std::vector<double> particleColumns;
    std::unordered_set<int> wrapMotionGroups;

    std::optional<PromotedObjects> hiddenDetached;

    std::optional<PromotedObjects> potatoStripped;
    std::map<int, size_t> potatoOverlayIds;
    std::vector<GameObject*> potatoFallbackCandidates;
    std::vector<GameObject*> potatoBaked;
    std::unordered_map<GameObject*, LiveDecoration> potatoFallbackCategories;
    std::vector<const CCNode*> potatoNativeGlows;
    std::unordered_set<CCSpriteBatchNode*> potatoGlowBatches;

    bool allowColorSprites = false;
    bool allowGlow = false;
    bool allowSpriteTrees = false;
};

struct ClassificationStats {
    size_t promotedSharedMotion = 0;
    size_t promotedFollowY = 0;
    size_t promotedKeyframe = 0;
    size_t promotedCompositeBasicGlow = 0;
    size_t promotedKeyframeEnter = 0;
    size_t promotedDynamicRotate = 0;
    size_t rejProt = 0, rejSubSprite = 0, rejFlags = 0, rejColorId = 0, rejParent = 0, rejTexMismatch = 0, rejDynBlend = 0, rejUnsupported = 0;
    size_t hiddenFlags = 0, audioFlags = 0, containerFlags = 0, diagnosticFlags = 0;
    size_t hideFlags = 0, invisibleFlags = 0, disabledFlags = 0, disabled2Flags = 0, invisibleBlockFlags = 0;
    size_t usesAudioScaleFlags = 0, customAudioScaleFlags = 0, nodeContainerFlags = 0, uiObjectFlags = 0;
    size_t promotedGroupFollow = 0, replayedAudio = 0, replayedGameplay = 0, replayedAnchors = 0, replayedShadedDetails = 0;
    std::map<std::string_view, size_t> liveLayoutReasons;
    std::map<std::string_view, size_t> liveScaleReasons;
    std::map<std::string_view, size_t> liveAreaReasons;
    size_t replayedRootVertexMods = 0;
    size_t liveAreaEffects = 0, liveScaleEffects = 0, liveEnterEffects = 0, liveEdgeFades = 0;
    size_t areaTriggerRejections = 0, areaEnterRejections = 0, areaTintRejections = 0;
    size_t areaEdgeRejections = 0, areaInstantScaleRejections = 0;
    size_t edgeBlendRejections = 0, edgeEnterRejections = 0, edgeAxisRejections = 0;
    size_t edgeTransformRejections = 0, edgeGlowRejections = 0, edgeIgnoreRejections = 0;
    size_t enterBasicBlackRejections = 0, enterBasicGlowRejections = 0;
    size_t zeroBaseOp = 0, zeroQuad = 0;
    size_t promotedScale = 0;
    size_t promotedRotatedScale = 0;
    size_t promotedScaleRotate = 0;
    size_t promotedAsymmetricScale = 0;
    size_t promotedSkewScale = 0;
    size_t promotedSkewComposites = 0;
    size_t promotedCustomScaleBounds = 0;
    size_t promotedOffsetBounds = 0;
    size_t promotedOrientedBounds = 0;
    size_t pendingBoundsCount = 0, varianceSpriteCount = 0;
    size_t promotedArea = 0;
    size_t promotedRoutedTint = 0;
    size_t promotedInstantMoveArea = 0;
    size_t promotedBasicEnterAreaGeometry = 0;
    size_t promotedEditedAreaMove = 0;
    size_t journaledAreaScale = 0, journaledAreaRotate = 0, sampledAreaAffines = 0;
    size_t promotedStackedEnterScaleFade = 0;
    size_t promotedAreaVariance = 0;
    size_t promotedLinkedArea = 0, promotedLinkedTint = 0;
    std::array<size_t, 5> promotedAreaModes{};
    size_t rejectedArea = 0;
    size_t rejectedOnlyArea = 0;
    size_t rejectedScaleSettings = 0;
    size_t rejectedScaleGeometry = 0;
    size_t rejectedEnter = 0;
    size_t rejectedOnlyEnter = 0;
    size_t randomEnterRejections = 0;
    std::array<bool, kEnterChannelCount> usedEnterChannels{};
    size_t promotedEnter = 0;
    bool classicScaleHandoff = false;
    size_t promotedAlternateAtlas = 0;
    size_t promotedColorSprites = 0;
    size_t promotedGlow = 0;
    size_t promotedGlowAndDetail = 0;
    size_t promotedNestedGlow = 0;
    size_t promotedEdgeFade = 0;
    size_t promotedSpriteTrees = 0;
    size_t promotedCustomGlow = 0;
    size_t promotedAdditiveDetails = 0;
    size_t promotedRotatedChildren = 0;
    size_t promotedNormalDetails = 0;
    size_t fixedFramesPromoted = 0;
    size_t fixedFramesReady = 0;
    size_t fixedFramesAuthored = 0;
    size_t rotatingDecorations = 0;
    size_t syncedDecorations = 0;
    size_t disabledRotations = 0;
    bool firstTexPremul = false;
    size_t promotedSolids = 0, promotedSlopes = 0, promotedHazards = 0;
    std::array<size_t, static_cast<size_t>(LiveGameplay::Count)> liveGameplayCounts{};
    std::array<size_t, static_cast<size_t>(LiveDecoration::Count)> liveDecorationCounts{};
    std::array<size_t, static_cast<size_t>(LiveContainer::Count)> liveContainerCounts{};
    size_t nativeContainers = 0;
    StageAudit stageAudit;
};

}
