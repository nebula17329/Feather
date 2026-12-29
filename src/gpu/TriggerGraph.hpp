#pragma once

#include "GpuStaticRendererInternal.hpp"

#include <array>
#include <bitset>
#include <cstdint>
#ifdef FEATHER_MOBILE_REPLAY
#include <map>
#endif
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gdopti::gpu::setup {

struct SpawnedMoves {
    std::array<unsigned, 4> count{};
    std::array<float, 4> largest{};
};

struct LinkedAreaRoute {
    GameObject* pivot;
    CCArray* targets;
    int group;
    int route;
    uint32_t modes;
    bool centered;
    unsigned targetIndex;
};

struct RoutedDirectArea {
    int route;
    CCArray* direct;
    std::unordered_set<GameObject*> members;
};

struct AuthoredAreaMoveRoute {
    unsigned count = 0;
    int center = 0;
    bool mixedCenters = false;
    bool hasXYVariance = false;
};

struct AreaScaleTrigger {
    const EnterEffectObject* single;
    bool hasStepped;
};

enum NativeEnterReason : uint8_t {
    NativeEnterCustomSettings = 1u << 0,
    NativeEnterBasicMode = 1u << 1,
    NativeEnterSharedSide = 1u << 2,
    NativeEnterClassicOverride = 1u << 3,
};
constexpr size_t kNativeEnterReasonCount = 4;

enum RotationDirection : uint8_t {
    PositiveTurn = 1u,
    NegativeTurn = 2u,
    EitherTurn = PositiveTurn | NegativeTurn,
};

struct TriggerGraph {

    std::bitset<kColorChannelCount> blackCapableChannels;
    std::bitset<kColorChannelCount> authoredBlackAdditiveChannels;
    std::vector<uint8_t> dynamicBlending = std::vector<uint8_t>(kColorChannelCount, 0);

    std::unordered_set<int> unsupportedGroups;

    std::unordered_map<int, std::vector<GameObject*>> particleGroupMembers;
    std::unordered_map<int, SpawnedMoves> spawnedInstantMoves;

    std::unordered_set<int> affectedEnterChannels;
#ifdef FEATHER_MOBILE_REPLAY
    std::array<std::bitset<kEnterChannelCount>, 2> enterSides;
    bool usesEnter(const GameObject&, unsigned side) const;
    std::array<float, kEnterChannelCount> firstRandom{};
    std::array<float, kEnterChannelCount> lastRandom{};
    std::array<float, kEnterChannelCount> resetAfterRandom{};
    std::unordered_set<int> repeatedMove, playerAreaMove;
    std::vector<int> enterIds;
    std::unordered_set<int> alphaGroups;
    std::map<std::pair<int, int>, unsigned> depthCounts;
    struct Blocker { int id; bool remapped, pivot, linked, pivotTarget; };
    std::unordered_map<int, Blocker> blockers;
    size_t remapCount = 0;
#endif
    std::array<bool, kEnterChannelCount> enterNonTint{};
    std::array<bool, kEnterChannelCount> enterTint{};
    std::array<bool, kEnterChannelCount> enterVariance{};
    std::array<bool, kEnterChannelCount> enterScale{};
    std::array<bool, kEnterChannelCount> enterFade{};
    std::array<bool, kEnterChannelCount> enterRotate{};
    std::bitset<kEnterChannelCount> zeroLengthEnterChannels;
    std::bitset<kEnterChannelCount> enterGeometry;
    std::unordered_set<int> nativeEnterChannels;

    std::array<uint8_t, kEnterChannelCount> nativeEnterReasons{};
    std::bitset<kEnterChannelCount> randomEnterChannels;
    std::bitset<kEnterChannelCount> basicEnterChannels;
    std::bitset<kEnterChannelCount> defaultFadeEnterChannels;
    std::bitset<kEnterChannelCount> noFadeEnterChannels;
    std::bitset<kEnterChannelCount> classicEnterGeometry;
    std::bitset<kEnterChannelCount> classicEnterScale;
    std::bitset<kEnterChannelCount> classicScaleHandoff;
    std::bitset<kEnterChannelCount> mixedEnterChannels;
    std::bitset<kEnterChannelCount> mixedEnterOppositeStacks;

    std::bitset<kEnterChannelCount> enterRotationState;

    std::unordered_set<int> scaleGroups;
    std::unordered_set<int> pivotScaleGroups;
    std::unordered_set<int> positionOnlyScaleGroups;
    std::unordered_set<int> reflectivePivotScaleGroups;
    std::unordered_set<int> selfPivotDivideScaleGroups;
    std::unordered_set<int> externalPivotDivideScaleGroups;
    std::unordered_set<int> nativeScaleGroups;
    std::unordered_map<int, uint8_t> rotatingGroups;
    std::set<int> selfPivotRotateGroups;
    std::set<int> scaleRelativeRotationGroups;
    bool scaleJournal = false;

    std::unordered_set<int> areaGroups;
    std::unordered_set<int> nativeAreaGroups;
    std::unordered_map<int, uint32_t> areaModes;
    std::unordered_map<int, int> linkedAreaRoutes;

    std::unordered_map<int, uint32_t> directAreaModes;
    std::unordered_set<int> directAreaOnly;
    std::unordered_map<int, std::vector<const EnterEffectObject*>> areaSideTriggers;
    std::unordered_map<int, RoutedDirectArea> routedDirectArea;
    std::unordered_set<int> areaVarianceGroups;
    std::set<int> expandedAreaGroups;
    std::unordered_set<int> editedAreaMoveTargets;
    std::unordered_map<int, std::array<double, 2>> authoredAreaMoves;
    std::unordered_map<int, AuthoredAreaMoveRoute> areaMoveRoutes;
    std::unordered_map<int, uint32_t> areaTriggerGates;
    std::unordered_map<int, uint32_t> scaleTriggerGates;
    std::unordered_map<int, const EnterEffectObject*> singleAreaMove;
    std::unordered_map<int, bool> exactSteppedAreaRotate;
    std::unordered_set<int> singleAreaRotate;
    std::unordered_map<int, AreaScaleTrigger> areaScaleTriggers;

    std::unordered_map<GameObject*, std::vector<LinkedAreaRoute>> linkedAreaTargets;
    std::unordered_set<GameObject*> linkedAreaOrigins;
    std::unordered_set<GameObject*> nativeLinkedAreaTargets;
    std::unordered_map<GameObject*, GameObject*> linkedSets;

    std::set<int> groupFollowGroups;
    std::set<int> moveGroups;
    std::set<int> easedMoveGroups;
    std::set<int> instantMoveGroups;
    std::set<int> instantAndEasedMoveGroups;
    std::set<int> toggleGroups;
    std::set<int> startupMoveGroups;
    std::set<int> nativeMotionGroups;
    std::set<int> keyframeGroups;
    std::set<int> advancedFollowGroups;
    std::set<int> followYGroups;
    std::set<int> constrainedFollowYGroups;
    std::set<int> dynamicRotateGroups;
    std::set<int> enhancedAnimationGroups;
    std::unordered_map<int, int> sharedMotionRoutes;
    std::unordered_set<int> incompatibleMotionRoutes;

    std::unordered_set<int> remappedPivots;
    bool hasMirrorPortals = false;
};

bool linkedAreaReplayCompatible();

}
