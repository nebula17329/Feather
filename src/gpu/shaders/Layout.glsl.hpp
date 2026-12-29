

#pragma once

#include <string>

namespace gdopti::gpu::shaders {

inline const std::string kSpriteLayout = R"GLSL(
#version 430 core
layout(local_size_x = 128) in;

struct GpuSprite {
    vec4 local01;
    vec4 local23; // Exact replay stores top, starting Y angle, and the two skew tangents here.
    vec4 uv01;
    vec4 uv23;
    vec2 startCenter;
    uint comboIndex;
    uint flags;
    uint colorChannel;
    float baseOpacity;
    uint baseColorAndVariance;
    float radius;
    dvec2 liveCenter;
    vec2 positionOffset;
    float startAngle;
    float liveAngle;
    vec2 scale;
    vec2 stockUnrotatedSize;
    vec4 childTransform;
    vec2 cachedPosition;
    vec2 cachedTranslation;
    float cachedAngle;
    float intrinsicOpacity;
    vec2 stockTextureSize;
    vec2 boundsFactorOrAngles;
    vec2 cachedScale;
    vec2 rotationOffset;
    vec2 childCross;
    uint cachedColor;
    int latchedEnterMode;
    uint blendAndOpacity;
    uint beforeAreaColor;
};
// A full Enter visit can leave a Group Scale setter outstanding.
const int classicScaleSettled = 1 << 18;
const int deferredGroupScale = 1 << 20;
const uint previousAreaVisit = 1u << 24u; // colorChannel metadata, above packed RGB
const uint ownKeyframeAxes = 1u << 26u; // colorChannel metadata
const uint linkedScaleAxes = ownKeyframeAxes; // Only on sprites with journalAreaScaleFlag.
const uint journalAreaScaleFlag = 1u << 18u;
const uint rebuildOnActivationFlag = 1u << 19u;
const uint enterResetsAngleFlag = 1u << 31u;
const uint journalAreaRotateFlags = journalAreaScaleFlag | enterResetsAngleFlag;

// Direct Move + Scale without a rotation writer stores the last queried
// texture origin in rotationOffset. A NaN origin means a query is due.
bool retainsAreaOrigin(GpuSprite sp) {
    return isnan(sp.positionOffset.y);
}

// Group Scale and Area Scale share the live axes, but only a dirty
// texture rect takes their final scale. Custom bounds store multipliers
// in stockTextureSize unless the retained-origin route repurposes it.
bool retainsAreaScaleBounds(GpuSprite sp) {
    return (sp.blendAndOpacity & journalAreaRotateFlags) == journalAreaScaleFlag &&
        ((sp.flags & 512u) == 0u || retainsAreaOrigin(sp));
}
)GLSL";

inline constexpr uint32_t kShaderFlagWideAreaHue          = 1u << 0;
inline constexpr uint32_t kShaderFlagJointAreaAxes        = 1u << 1;
inline constexpr uint32_t kShaderFlagTintDetailState      = 1u << 2;
inline constexpr uint32_t kShaderFlagClassicScaleHandoff  = 1u << 3;
inline constexpr uint32_t kShaderFlagLinkedVisibility     = 1u << 4;
inline constexpr uint32_t kShaderFlagRetainedAreaRects    = 1u << 5;
inline constexpr uint32_t kShaderFlagMovingAreaOrigin     = 1u << 6;
inline constexpr uint32_t kShaderFlagAreaFadeChannel      = 1u << 7;
inline constexpr uint32_t kShaderFlagSignedCustomBounds   = 1u << 8;
inline constexpr uint32_t kShaderFlagInvalidateAffine     = 1u << 9;
inline constexpr uint32_t kShaderFlagDeferAreaAxes        = 1u << 10;
inline constexpr uint32_t kShaderFlagFractionalCorners    = 1u << 11;
inline constexpr uint32_t kShaderFlagBlackChildOpacity    = 1u << 12;
inline constexpr uint32_t kShaderFlagRotatingDetail       = 1u << 13;
inline constexpr uint32_t kShaderFlagSmallAngles          = 1u << 14;
inline constexpr uint32_t kShaderFlagSideHistory          = 1u << 15;
inline constexpr uint32_t kShaderFlagMovingSelfPivot      = 1u << 16;
inline constexpr uint32_t kShaderFlagOverlappingRotations = 1u << 17;
inline constexpr uint32_t kShaderFlagScaledAnimation      = 1u << 18;
inline constexpr uint32_t kShaderFlagAreaFadeState        = 1u << 19;
inline constexpr uint32_t kShaderFlagEnterRotationState   = 1u << 20;

inline constexpr const char* kShaderFlagsHeader = R"GLSL(
uniform uvec4 u_shaderFlags;
const uint sfWideAreaHue          = 1u << 0u;
const uint sfJointAreaAxes        = 1u << 1u;
const uint sfTintDetailState      = 1u << 2u;
const uint sfClassicScaleHandoff  = 1u << 3u;
const uint sfLinkedVisibility     = 1u << 4u;
const uint sfRetainedAreaRects    = 1u << 5u;
const uint sfMovingAreaOrigin     = 1u << 6u;
const uint sfAreaFadeChannel      = 1u << 7u;
const uint sfSignedCustomBounds   = 1u << 8u;
const uint sfInvalidateAffine     = 1u << 9u;
const uint sfDeferAreaAxes        = 1u << 10u;
const uint sfFractionalCorners    = 1u << 11u;
const uint sfBlackChildOpacity    = 1u << 12u;
const uint sfRotatingDetail       = 1u << 13u;
const uint sfSmallAngles          = 1u << 14u;
const uint sfSideHistory          = 1u << 15u;
const uint sfMovingSelfPivot      = 1u << 16u;
const uint sfOverlappingRotations = 1u << 17u;
const uint sfScaledAnimation      = 1u << 18u;
const uint sfAreaFadeState        = 1u << 19u;
const uint sfEnterRotationState   = 1u << 20u;
)GLSL";

}
