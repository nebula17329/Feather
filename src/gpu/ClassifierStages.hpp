#pragma once

#include "GpuStaticRendererInternal.hpp"
#include "TriggerGraph.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace gdopti::gpu::setup {

namespace group_flags {
enum GroupMembership : uint16_t {
    Moves = 1u << 0, Follows = 1u << 1, HasNativeMotion = 1u << 2, HasRotation = 1u << 3,
    AnimatesEnhanced = 1u << 4, MovesAtStartup = 1u << 5, Toggles = 1u << 6,
    MovesInstantAndEased = 1u << 7, ScalesRelatively = 1u << 8, HasExpandedArea = 1u << 9,
    MovesInstantly = 1u << 10, RotatesAboutSelf = 1u << 11, MovesEased = 1u << 12, HasEditedAreaMove = 1u << 13,
    DirectAreaOnly = 1u << 14, HasAreaSideHistory = 1u << 15,
};

enum GroupEffect : uint32_t {
    Unsupported = 1u << 0, Scale = 1u << 1, PivotScale = 1u << 2,
    ReflectivePivotScale = 1u << 3, SelfPivotDivideRotate = 1u << 4,
    NativeScale = 1u << 5, Rotate = 1u << 6, NativeMotion = 1u << 7,
    Keyframe = 1u << 8, AdvancedFollow = 1u << 9, FollowY = 1u << 10,
    DynamicRotate = 1u << 11, Area = 1u << 12, NativeArea = 1u << 13,
    LinkedArea = 1u << 14, AreaVariance = 1u << 15,
};

constexpr unsigned kAreaModeShift = 16;
}

struct GroupStage {
    bool unsupportedEffect = false;
    bool usesScale = false;
    bool usesPivotScale = false;
    bool usesReflectivePivotScale = false;
    bool usesSelfPivotDivideScale = false;
    bool nativeScale = false;
    bool rotates = false;
    bool keyframe = false;
    bool advancedFollow = false;
    bool followY = false;
    bool dynamicRotate = false;
};

GroupStage resolveGroupStage(uint32_t effects, bool nativeMotion);

struct AreaModes {
    uint32_t modes = 0;
    uint32_t geometry = 0;
    bool usesArea = false;
    bool nativeAreaGroup = false;
    bool linkedAreaGroup = false;
    bool variance = false;
    bool geometric = false;
    bool scale = false;
    bool rotate = false;
    bool move = false;
    bool fade = false;
    bool tint = false;
};

AreaModes resolveAreaModes(uint32_t effects);

enum class EnterRejection : uint8_t {
    None,
    Disabled,
    ChannelRange,
    NativeChannel,
    GameplayDetachment,
    ClassicScaleOffset,
    AffineGroupOverflow,
    AffineAreaParent,
    AffinePositionOffset,
    AffineSkew,
    AffineIgnoreAnchor,
    TintHsvChild,
    VarianceIndex,
    BlackObject,
    PositionOffset,
    GroupParent,
    Count,
};

std::string_view enterRejectionName(EnterRejection rejection);

struct EnterStageInput {
    GameObject* obj = nullptr;
    const TriggerGraph* graph = nullptr;
    uint32_t effects = 0;
    size_t keyCapacity = 0;
    size_t varianceValues = 0;
    std::span<CCSprite* const> childSprites;
    bool allowEnter = false;
    bool authoredEnter = false;
    bool nativeEnter = false;
    bool gameplay = false;
    bool keepNativeObject = false;
    bool nativeMotion = false;
    bool replaysClassicGeometry = false;
    bool easedClassicEnter = false;
    bool shadedDetail = false;
    bool blackChildren = false;
    bool canBlend = false;
    bool animatedAxes = false;
};

struct EnterStage {
    size_t channel = 0;
    bool indexed = false;
    bool affectedEnter = false;
    bool needsEnterAffine = false;
    bool stackedEnterScaleFade = false;
    bool requiresEnterDetachment = false;
    bool usesEnterVariance = false;
    bool classicKeyframeScale = false;
    bool scaledGeometry = false;
    bool usesEnter = false;
    bool usesEnterAffine = false;
    bool unsupportedEnter = false;
    EnterRejection rejection = EnterRejection::None;
};

EnterStage resolveEnterStage(const EnterStageInput& input);

enum class DetailRouteRejection : uint8_t {
    None,
    MissingChannel,
    NativeAnchor,
    BothDynamic,
    AdditiveMainDynamicDetail,
    Count,
};

std::string_view detailRouteRejectionName(DetailRouteRejection rejection);

struct ColorRouteInput {
    GameObject* obj = nullptr;
    CCSprite* detailSprite = nullptr;
    std::span<const uint8_t> initBlending;
    std::span<const uint8_t> dynamicBlending;
    bool keepNativeObject = false;
};

struct ColorRoute {
    bool validChannel = false;
    int colorID = 0;
    int detailColorID = 0;
    bool blending = false;
    bool isDynBlend = false;
    bool shadedDetail = false;
    bool detailDynamicBlend = false;
    bool detailBlending = false;

    bool independentBlend = false;

    bool independentNormalDetail = false;

    bool canBlend = false;
    DetailRouteRejection rejection = DetailRouteRejection::None;
};

ColorRoute resolveColorRoute(const ColorRouteInput& input);

struct StageAudit {
    std::array<size_t, static_cast<size_t>(EnterRejection::Count)> enter{};
    std::array<size_t, static_cast<size_t>(DetailRouteRejection::Count)> detailRoute{};

    std::array<size_t, 5> nativeEnterChannel{};
};

}
