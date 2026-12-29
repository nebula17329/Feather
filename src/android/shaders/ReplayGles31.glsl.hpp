#pragma once

namespace gdopti::gles {
inline constexpr char quad_main[] = R"glsl(#version 310 es
precision highp float;
precision highp int;
layout(local_size_x = 128, local_size_y = 1, local_size_z = 1) in;

uniform uvec4 u_count;
uniform vec4 u_chunkOffset;
uniform vec4 u_firstChunk;
uniform uvec4 u_mode;
uniform vec4 u_start;
uniform uvec4 u_firstGroup;
uniform vec4 u_cameraEdges;
uniform vec4 u_viewRect;

struct GpuSprite {
    vec2 localP[4], uv[4];
    vec2 startCenter;
    uint comboIndex, flags, colorChannel;
    float baseOpacity;
    uint baseColorAndVariance;
    float radius;
    vec4 liveCenter;
    vec2 positionOffset;
    float startAngle, liveAngle;
    vec2 scale, stockUnrotatedSize;
    vec4 childTransform;
    vec2 cachedPosition, cachedTranslation;
    float cachedAngle, intrinsicOpacity;
    vec2 stockTextureSize, boundsFactorOrAngles, cachedScale, rotationOffset, childCross;
    uint cachedColor;
    int latchedEnterMode;
    uint blendAndOpacity, beforeAreaColor;
};
struct ResetSeed {
    vec4 center;
    vec2 scale, rounded, angles, baseAngles, rotationOffset, cachedScale;
    float margin;
    uint color, beforeArea, route;
};
struct TransformStep {
    vec4 movement, affine;
    vec2 translation, pivot, returnOffset;
    float angle;
    uint operation;
};
struct GpuVertex { float x, y, z; uint rgba; vec2 uv; };
struct DrawCmd { uint count, instanceCount, firstIndex; int baseVertex; uint baseInstance; };
struct LivePose { vec4 affine; vec2 translation; uint rgba, visible; };
struct MobileCombo { vec4 delta; uint enabled; float opacity; uint areaBegin, areaEnd; };

layout(std430, binding = 0) buffer BSprites { GpuSprite sprites[]; };
layout(std430, binding = 1) writeonly buffer BVertices { GpuVertex vertices[]; };
layout(std430, binding = 2) writeonly buffer BCommands { DrawCmd commands[]; };
layout(std430, binding = 3) readonly buffer BPalette { vec4 palette[]; };
layout(std430, binding = 4) readonly buffer BCombos { MobileCombo combos[]; };
layout(std430, binding = 5) buffer BUsed { uint used; };
layout(std430, binding = 6) writeonly buffer BIds { uint ids[]; };
layout(std430, binding = 7) readonly buffer BPoses { LivePose poses[]; };
layout(std430, binding = 9) readonly buffer BEffects { vec4 effects[]; };
layout(std430, binding = 10) readonly buffer BSamples { float samples[]; };
layout(std430, binding = 11) readonly buffer BVariancetable { float varianceTable[]; };
layout(std430, binding = 12) readonly buffer BBlends { uint blends[]; };
layout(std430, binding = 13) readonly buffer BPoseindices { uint poseIndices[]; };

shared uint prefix[128];
shared uint base;

float saturate(float x) { return clamp(x, 0.0, 1.0); }
vec3 saturate(vec3 x) { return clamp(x, 0.0, 1.0); }

// One xy pair per scalar, high word first. Compile without contraction or
// reassociation. The correction survives cancellation at a distant origin.
vec2 pairAdd(vec2 a, vec2 b) {
    float sum = a.x + b.x;
    float bp = sum - a.x;
    float err = ((a.x - (sum - bp)) + (b.x - bp)) + (a.y + b.y);
    float hi = sum + err;
    return vec2(hi, (sum - hi) + err);
}
vec4 moveCenter(vec4 a, vec4 b) {
    return vec4(pairAdd(a.xy, b.xy), pairAdd(a.zw, b.zw));
}
vec2 position(vec4 p) { return p.xz + p.yw; }

// The ordinary fade includes the authored margin. Classic geometry always
// uses the unmodified center and the same 70 world-unit ramp at either zoom.
float edgeProgress(float x, bool right, float margin, vec4 camera) {
    float distance = right ? camera.y - (x - margin) : (x + margin) - camera.x;
    return saturate(distance / 70.0);
}

// FP32 ccpForAngle((degrees - 90) * pi/180) from prepareEnter, including
// the residual X component of the nominally vertical directions.
vec2 classicOffset(int mode, bool upper, float inverse) {
    float amount = inverse * 100.0;
    switch (mode) {
        case -6: return vec2(0.0, -amount);
        case -5: return vec2(0.0, amount);
        case -7: return vec2(-amount, 0.0);
        case -8: return vec2(amount, 0.0);
        case -9: return amount * vec2(0.70710677, upper ? 0.70710677 : -0.70710677);
        case -10: return amount * (upper ? vec2(-0.70710683, 0.70710671) : vec2(-0.70710677, -0.70710677));
        case -12: return amount * vec2(-4.371139e-8, upper ? 1.0 : -1.0);
        case -13: return amount * (upper ? vec2(1.1924881e-8, -1.0) : vec2(-4.371139e-8, 1.0));
        default: return vec2(0.0);
    }
}

// Each operation is four float4s. The first pair of range is a world
// origin for Area, or an edge offset for Enter. Its last pair is the
// signed integer length and normalized dead zone.
float progressAt(float distance, vec4 range) {
    float fraction = distance / float(int(range.z));
    return saturate((fraction - range.w) / (1.0 - range.w));
}

// The CPU checks the whole [index, index + 18] interval at admission.
// Keep the table live across resets and use GD's operation-specific offsets.
float areaProgress(vec2 center, vec4 range, vec4 shape, vec4 variance,
                          float yVariance, uint seed) {
    uint flags = uint(shape.w);
    range.z += variance.x * varianceTable[seed + 0u];
    float offset = variance.y * varianceTable[seed + 1u];
    vec2 origin = range.xy + vec2(offset, yVariance * varianceTable[seed + 2u]);
    vec2 delta = center - origin;
    uint axis = (flags >> 4u) & 3u;
    float d = (axis == 2u ? center.y - range.y : center.x - range.x) + offset;
    float distance = axis != 0u ? d * (d < 0.0 ? shape.x : shape.y) : sqrt(delta.x * delta.x + delta.y * delta.y);
    float p = progressAt(distance, range);
    return (flags & 64u) != 0u ? 1.0 - p : p;
}

float eased(float p, float offset, uint count) {
    if (offset == -2.0) return sqrt(p);
    if (offset < 0.0 || p >= 1.0) return p;
    uint step = uint(p * 100.0);
    uint i = uint(offset) + step;
    if (i + 1u >= count) return p;
    float base = samples[i];
    return ((p - float(step) * .01) * (samples[i+1u] - base)) * 100.0 + base;
}

// Apply the interpolated HSV adjustment, not an RGB crossfade to
// the final HSV color. GD truncates to bytes between successive tints.
vec3 tintHsv(vec3 bytes, vec3 hsv, float progress, uint flags) {
    float weight = 1.0 - progress;
    vec3 adj = hsv * weight;
    bool addS = (flags & 1024u) != 0u, addV = (flags & 2048u) != 0u;
    if (!addS) adj.y += 1.0 - weight;
    if (!addV) adj.z += 1.0 - weight;
    if (!addS && !addV && adj.x == 0.0 && adj.y == 1.0 && adj.z == 1.0) return bytes;
    vec3 rgb = bytes * (1.0 / 255.0);
    float high = max(max(rgb.r, rgb.g), rgb.b);
    float delta = high - min(min(rgb.r, rgb.g), rgb.b);
    float sat = high > 0.0 ? delta / high : 0.0;
    float hue = high > 0.0 ? 0.0 : -1.0;
    if (delta != 0.0) {
        hue = high == rgb.r ? (rgb.g - rgb.b) / delta :
              high == rgb.g ? (rgb.b - rgb.r) / delta + 2.0 : (rgb.r - rgb.g) / delta + 4.0;
        hue *= 60.0;
        if (hue < 0.0) hue += 360.0;
    }
    if (adj.x != 0.0) {
        hue += adj.x;
        if (hue < 0.0) hue += 360.0;
        else if (hue > 360.0) hue = float(int(hue) % 360);
    }
    float s = clamp(addS ? sat + adj.y : sat * adj.y, .0001, 1.0);
    float v = clamp(addV ? high + adj.z : high * adj.z, .0001, 1.0);
    float pos = (hue >= 360.0 ? 0.0 : hue) * .01666666753590107;
    int sector = int(pos);
    float f = pos - float(sector);
    float low = v * (1.0 - s), down = v * (1.0 - s * f), up = v * (1.0 - s * (1.0 - f));
    vec3 result = sector == 0 ? vec3(v, up, low) : sector == 1 ? vec3(down, v, low) :
        sector == 2 ? vec3(low, v, up) : sector == 3 ? vec3(low, down, v) :
        sector == 4 ? vec3(up, low, v) : vec3(v, low, down);
    return floor(result * 255.0);
}

// The previous visit is sufficient. Main saturates on the second
// black write, detail alternates. Only the opacity setter tests blending.
bool visitBlack(vec3 rgb, uint flags, inout bool previous) {
    bool black = rgb.r == 0.0 && rgb.g == 0.0 && rgb.b == 0.0;
    bool hide = black && previous;
    previous = black && (!hide || ((flags & 1024u) == 0u));
    return hide;
}

vec3 tint(vec3 rgb, vec4 value, float progress, uint flags, uint spriteFlags) {
    if (((spriteFlags & 16u) != 0u) || ((flags & ((spriteFlags & 16384u) != 0u ? 128u : 256u)) != 0u)) return rgb;
    if ((flags & 512u) != 0u) return tintHsv(rgb, value.xyz, progress, flags);
    float strength = saturate(progress * value.w + (1.0 - value.w));
    return floor((rgb - value.xyz) * strength + value.xyz);
}

vec4 varied(vec4 value, uint flags, vec4 variance, uint seed) {
    uint kind = flags & 7u;
    if (kind == 0u && ((flags & 8u) != 0u)) {
        value.z += variance.z * varianceTable[seed + 10u];
        if (variance.w != 0.0) {
            float angle = (value.x + variance.w * varianceTable[seed + 11u] - 90.0) * .01745329238474369;
            value.xy = vec2(cos(angle), sin(angle));
        }
    } else if (kind == 0u) value.xy += variance.zw * vec2(varianceTable[seed + 8u], varianceTable[seed + 9u]);
    else if (kind == 1u) value.x += variance.z * varianceTable[seed + 18u];
    else if (kind == 2u) value.xy += variance.zw * vec2(varianceTable[seed + 12u], varianceTable[seed + 13u]);
    return value;
}

vec2 displacement(vec4 value, uint flags, float weight, float side) {
    return ((flags & 8u) != 0u) ? value.xy * (weight * value.z) : (value.xy * side) * weight;
}

vec2 transformed(vec4 axes, vec2 point) {
    return axes.xy * point.x + axes.zw * point.y;
}

// Each group reserves one contiguous slice. Lane order is deterministic
// within a tile. The stitch pass restores order between tiles.
// GD indexes sections using its double position and a float reciprocal.
// Recover the low product when rounding would cross an integer boundary.
// ES 3.1 has no core fma. Recover the product residual from split factors.
float productError(float a, float b, float product) {
    float ah = uintBitsToFloat(floatBitsToUint(a) & 0xfffff000u);
    float bh = uintBitsToFloat(floatBitsToUint(b) & 0xfffff000u);
    float al = a - ah, bl = b - bh;
    return (((ah * bh - product) + ah * bl) + al * bh) + al * bl;
}

float sectionIndex(vec2 positionPair, float factor) {
    float high = positionPair.x * factor;
    float cell = floor(high);
    if (cell == high && productError(positionPair.x, factor, high) + positionPair.y * factor < 0.0)
        cell -= 1.0;
    return max(0.0, cell);
}

bool inSections(vec4 positionPair, vec2 factor, vec4 bounds) {
    vec2 cell;
    cell.x = sectionIndex(positionPair.xy, factor.x);
    cell.y = sectionIndex(positionPair.zw, factor.y);
    return all(greaterThanEqual(cell, bounds.xy)) && all(lessThanEqual(cell, bounds.zw));
}

void main() {
    uint tile = gl_WorkGroupID.x;
    uint lane = gl_LocalInvocationIndex;
    uint i = tile * 128u + lane;
    bool visible = false;
    vec2 center = vec2(0.0);
    float scale = 1.0;
    vec4 affine = vec4(0.0);
    vec2 translation = vec2(0.0);
    uint rgbaWord = 0u;
    if (i < u_count.x) {
        GpuSprite s = sprites[i];
        if ((s.flags & 4096u) != 0u) {
            uint index = s.comboIndex < u_mode.w ? poseIndices[s.comboIndex] : 0u;
            if (index != 0u && index <= u_firstGroup.y) {
                LivePose pose = poses[index - 1u];
                visible = pose.visible != 0u;
                affine = pose.affine;
                translation = pose.translation;
                rgbaWord = pose.rgba;
            }
        } else if (s.comboIndex < u_count.w && s.colorChannel < u_count.z) {
            uint seed = min(s.flags >> 21u, 1981u);
            MobileCombo combo = combos[s.comboIndex];
            vec4 moved = moveCenter(s.liveCenter, combo.delta);
            center = position(moved);
            vec2 factors = vec2(1.0);
            float rotation = 0.0;
            uint areaEnd = min(combo.areaEnd, u_mode.y);
            uint visual = combo.areaBegin;
            for (; visual + 4u < areaEnd; visual += 5u) {
                vec4 shape = effects[visual + 2u];
                uint flags = uint(shape.w);
                uint kind = flags & 7u;
                if (kind >= 3u) break;
                // Previously active objects are also visited outside the
                // current dispatch's section window.
                if ((s.blendAndOpacity & ~3u) != u_mode.x &&
                    !inSections(moved, u_firstChunk.xy, effects[visual + 4u])) continue;
                vec4 variance = effects[visual + 3u];
                vec4 value = varied(effects[visual + 1u], flags, variance, seed);
                float p = areaProgress(center, effects[visual], shape, variance, value.w, seed);
                if (p >= 1.0) continue;
                float weight = 1.0 - eased(p, shape.z, u_firstGroup.x);
                if (kind == 0u) {
                    vec2 delta = displacement(value, flags, weight, 1.0);
                    moved = moveCenter(moved, vec4(delta.x, 0.0, delta.y, 0.0));
                    center = position(moved);
                } else if (kind == 1u) rotation += weight * value.x;
                else if (value.x != 0.0 || value.y != 0.0)
                    factors *= (value.xy - 1.0) * weight + 1.0;
            }
            vec2 world = center;
            bool held = s.cachedColor != 0u && (s.cachedColor & ~3u) == u_mode.x;
            bool right = held ? (s.cachedColor & 1u) != 0u : center.x > u_firstChunk.z;
            uint route = right ? uint(s.latchedEnterMode) : s.beforeAreaColor;
            vec4 list = route != 0u && route <= u_mode.y ? effects[route - 1u] : vec4(0.0);
            int selected = int(list.z);
            int mode = held ? int(s.cachedAngle) : selected;

            // The next activation test sees the last displayed Custom
            // rotation. Before the first visit it sees the authored axes.
            vec2 size = s.stockTextureSize;
            float boundsRotation = rotation != 0.0 ? rotation :
                (held && selected == -15 ? s.positionOffset.y : 0.0);
            if (boundsRotation != 0.0) {
                float initial = abs(s.liveAngle);
                if (initial == 90.0 || initial == 270.0) size = size.yx;
                float angle = abs(s.liveAngle + boundsRotation);
                if (angle == 90.0 || angle == 270.0) size = size.yx;
                else if (angle != 0.0 && angle != 180.0)
                    size = vec2(sqrt(size.x * size.x + size.y * size.y));
            }
            size *= abs(factors);
            vec2 minimum = position(moveCenter(moved, vec4(-0.5 * size.x, 0.0, -0.5 * size.y, 0.0)));
            visible = combo.enabled != 0u && inSections(moved, u_firstChunk.xy, u_start) &&
                (((s.flags & 128u) != 0u) || (all(lessThanEqual(minimum, u_viewRect.zw)) && all(greaterThanEqual(minimum + size, u_viewRect.xy))));
            if (!visible && ((s.blendAndOpacity & ~3u) != 0u)) s.blendAndOpacity &= 1u;
            uint latch = 0u;
            if (visible) {
                vec4 color = palette[s.colorChannel];
                vec3 bytes = round(saturate(color.rgb) * 255.0);
                bool ignoreFade = ((s.flags & 8u) != 0u) || selected == -14 ||
                    ((selected == 0 || selected == -2) && (mode == 0 || mode == -2) && ((s.flags & 4u) != 0u));
                float fade = ignoreFade ? 1.0 : edgeProgress(center.x, right, s.positionOffset.x, u_cameraEdges);
                if (selected == -15) {
                    fade = 1.0;
                    float side = right ? -1.0 : 1.0;
                    float edge = right ? u_chunkOffset.w : u_cameraEdges.x;
                    for (uint k = uint(list.x); k + 3u < min(uint(list.y), u_mode.y); k += 4u) {
                        vec4 range = effects[k];
                        vec4 variance = effects[k+3u];
                        range.z += variance.x * varianceTable[seed + 0u];
                        float p = progressAt((world.x - (edge + range.x) + variance.y * varianceTable[seed + 1u]) * side, range);
                        if (p >= 1.0) continue;
                        latch = u_mode.x | uint(right);
                        vec4 value = effects[k+1u], shape = effects[k+2u];
                        uint flags = uint(shape.w);
                        uint kind = flags & 7u;
                        if (kind == 4u) {
                            bytes = tint(bytes, value, p, flags, s.flags);
                            continue;
                        }
                        value = varied(value, flags, variance, seed);
                        p = eased(p, shape.z, u_firstGroup.x);
                        float weight = 1.0 - p;
                        if (kind == 0u) center += displacement(value, flags, weight, side);
                        else if (kind == 1u && value.x != 0.0) {
                            if (rotation == 0.0) rotation = 1.0;
                            rotation += weight * value.x;
                        } else if (kind == 2u && (value.x != 0.0 || value.y != 0.0))
                            factors *= (value.xy - 1.0) * weight + 1.0;
                        else if (kind == 3u && ((s.flags & 8u) == 0u)) fade *= p;
                    }
                } else if (s.latchedEnterMode != 0 || s.beforeAreaColor != 0u) {
                    float progress = edgeProgress(center.x, right, 0.0, u_cameraEdges);
                    if (progress < 1.0) {
                        if (selected == -14) mode = selected;
                        // A Move, camera jump or reset can put a sprite in
                        // a Random interval outside its authored section.
                        // Reject this frame through the overflow guard.
                        if (mode == -11)
                            atomicExchange(used, u_count.y + 1u);
                        bool upper = held ? (s.cachedColor & 2u) != 0u : center.y > u_cameraEdges.z;
                        if (progress > 0.0) {
                            latch = u_mode.x | uint(right) | (uint(upper) << 1u);
                            s.cachedAngle = float(mode);
                        }
                        float inverse = 1.0 - progress;
                        if (mode == -3) scale = progress;
                        else if (mode == -4) scale = inverse * 0.75 + 1.0;
                        else center += classicOffset(mode, upper, inverse);
                    } else if (selected == -14 && held) latch = s.cachedColor;
                }
                if (selected == -15) {
                    s.positionOffset.y = rotation;
                    s.cachedAngle = -15.0;
                }
                // GD mirrors the layer at the endpoints. Only the transition
                // displaces a sprite. Keep world activation and edge selection
                // independent of the temporary display pose.
                if (u_chunkOffset.x != 0.0) {
                    float x = center.x - u_chunkOffset.y;
                    center.x += (u_chunkOffset.z - (x + x)) * u_chunkOffset.x;
                }
                vec2 offset = s.startCenter * scale;
                bool unit = scale == 1.0;
                vec2 child = s.childCross * scale;
                vec2 secondChild = s.boundsFactorOrAngles * scale;
                if ((s.flags & 8192u) != 0u) {
                    factors *= scale;
                    scale = 1.0;
                    float angle = s.liveAngle + rotation;
                    vec4 axes = vec4(s.stockUnrotatedSize, s.cachedScale);
                    if (rotation != 0.0) {
                        float radians = -angle * 0.01745329238474369;
                        float sn = sin(radians), cs = cos(radians);
                        axes = vec4(cs, sn, -sn, cs);
                        axes.xy *= s.scale.x;
                        axes.zw *= s.scale.y;
                    }
                    // screenFlipObject latches each axis separately. Action
                    // zero leaves the previous visit intact. The endpoint
                    // clears both, even if the object skipped a transition.
                    uint flips = (s.flags >> 16u) & 7u;
                    if (u_mode.z == 2u) flips = 0u;
                    else if (u_mode.z != 0u) {
                        uint axis = abs(angle) == 90.0 || abs(angle) == 270.0 ? 2u : 1u;
                        if (u_mode.z == 1u) flips |= axis;
                        else flips &= ~axis;
                        if (int(abs(angle)) % 90 != 0) {
                            if (u_mode.z == 1u || u_mode.z == 4u) flips |= 4u;
                            else flips &= ~4u;
                        }
                    }
                    s.flags = (s.flags & ~(7u << 16u)) | (flips << 16u);
                    // A diagonal mirror visit replaces independent Y
                    // rotation with X. Keep that column after the flip
                    // until the next checkpoint epoch.
                    bool aligned = false;
                    if ((s.flags & 32u) != 0u) {
                        if ((flips & 4u) != 0u) s.radius = -float(u_mode.x);
                        aligned = s.radius == -float(u_mode.x);
                        if (aligned) axes.xy = s.scale;
                    }
                    if ((flips & 1u) != 0u) factors.x = -factors.x;
                    if ((flips & 2u) != 0u) factors.y = -factors.y;
                    if ((flips & 4u) != 0u) axes.yz = -axes.yz;
                    unit = rotation == 0.0 && factors.x == 1.0 && factors.y == 1.0 && flips == 0u;
                    axes.xy *= factors.x;
                    axes.zw *= factors.y;
                    if (!unit || aligned) offset = -transformed(axes, s.rotationOffset);
                    child = transformed(axes, s.childCross);
                    if ((s.flags & 32768u) != 0u) secondChild = transformed(axes, s.boundsFactorOrAngles);
                    affine.xy = transformed(axes, s.childTransform.xy);
                    affine.zw = transformed(axes, s.childTransform.zw);
                }
                bool reusable = ((s.blendAndOpacity & 1u) != 0u) && unit;
                translation = reusable ? s.cachedTranslation + (center - s.cachedPosition) : center + offset;
                s.cachedTranslation = translation;
                s.cachedPosition = center;
                s.blendAndOpacity = u_mode.x | uint(unit);
                translation += child;
                if ((s.flags & 32768u) != 0u) translation += secondChild;

                // GD sets opacity before Area Tint. Later color visits
                // affect the next frame, even on the inactive sheet.
                bool lastBlack = (s.flags & 2048u) != 0u;
                bool hideBlack = ((s.flags & 512u) != 0u) &&
                    visitBlack(((s.flags & 2u) != 0u) ? vec3(0.0, 0.0, 0.0) : bytes, s.flags, lastBlack);
                float inputAlpha = floor(255.0 * fade);
                float best = 2.0, opacity = 1.0;
                for (uint k = visual; k + 4u < areaEnd; k += 5u) {
                    vec4 value = effects[k+1u], shape = effects[k+2u];
                    uint flags = uint(shape.w);
                    vec4 variance = effects[k+3u];
                    float p = areaProgress(world, effects[k], shape, variance,
                                           (flags & 7u) == 4u ? variance.z : value.w, seed);
                    if ((flags & 7u) == 3u) {
                        if (p < best) {
                            best = p;
                            opacity = p * value.y + value.x;
                        }
                    } else if (p < 1.0 && ((s.flags & 16u) == 0u) &&
                               ((flags & ((s.flags & 16384u) != 0u ? 128u : 256u)) == 0u)) {
                        bytes = tint(bytes, value, p, flags, s.flags);
                        if ((s.flags & 512u) != 0u) visitBlack(bytes, s.flags, lastBlack);
                    }
                }
                float intrinsic = floor(floor(inputAlpha * opacity) * s.intrinsicOpacity);

                float objectAlpha = floor(intrinsic * (color.a * combo.opacity));
                uint alpha = uint(clamp(floor(objectAlpha * s.baseOpacity), 0.0, 255.0));
                uvec3 rgb = uvec3(bytes);
                if ((s.flags & 2u) != 0u) rgb = uvec3(0u);
                if ((s.flags & 16u) != 0u) {
                    uint rgba = s.baseColorAndVariance;
                    rgb = uvec3(rgba, rgba >> 8u, rgba >> 16u) & 255u;
                    alpha = rgba >> 24u;
                }
                if ((s.flags & 512u) != 0u) {
                    if (hideBlack && blends[s.colorChannel] != 0u) alpha = 0u;
                    if (lastBlack) s.flags |= 2048u;
                    else s.flags &= ~2048u;
                }
                if ((s.flags & 1u) != 0u) rgb = (rgb * alpha) / 255u;
                rgbaWord = rgb.r | (rgb.g << 8u) | (rgb.b << 16u) | (alpha << 24u);
                visible = alpha != 0u && scale != 0.0 && factors.x != 0.0 && factors.y != 0.0;
            }
            sprites[i].flags = s.flags;
            sprites[i].cachedColor = latch;
            sprites[i].cachedAngle = s.cachedAngle;
            sprites[i].positionOffset.y = s.positionOffset.y;
            sprites[i].radius = s.radius;
            sprites[i].cachedTranslation = s.cachedTranslation;
            sprites[i].cachedPosition = s.cachedPosition;
            sprites[i].blendAndOpacity = s.blendAndOpacity;
        }
        if ((s.flags & (1u << 19u)) != 0u)
            visible = visible && s.colorChannel < u_count.z && blends[s.colorChannel] == ((s.flags >> 20u) & 1u);
    }
    // Padded and culled lanes participate in every scan barrier.
    prefix[lane] = uint(visible);
    barrier();
    for (uint step = 1u; step < 128u; step <<= 1) {
        uint n = lane >= step ? prefix[lane - step] : 0u;
        barrier();
        prefix[lane] += n;
        barrier();
    }
    if (lane == 0u) {
        uint n = prefix[127];
        base = n != 0u ? atomicAdd(used, n) : 0u;
        commands[tile] = DrawCmd(n * 6u, 1u, 0u, int(base * 4u), 0u);
    }
    barrier();
    if (!visible || base + prefix[127] > u_count.y) return;
    uint dst = base + prefix[lane] - 1u;
    ids[dst] = i;
    GpuSprite s = sprites[i];
    for (uint j = 0u; j < 4u; ++j) {
        vec2 local = s.localP[j];
        if ((s.flags & (4096u | 8192u)) != 0u) local = affine.xy * local.x + affine.zw * local.y;
        vec2 p = translation + local * scale;
        vertices[dst * 4u + j] = GpuVertex(p.x, p.y, s.startAngle, rgbaWord, s.uv[j]);
    }
}
)glsl";

inline constexpr char stitch_commands[] = R"glsl(#version 310 es
precision highp float;
precision highp int;
layout(local_size_x = 128, local_size_y = 1, local_size_z = 1) in;

uniform uvec4 u_count;
uniform vec4 u_chunkOffset;
uniform vec4 u_firstChunk;
uniform uvec4 u_mode;
uniform vec4 u_start;
uniform uvec4 u_firstGroup;
uniform vec4 u_cameraEdges;
uniform vec4 u_viewRect;

struct GpuVertex { float x, y, z; uint rgba; vec2 uv; };
struct DrawCmd { uint count, instanceCount, firstIndex; int baseVertex; uint baseInstance; };

layout(std430, binding = 0) readonly buffer BScratch { GpuVertex scratch[]; };
layout(std430, binding = 1) writeonly buffer BVertices { GpuVertex vertices[]; };
layout(std430, binding = 2) readonly buffer BCommands { DrawCmd commands[]; };
layout(std430, binding = 5) readonly buffer BUsed { uint used; };
layout(std430, binding = 6) readonly buffer BSourceids { uint sourceIds[]; };
layout(std430, binding = 7) writeonly buffer BIds { uint ids[]; };
layout(std430, binding = 8) writeonly buffer BStitched { DrawCmd stitched[]; };

shared uint prefix[128];

void main() {
    uint tile = gl_WorkGroupID.x;
    uint lane = gl_LocalInvocationIndex;
    uint total = used;
    if (tile == 0u && lane == 0u)
        stitched[0] = DrawCmd(total * 6u, uint(total <= u_count.y), 0u, 0, 0u);
    if (total > u_count.y) return;
    DrawCmd cmd = commands[tile];
    if (cmd.count == 0u) return;
    uint sum = 0u;
    for (uint j = lane; j < tile; j += 128u) sum += commands[j].count / 6u;
    prefix[lane] = sum;
    barrier();
    for (uint step = 64u; step != 0u; step >>= 1) {
        if (lane < step) prefix[lane] += prefix[lane + step];
        barrier();
    }
    if (lane >= cmd.count / 6u || cmd.baseVertex < 0) return;
    uint src = uint(cmd.baseVertex) / 4u + lane, dst = prefix[0] + lane;
    if (src >= total || dst >= total) return;
    ids[dst] = sourceIds[src];
    for (uint j = 0u; j < 4u; ++j) vertices[dst * 4u + j] = scratch[src * 4u + j];
}
)glsl";
}
