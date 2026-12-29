

#pragma once

#include <string>

namespace gdopti::gpu::shaders {

inline void appendComputeResources(std::string& source, bool fp32,
                                   bool frameExtrapolation = false) {
    source += R"GLSL(

struct GroupState {
    vec4 posMat01;
    vec2 posOffset;
    uint areaModes;
    uint areaGeometryCount;
    vec4 rotMat01;
    float opacity;
    uint visible;
    uint areaStart;
    uint areaCount;
};

struct GpuVertex {
    float x;
    float y;
    float z;
    uint rgba;
    vec2 uv;
};

struct DrawCmd {
    uint count;
    uint instanceCount;
    uint firstIndex;
    int baseVertex;
    uint baseInstance;
};

layout(std430, binding = 0) buffer SpriteBuffer {
    GpuSprite b_sprites[];
};

layout(std430, binding = 1) writeonly buffer VertexBuffer {
    GpuVertex b_vertices[];
};

layout(std430, binding = 2) writeonly buffer CmdBuffer {
    DrawCmd b_cmds[];
};

layout(std430, binding = 3) readonly buffer ColorBuffer {
    vec4 b_colors[];
};

layout(std430, binding = 4) readonly buffer GroupBuffer {
    GroupState b_groups[];
};

layout(std430, binding = 5) readonly buffer BlendBuffer {
    uint b_blending[];
};

layout(std430, binding = 6) readonly buffer OrderedChunks {
    uvec2 b_chunks[];
};

#ifdef GDOPTI_ARRIVAL
layout(std430, binding = 7) buffer DetailArrivals { uint b_arrival[]; };
uniform uint u_arrivalPass;
uint arrivalAddress(uint index) {
    return b_arrival[index >> 7u] + (index & 127u) * 4u;
}
#endif
uniform uint u_chunkOffset;
uniform int u_visibilityOnly;
uniform vec4 u_viewRect;
uniform vec2 u_screenSize;
#ifdef GDOPTI_OVERDRAW_PASS
// Depth pre-pass inputs. Each ordered chunk has a (depth base, flags) pair at
// u_occlusionTable + command: flag 1 orders the chunk's depth, flag 2 lets its
// fully opaque sprites write blockers. UINT_MAX means no table this dispatch.
uniform uint u_occlusionTable;
uniform uint u_blockerCapacity;
uniform uint u_blockerRectBase;
uniform vec3 u_blockerMargins; // Edge margin, min blocker extent (world units), and inv viewport area.
uniform uint u_tightQuadOffset; // UINT_MAX when off; spriteCount when tight hulls are active.
uniform uint u_quadOffsetBase;  // Base vec4 index in b_blockerRects for sprite quad prefix offsets.
shared uint s_extraQuad1[4];
shared uint s_extraQuad2[4];
layout(std430, binding = 14) readonly buffer BlockerRects { vec4 b_blockerRects[]; };
layout(std430, binding = 15) buffer Blockers {
    uint b_blockerCommand[8]; // DrawArraysIndirect, blocker coverage, padding
    vec4 b_blockers[];
};

// Window depth 1 - (2 order + 2) / 2^22 for a sprite and one step farther
// for its blocker. Native quads keep z = 0, which is window depth 0.5.
float occlusionDepth(uint order, uint blocker) {
    return -1024.0 + float(2u * order + 2u - blocker) * (1.0 / 2048.0);
}

void emitBlocker(uint spriteIdx, uint order, vec2 q0, vec2 q1, vec2 q2, vec2 q3,
                 vec2 t0, vec2 t1, vec2 t2, vec2 t3) {
    // Per-sprite packed reference into the unique-frame opaque rectangle table.
    uint ref = floatBitsToUint(b_blockerRects[spriteIdx >> 2u][spriteIdx & 3u]);
    if (ref == 0u) return;
    vec4 rect = b_blockerRects[u_blockerRectBase + (ref >> 3u)];
    // One affine texture map over a parallelogram quad. Only an upright or
    // quarter-turned frame maps the texel rectangle to a quad rectangle.
    vec2 du = t1 - t0;
    vec2 dv = t3 - t0;
    bool upright = du.y == 0.0 && dv.x == 0.0 && du.x != 0.0 && dv.y != 0.0;
    bool turned = du.x == 0.0 && dv.y == 0.0 && du.y != 0.0 && dv.x != 0.0;
    if ((!upright && !turned) || any(notEqual(t2, t1 + dv))) return;
    vec2 edgeA = q1 - q0;
    vec2 edgeB = q3 - q0;
    float lengthA = length(edgeA);
    float lengthB = length(edgeB);
    if (!(lengthA > 0.0 && lengthB > 0.0)) return;
    vec2 skew = q2 - (q1 + edgeB);
    if (!(dot(skew, skew) <= 0.25 * u_blockerMargins.x * u_blockerMargins.x)) return;
    vec2 a = upright ? (rect.xz - t0.x) / du.x : (rect.yw - t0.y) / du.y;
    vec2 b = upright ? (rect.yw - t0.y) / dv.y : (rect.xz - t0.x) / dv.x;
    // Margins and extents hold perpendicular to the sides. Across edge A the
    // quad spans its area over the length of B, which is less than A when skewed.
    float area = abs(edgeA.x * edgeB.y - edgeA.y * edgeB.x);
    float acrossA = area / lengthB;
    float acrossB = area / lengthA;
    if (!(acrossA > 0.0 && acrossB > 0.0)) return;
    vec2 rangeA = vec2(min(a.x, a.y), max(a.x, a.y)) + vec2(1.0, -1.0) * (u_blockerMargins.x / acrossA);
    vec2 rangeB = vec2(min(b.x, b.y), max(b.x, b.y)) + vec2(1.0, -1.0) * (u_blockerMargins.x / acrossB);
    if (!(rangeA.x >= 0.0 && rangeB.x >= 0.0 && rangeA.y <= 1.0 && rangeB.y <= 1.0)) return;
    if (!((rangeA.y - rangeA.x) * acrossA >= u_blockerMargins.y &&
          (rangeB.y - rangeB.x) * acrossB >= u_blockerMargins.y)) return;
    uint slot = atomicAdd(b_blockerCommand[1], 1u);
    if (slot >= u_blockerCapacity) return;
    vec2 bOrigin = q0 + rangeA.x * edgeA + rangeB.x * edgeB;
    vec2 extentA = (rangeA.y - rangeA.x) * edgeA;
    vec2 extentB = (rangeB.y - rangeB.x) * edgeB;
    float worldArea = abs(extentA.x * extentB.y - extentA.y * extentB.x);
    vec2 bLo = min(min(bOrigin, bOrigin + extentA), min(bOrigin + extentB, bOrigin + extentA + extentB));
    vec2 bHi = max(max(bOrigin, bOrigin + extentA), max(bOrigin + extentB, bOrigin + extentA + extentB));
    vec2 cLo = max(bLo, u_viewRect.xy);
    vec2 cHi = min(bHi, u_viewRect.zw);
    vec2 cSz = max(cHi - cLo, vec2(0.0));
    float bBoxArea = (bHi.x - bLo.x) * (bHi.y - bLo.y);
    float visFrac = bBoxArea > 1e-6 ? clamp((cSz.x * cSz.y) / bBoxArea, 0.0, 1.0) : 0.0;
    uint covUnits = uint(min(worldArea * visFrac * u_blockerMargins.z, 4.0) * 4096.0);
    if (covUnits != 0u) atomicAdd(b_blockerCommand[4], covUnits);
    b_blockers[2u * slot] = vec4(bOrigin, extentA);
    b_blockers[2u * slot + 1u] = vec4(extentB, occlusionDepth(order, 1u), 0.0);
}
#endif
#ifdef GDOPTI_POTATO_MODE
uniform vec3 u_potatoClipX;
uniform vec3 u_potatoClipY;
uniform vec2 u_potatoHalfViewport;

vec2 potatoClipPosition(vec2 p) {
    return vec2(dot(u_potatoClipX, vec3(p, 1.0)), dot(u_potatoClipY, vec3(p, 1.0)));
}
#endif
#ifdef GDOPTI_SCREEN_FLIP
uniform vec4 u_screenFlip; // Progress, camera X, width, and sprite flip action.
#endif
#ifdef GDOPTI_AUDIO_SCALE
uniform vec2 u_audioPulse; // Pulse scalar and whether visibility has sampled it.
#endif
#ifdef GDOPTI_ROTATING_DECORATIONS
uniform vec2 u_rotationStep; // Visibility delta and whether a pass supplied it.
#endif
)GLSL";
    if (frameExtrapolation) {
        source += "uniform float u_extrapSubTickSec;\n";
    }
    source += R"GLSL(#if defined(GDOPTI_ROTATING_DECORATIONS) || defined(GDOPTI_SYNCED_ATLAS) || defined(GDOPTI_AREA_FADE_STATE)
layout(std430, binding = 12) buffer AnimationStateBuffer { uint b_animationState[]; };
#endif
#ifdef GDOPTI_AREA_FADE_STATE
uniform uvec2 u_areaFadeState; // (base word offset in b_animationState, m_commandIndex)
#endif
#ifdef GDOPTI_SYNCED_ATLAS
uniform vec2 u_syncedClock; // Native total time and whether visibility has sampled it.
uniform uint u_syncedVisit;
struct SyncedAtlasFrame {
    vec4 rect;
    vec4 uv01;
    vec4 uv23;
};
layout(std430, binding = 11) readonly buffer SyncedFrameBuffer { SyncedAtlasFrame b_syncedFrames[]; };
// The first writer in a visibility pass preserves both previous opacity bits.
void rememberSyncedOpacity(uint index, uint bit, bool hasOpacity) {
    uint old = atomicAdd(b_animationState[index], 0u);
    for (;;) {
        uint state = old;
        if ((state >> 4u) != u_syncedVisit) {
            uint previousOpacity = state & 3u;
            state = (u_syncedVisit << 4u) | (previousOpacity << 2u) | previousOpacity;
        }
        uint next = hasOpacity ? state | bit : state & ~bit;
        uint observed = atomicCompSwap(b_animationState[index], old, next);
        if (observed == old) return;
        old = observed;
    }
}
#endif
uniform ivec4 u_sections;
uniform ivec4 u_previousSections;
uniform vec2 u_sectionFactor;
uniform vec4 u_stockView;
#if defined(GDOPTI_ENTER) || defined(GDOPTI_ORDINARY_EDGE_FADE)
uniform vec4 u_enterCamera;
const uint enterRightSide = 4096u;
const uint enterIgnoreFade = 1u << 23u;
const uint enterLeftSide = 16384u;
#endif
#ifdef GDOPTI_CLASSIC_ENTER
uniform float u_classicEnterMidY;
#endif
const uint enterAffine = 32768u;
const uint detailSprite = 1u << 24u;
const uint areaFadeBit = 8u;
const uint sampledAffine = 1u << 31u;
const uint sampledActivation = 1u << 30u;
const uint cachesGlowOpacity = 1u << 24u; // baseColorAndVariance
const uint legacyBlackFade = 1u << 26u;
const uint tracksBlackOpacity = 1u << 27u;
const uint untrackedBlackState = 3u;

uint blackColorState(vec3 colorBytes, uint previousState) {
    return all(equal(colorBytes, vec3(0.0))) ? min(previousState + 1u, 2u) : 0u;
}
const uint retainScaleAxes = 1u << 28u; // baseColorAndVariance
#ifdef GDOPTI_SPRITE_TREES
struct SpriteTreeTransform {
    vec4 axes;
    vec2 translation;
};
layout(std430, binding = 10) readonly buffer SpriteTreeBuffer { SpriteTreeTransform b_spriteTreeSteps[]; };
#endif
#ifdef GDOPTI_CUSTOM_GLOW
uniform uint u_glowBackground;
uniform uint u_glowLightBackground;
#endif
const uint collapseBottomLeft = 1u << 25u;
const uint collapseBottomRight = 1u << 26u;
const uint collapseTopRight = 1u << 27u;
const uint collapseTopLeft = 1u << 28u;
#ifdef GDOPTI_ENTER
// Each channel has a right/left pair of (first, end, native mode, unused) headers.
layout(std430, binding = 9) readonly buffer EnterBuffer { vec4 b_enter[]; };
#ifdef GDOPTI_RANDOM_ENTER
layout(std430, binding = 13) readonly buffer RandomEnterRoots { uint b_randomEnterRoots[]; };
#endif
#endif

uniform uint u_stockOffset;

shared uint s_visible[4];

vec2 stockCorner(vec2 local, vec2 a, vec2 b, vec2 translation) {
    precise vec2 position = (a * local.x + b * local.y) + translation;
    return position;
}

#ifdef GDOPTI_SPECIAL_BOUNDS
vec2 accumulateOrientedMinimum(vec2 minimum, vec2 point) {
    return mix(min(minimum, point), point, equal(minimum, vec2(0.0)));
}

vec4 orientedBounds(GpuSprite sp, vec2 center) {
    // OBB2D constructs the corners with a float add or subtract for each axis.
    precise vec2 halfSize = ((sp.stockUnrotatedSize * sp.stockTextureSize) * abs(sp.scale)) * 0.5;
    precise float angle = sp.startAngle + sp.rotationOffset.x;
    vec2 sc = replaySinCos(angle, true);
    precise vec2 x = sc.yx * halfSize.x;
    precise vec2 y = vec2(-sc.x, sc.y) * halfSize.y;
    precise vec2 bl = (center - x) - y;
    precise vec2 br = (center + x) - y;
    precise vec2 tr = (center + x) + y;
    precise vec2 tl = (center - x) + y;
    // GD treats zero as an unset minimum and starts the maxima at zero.
    vec2 lo = accumulateOrientedMinimum(bl, br);
    lo = accumulateOrientedMinimum(lo, tr);
    lo = accumulateOrientedMinimum(lo, tl);
    vec2 hi = max(vec2(0.0), max(max(bl, br), max(tr, tl)));
    return vec4(lo, hi - lo);
}
#endif

#if defined(GDOPTI_ENTER) || defined(GDOPTI_AREA)
vec3 tintHsv(vec3 colorBytes, vec4 tint, float progress, float hueAdjustment) {
    precise float effect = 1.0 - progress;
    precise float hueDelta = hueAdjustment * effect;
    precise float saturation = tint.x * effect;
    precise float value = tint.y * effect;
    if (tint.z == 0.0) saturation += 1.0 - effect;
    if (tint.w == 0.0) value += 1.0 - effect;
    if (hueDelta == 0.0 && tint.z == 0.0 && tint.w == 0.0 && saturation == 1.0 && value == 1.0) return colorBytes;

)GLSL";

    if (fp32) {
        source += R"GLSL(    precise vec3 rgb = colorBytes * 0.003921568859368563;
    float sourceValue = max(max(rgb.r, rgb.g), rgb.b);
    float chroma = sourceValue - min(min(rgb.r, rgb.g), rgb.b);
    float sourceSaturation = sourceValue > 0.0 ? chroma / sourceValue : 0.0;
    float hue = sourceValue > 0.0 ? 0.0 : -1.0;
    if (chroma != 0.0) {
        if (rgb.r == sourceValue) hue = (rgb.g - rgb.b) / chroma;
        else if (rgb.g == sourceValue) hue = (rgb.b - rgb.r) / chroma + 2.0;
        else hue = (rgb.r - rgb.g) / chroma + 4.0;
        hue *= 60.0;
        if (hue < 0.0) hue += 360.0;
    }
    if (hueDelta != 0.0) {
        hue += hueDelta;
        if (hue < 0.0) hue += 360.0;
        else if (hue > 360.0) hue = float(int(hue) % 360);
    }
    float s = clamp(tint.z != 0.0 ? sourceSaturation + saturation : sourceSaturation * saturation, 0.0001, 1.0);
    float v = clamp(tint.w != 0.0 ? sourceValue + value : sourceValue * value, 0.0001, 1.0);
    float position = (hue >= 360.0 ? 0.0 : hue) * 0.01666666753590107;
    int sector = int(position);
    float fraction = position - float(sector);
    float low = v * (1.0 - s);
    float down = v * (1.0 - s * fraction);
    float up = v * (1.0 - s * (1.0 - fraction));
    vec3 adjusted = sector == 0 ? vec3(v, up, low) : sector == 1 ? vec3(down, v, low) :
        sector == 2 ? vec3(low, v, up) : sector == 3 ? vec3(low, down, v) :
        sector == 4 ? vec3(up, low, v) : vec3(v, low, down);
    return (u_shaderFlags.x & sfWideAreaHue) != 0u ? vec3(ivec3(adjusted * 255.0) & 255) : floor(adjusted * 255.0);
)GLSL";
    } else {
        source += R"GLSL(    // GD normalizes its byte colors in float, then Cocos converts in double.
    precise vec3 normalized = colorBytes * 0.003921568859368563;
    dvec3 rgb = dvec3(normalized);
    double sourceValue = max(max(rgb.r, rgb.g), rgb.b);
    double chroma = sourceValue - min(min(rgb.r, rgb.g), rgb.b);
    precise double hue = -1.0LF;
    double sourceSaturation = 0.0LF;
    if (sourceValue > 0.0LF) {
        sourceSaturation = chroma / sourceValue;
        if (chroma == 0.0LF) hue = 0.0LF;
        else if (rgb.r == sourceValue) hue = (rgb.g - rgb.b) / chroma;
        else if (rgb.g == sourceValue) hue = (rgb.b - rgb.r) / chroma + 2.0LF;
        else hue = (rgb.r - rgb.g) / chroma + 4.0LF;
        hue *= 60.0LF;
        if (hue < 0.0LF) hue += 360.0LF;
    }
    if (hueDelta != 0.0) {
        hue += double(hueDelta);
        if (hue < 0.0LF) hue += 360.0LF;
        else if (hue > 360.0LF) hue = double(int(hue) % 360);
    }

    const double minimum = 0.00009999999747378752LF;
    double s = clamp(tint.z != 0.0 ? sourceSaturation + double(saturation) : sourceSaturation * double(saturation), minimum, 1.0LF);
    double v = clamp(tint.w != 0.0 ? sourceValue + double(value) : sourceValue * double(value), minimum, 1.0LF);
    precise double position = (hue >= 360.0LF ? 0.0LF : hue) * 0.01666666753590107LF;
    int sector = int(position);
    precise double fraction = position - double(sector);
    precise double low = v * (1.0LF - s);
    precise double down = v * (1.0LF - (s * fraction));
    precise double up = v * (1.0LF - (s * (1.0LF - fraction)));
    dvec3 adjusted;
    switch (sector) {
        case 0: adjusted = dvec3(v, up, low); break;
        case 1: adjusted = dvec3(down, v, low); break;
        case 2: adjusted = dvec3(low, v, up); break;
        case 3: adjusted = dvec3(low, down, v); break;
        case 4: adjusted = dvec3(up, low, v); break;
        default: adjusted = dvec3(v, low, down); break;
    }
)GLSL";

        source += R"GLSL(    return (u_shaderFlags.x & sfWideAreaHue) != 0u
        ? vec3(ivec3(adjusted * 255.0LF) & 255)
        : vec3(floor(adjusted * 255.0LF));
)GLSL";
    }
    source += R"GLSL(}
#endif

#ifdef GDOPTI_AREA
vec3 applyAreaTint(vec3 color, AreaStep step, float progress) {
    if ((step.flags & 2u) != 0u) {
        vec4 adjustment = vec4(step.values.yz, (step.flags & 4u) != 0u ? 1.0 : 0.0,
                              (step.flags & 8u) != 0u ? 1.0 : 0.0);
        return tintHsv(color, adjustment, progress, step.values.x);
    }
    // Stock selects the target outright below zero and the source at one.
    precise float strength = clamp(progress * step.shape.z + (1.0 - step.shape.z), 0.0, 1.0);
    precise vec3 tinted = (color - step.values) * strength + step.values;
    return floor(tinted);
}
#endif

#if defined(GDOPTI_ENTER) || defined(GDOPTI_ORDINARY_EDGE_FADE)
bool enterRight(uint flags, float x) {
    return (flags & enterRightSide) != 0u ||
        ((flags & enterLeftSide) == 0u && x > u_enterCamera.z);
}

void rememberEnterSide(inout GpuSprite sp, bool right, bool latch) {
    sp.flags &= ~(enterRightSide | enterLeftSide);
    if (latch) sp.flags |= right ? enterRightSide : enterLeftSide;
}

float ordinaryEdgeOpacity(float x, bool right, float margin) {
    precise float distance = right ? u_enterCamera.y - (x - margin) : (x + margin) - u_enterCamera.x;
    if (distance >= 70.0) return 1.0;
    if (distance <= 0.0) return 0.0;
    // Round the division to float as GD does before clamping the progress.
)GLSL";
    source += fp32 ? "    return distance / 70.0;\n"
                   : "    return float(double(distance) / 70.0LF);\n";
    source += R"GLSL(}
#endif
)GLSL";
}

}
