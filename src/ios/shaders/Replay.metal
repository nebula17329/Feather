#include <metal_stdlib>
using namespace metal;

struct Constants {
    uint4 count;
    float4 mirror, section;
    uint4 mode;
    float4 cells;
    uint4 firstGroup;
    float4 cameraEdges, viewRect;
};

inline float2 pairAdd(float2 a, float2 b) {
    float sum = a.x + b.x;
    float bp = sum - a.x;
    float err = ((a.x - (sum - bp)) + (b.x - bp)) + (a.y + b.y);
    float hi = sum + err;
    return float2(hi, (sum - hi) + err);
}
inline float4 moveCenter(float4 a, float4 b) {
    return float4(pairAdd(a.xy, b.xy), pairAdd(a.zw, b.zw));
}
inline float2 position(float4 p) { return p.xz + p.yw; }

struct GpuSprite {
    float2 localP[4], uv[4];
    float2 startCenter;
    uint comboIndex, flags, colorChannel;
    float baseOpacity;
    uint baseColorAndVariance;
    float radius;
    float4 liveCenter;
    float2 positionOffset;
    float startAngle, liveAngle;
    float2 scale, stockUnrotatedSize;
    float4 childTransform;
    float2 cachedPosition, cachedTranslation;
    float cachedAngle, intrinsicOpacity;
    float2 stockTextureSize, boundsFactorOrAngles, cachedScale, rotationOffset, childCross;
    uint cachedColor;
    int latchedEnterMode;
    uint blendAndOpacity, beforeAreaColor;
};
struct ResetSeed {
    float4 center;
    float2 scale, rounded, angles, baseAngles, rotationOffset, cachedScale;
    float margin;
    uint color, beforeArea, route;
};
struct TransformStep {
    float4 movement, affine;
    float2 translation, pivot, returnOffset;
    float angle;
    uint operation;
};
struct GpuVertex { float x, y, z; uint rgba; float2 uv; };
struct DrawCmd { uint count, instanceCount, firstIndex; int baseVertex; uint baseInstance; };
struct LivePose { float4 affine; float2 translation; uint rgba, visible; };
static_assert(sizeof(LivePose) == 32, "live pose ABI");
struct MobileCombo { float4 delta; uint enabled; float opacity; uint areaBegin, areaEnd; };
static_assert(sizeof(MobileCombo) == 32, "group ABI");
static_assert(sizeof(Constants) == 128, "constant ABI");
static_assert(sizeof(GpuSprite) == 240, "sprite ABI");
static_assert(sizeof(ResetSeed) == 80, "seed ABI");
static_assert(sizeof(TransformStep) == 64, "journal ABI");
static_assert(sizeof(GpuVertex) == 24, "Cocos vertex ABI");
static_assert(sizeof(DrawCmd) == 20, "command ABI");

inline float edgeProgress(float x, bool right, float margin, float4 camera) {
    float distance = right ? camera.y - (x - margin) : (x + margin) - camera.x;
    return saturate(distance / 70.f);
}

inline float2 classicOffset(int mode, bool upper, float inverse) {
    float amount = inverse * 100.f;
    switch (mode) {
        case -6: return float2(0.f, -amount);
        case -5: return float2(0.f, amount);
        case -7: return float2(-amount, 0.f);
        case -8: return float2(amount, 0.f);
        case -9: return amount * float2(0.70710677f, upper ? 0.70710677f : -0.70710677f);
        case -10: return amount * (upper ? float2(-0.70710683f, 0.70710671f) : float2(-0.70710677f, -0.70710677f));
        case -12: return amount * float2(-4.371139e-8f, upper ? 1.f : -1.f);
        case -13: return amount * (upper ? float2(1.1924881e-8f, -1.f) : float2(-4.371139e-8f, 1.f));
        default: return float2(0.f);
    }
}

inline float progressAt(float distance, float4 range) {
    float fraction = distance / float(int(range.z));
    return saturate((fraction - range.w) / (1.f - range.w));
}

inline float areaProgress(float2 center, float4 range, float4 shape, float4 variance,
                          float yVariance, device const float* seed) {
    uint flags = uint(shape.w);
    range.z += variance.x * seed[0];
    float offset = variance.y * seed[1];
    float2 origin = range.xy + float2(offset, yVariance * seed[2]);
    float2 delta = center - origin;
    uint axis = (flags >> 4u) & 3u;
    float d = (axis == 2u ? center.y - range.y : center.x - range.x) + offset;
    float distance = axis ? d * (d < 0.f ? shape.x : shape.y) : sqrt(delta.x * delta.x + delta.y * delta.y);
    float p = progressAt(distance, range);
    return flags & 64u ? 1.f - p : p;
}

inline float eased(float p, float offset, device const float* samples, uint count) {
    if (offset == -2.f) return sqrt(p);
    if (offset < 0.f || p >= 1.f) return p;
    uint step = uint(p * 100.f);
    uint i = uint(offset) + step;
    if (i + 1u >= count) return p;
    float base = samples[i];
    return ((p - float(step) * .01f) * (samples[i+1u] - base)) * 100.f + base;
}

inline float3 tintHsv(float3 bytes, float3 hsv, float progress, uint flags) {
    float weight = 1.f - progress;
    float3 adj = hsv * weight;
    bool addS = (flags & 1024u) != 0u, addV = (flags & 2048u) != 0u;
    if (!addS) adj.y += 1.f - weight;
    if (!addV) adj.z += 1.f - weight;
    if (!addS && !addV && adj.x == 0.f && adj.y == 1.f && adj.z == 1.f) return bytes;
    float3 rgb = bytes * (1.f / 255.f);
    float high = max(max(rgb.r, rgb.g), rgb.b);
    float delta = high - min(min(rgb.r, rgb.g), rgb.b);
    float sat = high > 0.f ? delta / high : 0.f;
    float hue = high > 0.f ? 0.f : -1.f;
    if (delta != 0.f) {
        hue = high == rgb.r ? (rgb.g - rgb.b) / delta :
              high == rgb.g ? (rgb.b - rgb.r) / delta + 2.f : (rgb.r - rgb.g) / delta + 4.f;
        hue *= 60.f;
        if (hue < 0.f) hue += 360.f;
    }
    if (adj.x != 0.f) {
        hue += adj.x;
        if (hue < 0.f) hue += 360.f;
        else if (hue > 360.f) hue = float(int(hue) % 360);
    }
    float s = clamp(addS ? sat + adj.y : sat * adj.y, .0001f, 1.f);
    float v = clamp(addV ? high + adj.z : high * adj.z, .0001f, 1.f);
    float pos = (hue >= 360.f ? 0.f : hue) * .01666666753590107f;
    int sector = int(pos);
    float f = pos - float(sector);
    float low = v * (1.f - s), down = v * (1.f - s * f), up = v * (1.f - s * (1.f - f));
    float3 result = sector == 0 ? float3(v, up, low) : sector == 1 ? float3(down, v, low) :
        sector == 2 ? float3(low, v, up) : sector == 3 ? float3(low, down, v) :
        sector == 4 ? float3(up, low, v) : float3(v, low, down);
    return floor(result * 255.f);
}

inline bool visitBlack(float3 rgb, uint flags, thread bool& previous) {
    bool black = rgb.r == 0.f && rgb.g == 0.f && rgb.b == 0.f;
    bool hide = black && previous;
    previous = black && (!hide || !(flags & 1024u));
    return hide;
}

inline float3 tint(float3 rgb, float4 value, float progress, uint flags, uint spriteFlags) {
    if ((spriteFlags & 16u) || (flags & ((spriteFlags & 16384u) ? 128u : 256u))) return rgb;
    if (flags & 512u) return tintHsv(rgb, value.xyz, progress, flags);
    float strength = saturate(progress * value.w + (1.f - value.w));
    return floor((rgb - value.xyz) * strength + value.xyz);
}

inline float4 varied(float4 value, uint flags, float4 variance, device const float* seed) {
    uint kind = flags & 7u;
    if (kind == 0u && (flags & 8u)) {
        value.z += variance.z * seed[10];
        if (variance.w != 0.f) {
            float angle = (value.x + variance.w * seed[11] - 90.f) * .01745329238474369f;
            value.xy = float2(cos(angle), sin(angle));
        }
    } else if (kind == 0u) value.xy += variance.zw * float2(seed[8], seed[9]);
    else if (kind == 1u) value.x += variance.z * seed[18];
    else if (kind == 2u) value.xy += variance.zw * float2(seed[12], seed[13]);
    return value;
}

inline float2 displacement(float4 value, uint flags, float weight, float side) {
    return (flags & 8u) ? value.xy * (weight * value.z) : (value.xy * side) * weight;
}

inline float2 transformed(float4 axes, float2 point) {
    return axes.xy * point.x + axes.zw * point.y;
}

inline float sectionIndex(float2 positionPair, float factor) {
    float high = positionPair.x * factor;
    float cell = floor(high);
    if (cell == high && fma(positionPair.x, factor, -high) + positionPair.y * factor < 0.f)
        cell -= 1.f;
    return max(0.f, cell);
}

inline bool inSections(float4 positionPair, float2 factor, float4 bounds) {
    float2 cell;
    cell.x = sectionIndex(positionPair.xy, factor.x);
    cell.y = sectionIndex(positionPair.zw, factor.y);
    return all(cell >= bounds.xy) && all(cell <= bounds.zw);
}

kernel void quad_main(device GpuSprite* sprites [[buffer(0)]],
                      device GpuVertex* vertices [[buffer(1)]],
                      device DrawCmd* commands [[buffer(2)]],
                      device const float4* palette [[buffer(3)]],
                      device const MobileCombo* combos [[buffer(4)]],
                      device atomic_uint* used [[buffer(5)]],
                      device uint* ids [[buffer(6)]],
                      device const LivePose* poses [[buffer(7)]],
                      device const float4* effects [[buffer(9)]],
                      device const float* samples [[buffer(10)]],
                      device const float* varianceTable [[buffer(11)]],
                      device const uint* blends [[buffer(12)]],
                      device const uint* poseIndices [[buffer(13)]],
                      constant Constants& u [[buffer(16)]],
                      uint tile [[threadgroup_position_in_grid]],
                      uint lane [[thread_index_in_threadgroup]]) {
    threadgroup uint scan[128];
    threadgroup uint base;
    uint i = tile * 128u + lane;
    bool visible = false;
    float2 center(0.f);
    float scale = 1.f;
    float4 affine(0.f);
    float2 translation(0.f);
    uint packed = 0;
    if (i < u.count.x) {
        device GpuSprite& s = sprites[i];
        if (s.flags & 4096u) {
            uint index = s.comboIndex < u.mode.w ? poseIndices[s.comboIndex] : 0u;
            if (index && index <= u.firstGroup.y) {
                LivePose pose = poses[index - 1u];
                visible = pose.visible != 0u;
                affine = pose.affine;
                translation = pose.translation;
                packed = pose.rgba;
            }
        } else if (s.comboIndex < u.count.w && s.colorChannel < u.count.z) {
            device const float* seed = varianceTable + min(s.flags >> 21u, 1981u);
            MobileCombo combo = combos[s.comboIndex];
            float4 moved = moveCenter(s.liveCenter, combo.delta);
            center = position(moved);
            float2 factors(1.f);
            float rotation = 0.f;
            uint areaEnd = min(combo.areaEnd, u.mode.y);
            uint visual = combo.areaBegin;
            for (; visual + 4u < areaEnd; visual += 5u) {
                float4 shape = effects[visual + 2u];
                uint flags = uint(shape.w);
                uint kind = flags & 7u;
                if (kind >= 3u) break;

                if ((s.blendAndOpacity & ~3u) != u.mode.x &&
                    !inSections(moved, u.section.xy, effects[visual + 4u])) continue;
                float4 variance = effects[visual + 3u];
                float4 value = varied(effects[visual + 1u], flags, variance, seed);
                float p = areaProgress(center, effects[visual], shape, variance, value.w, seed);
                if (p >= 1.f) continue;
                float weight = 1.f - eased(p, shape.z, samples, u.firstGroup.x);
                if (kind == 0u) {
                    float2 delta = displacement(value, flags, weight, 1.f);
                    moved = moveCenter(moved, float4(delta.x, 0.f, delta.y, 0.f));
                    center = position(moved);
                } else if (kind == 1u) rotation += weight * value.x;
                else if (value.x != 0.f || value.y != 0.f)
                    factors *= (value.xy - 1.f) * weight + 1.f;
            }
            float2 world = center;
            bool held = s.cachedColor != 0u && (s.cachedColor & ~3u) == u.mode.x;
            bool right = held ? (s.cachedColor & 1u) != 0u : center.x > u.section.z;
            uint route = right ? uint(s.latchedEnterMode) : s.beforeAreaColor;
            float4 list = route && route <= u.mode.y ? effects[route - 1u] : float4(0.f);
            int selected = int(list.z);
            int mode = held ? int(s.cachedAngle) : selected;

            float2 size = s.stockTextureSize;
            float boundsRotation = rotation != 0.f ? rotation :
                (held && selected == -15 ? s.positionOffset.y : 0.f);
            if (boundsRotation != 0.f) {
                float initial = abs(s.liveAngle);
                if (initial == 90.f || initial == 270.f) size = size.yx;
                float angle = abs(s.liveAngle + boundsRotation);
                if (angle == 90.f || angle == 270.f) size = size.yx;
                else if (angle != 0.f && angle != 180.f)
                    size = float2(sqrt(size.x * size.x + size.y * size.y));
            }
            size *= abs(factors);
            float2 minimum = position(moveCenter(moved, float4(-0.5f * size.x, 0.f, -0.5f * size.y, 0.f)));
            visible = combo.enabled && inSections(moved, u.section.xy, u.cells) &&
                ((s.flags & 128u) || (all(minimum <= u.viewRect.zw) && all(minimum + size >= u.viewRect.xy)));
            if (!visible && (s.blendAndOpacity & ~3u)) s.blendAndOpacity &= 1u;
            uint latch = 0u;
            if (visible) {
                float4 color = palette[s.colorChannel];
                float3 bytes = round(saturate(color.rgb) * 255.f);
                bool ignoreFade = (s.flags & 8u) || selected == -14 ||
                    ((selected == 0 || selected == -2) && (mode == 0 || mode == -2) && (s.flags & 4u));
                float fade = ignoreFade ? 1.f : edgeProgress(center.x, right, s.positionOffset.x, u.cameraEdges);
                if (selected == -15) {
                    fade = 1.f;
                    float side = right ? -1.f : 1.f;
                    float edge = right ? u.mirror.w : u.cameraEdges.x;
                    for (uint k = uint(list.x); k + 3u < min(uint(list.y), u.mode.y); k += 4u) {
                        float4 range = effects[k];
                        float4 variance = effects[k+3u];
                        range.z += variance.x * seed[0];
                        float p = progressAt((world.x - (edge + range.x) + variance.y * seed[1]) * side, range);
                        if (p >= 1.f) continue;
                        latch = u.mode.x | uint(right);
                        float4 value = effects[k+1u], shape = effects[k+2u];
                        uint flags = uint(shape.w);
                        uint kind = flags & 7u;
                        if (kind == 4u) {
                            bytes = tint(bytes, value, p, flags, s.flags);
                            continue;
                        }
                        value = varied(value, flags, variance, seed);
                        p = eased(p, shape.z, samples, u.firstGroup.x);
                        float weight = 1.f - p;
                        if (kind == 0u) center += displacement(value, flags, weight, side);
                        else if (kind == 1u && value.x != 0.f) {
                            if (rotation == 0.f) rotation = 1.f;
                            rotation += weight * value.x;
                        } else if (kind == 2u && (value.x != 0.f || value.y != 0.f))
                            factors *= (value.xy - 1.f) * weight + 1.f;
                        else if (kind == 3u && !(s.flags & 8u)) fade *= p;
                    }
                } else if (s.latchedEnterMode || s.beforeAreaColor) {
                    float progress = edgeProgress(center.x, right, 0.f, u.cameraEdges);
                    if (progress < 1.f) {
                        if (selected == -14) mode = selected;

                        if (mode == -11)
                            atomic_store_explicit(used, u.count.y + 1u, memory_order_relaxed);
                        bool upper = held ? (s.cachedColor & 2u) != 0u : center.y > u.cameraEdges.z;
                        if (progress > 0.f) {
                            latch = u.mode.x | uint(right) | (uint(upper) << 1u);
                            s.cachedAngle = float(mode);
                        }
                        float inverse = 1.f - progress;
                        if (mode == -3) scale = progress;
                        else if (mode == -4) scale = inverse * 0.75f + 1.f;
                        else center += classicOffset(mode, upper, inverse);
                    } else if (selected == -14 && held) latch = s.cachedColor;
                }
                if (selected == -15) {
                    s.positionOffset.y = rotation;
                    s.cachedAngle = -15.f;
                }

                if (u.mirror.x != 0.f) {
                    float x = center.x - u.mirror.y;
                    center.x += (u.mirror.z - (x + x)) * u.mirror.x;
                }
                float2 offset = s.startCenter * scale;
                bool unit = scale == 1.f;
                float2 child = s.childCross * scale;
                float2 secondChild = s.boundsFactorOrAngles * scale;
                if (s.flags & 8192u) {
                    factors *= scale;
                    scale = 1.f;
                    float angle = s.liveAngle + rotation;
                    float4 axes = float4(s.stockUnrotatedSize, s.cachedScale);
                    if (rotation != 0.f) {
                        float radians = -angle * 0.01745329238474369f;
                        float sn = sin(radians), cs = cos(radians);
                        axes = float4(cs, sn, -sn, cs);
                        axes.xy *= s.scale.x;
                        axes.zw *= s.scale.y;
                    }

                    uint flips = (s.flags >> 16u) & 7u;
                    if (u.mode.z == 2u) flips = 0u;
                    else if (u.mode.z != 0u) {
                        uint axis = abs(angle) == 90.f || abs(angle) == 270.f ? 2u : 1u;
                        if (u.mode.z == 1u) flips |= axis;
                        else flips &= ~axis;
                        if (int(abs(angle)) % 90 != 0) {
                            if (u.mode.z == 1u || u.mode.z == 4u) flips |= 4u;
                            else flips &= ~4u;
                        }
                    }
                    s.flags = (s.flags & ~(7u << 16u)) | (flips << 16u);

                    bool aligned = false;
                    if (s.flags & 32u) {
                        if (flips & 4u) s.radius = -float(u.mode.x);
                        aligned = s.radius == -float(u.mode.x);
                        if (aligned) axes.xy = s.scale;
                    }
                    if (flips & 1u) factors.x = -factors.x;
                    if (flips & 2u) factors.y = -factors.y;
                    if (flips & 4u) axes.yz = -axes.yz;
                    unit = rotation == 0.f && factors.x == 1.f && factors.y == 1.f && flips == 0u;
                    axes.xy *= factors.x;
                    axes.zw *= factors.y;
                    if (!unit || aligned) offset = -transformed(axes, s.rotationOffset);
                    child = transformed(axes, s.childCross);
                    if (s.flags & 32768u) secondChild = transformed(axes, s.boundsFactorOrAngles);
                    affine.xy = transformed(axes, s.childTransform.xy);
                    affine.zw = transformed(axes, s.childTransform.zw);
                }
                bool reusable = (s.blendAndOpacity & 1u) && unit;
                translation = reusable ? s.cachedTranslation + (center - s.cachedPosition) : center + offset;
                s.cachedTranslation = translation;
                s.cachedPosition = center;
                s.blendAndOpacity = u.mode.x | uint(unit);
                translation += child;
                if (s.flags & 32768u) translation += secondChild;

                bool lastBlack = (s.flags & 2048u) != 0u;
                bool hideBlack = (s.flags & 512u) &&
                    visitBlack((s.flags & 2u) ? float3(0.f, 0.f, 0.f) : bytes, s.flags, lastBlack);
                float inputAlpha = floor(255.f * fade);
                float best = 2.f, opacity = 1.f;
                for (uint k = visual; k + 4u < areaEnd; k += 5u) {
                    float4 value = effects[k+1u], shape = effects[k+2u];
                    uint flags = uint(shape.w);
                    float4 variance = effects[k+3u];
                    float p = areaProgress(world, effects[k], shape, variance,
                                           (flags & 7u) == 4u ? variance.z : value.w, seed);
                    if ((flags & 7u) == 3u) {
                        if (p < best) {
                            best = p;
                            opacity = p * value.y + value.x;
                        }
                    } else if (p < 1.f && !(s.flags & 16u) &&
                               !(flags & ((s.flags & 16384u) ? 128u : 256u))) {
                        bytes = tint(bytes, value, p, flags, s.flags);
                        if (s.flags & 512u) visitBlack(bytes, s.flags, lastBlack);
                    }
                }
                float intrinsic = floor(floor(inputAlpha * opacity) * s.intrinsicOpacity);

                float objectAlpha = floor(intrinsic * (color.a * combo.opacity));
                uint alpha = uint(clamp(floor(objectAlpha * s.baseOpacity), 0.f, 255.f));
                uint3 rgb = uint3(bytes);
                if (s.flags & 2u) rgb = uint3(0u);
                if (s.flags & 16u) {
                    uint rgba = s.baseColorAndVariance;
                    rgb = uint3(rgba, rgba >> 8u, rgba >> 16u) & 255u;
                    alpha = rgba >> 24u;
                }
                if (s.flags & 512u) {
                    if (hideBlack && blends[s.colorChannel]) alpha = 0u;
                    if (lastBlack) s.flags |= 2048u;
                    else s.flags &= ~2048u;
                }
                if (s.flags & 1u) rgb = (rgb * alpha) / 255u;
                packed = rgb.r | (rgb.g << 8u) | (rgb.b << 16u) | (alpha << 24u);
                visible = alpha != 0 && scale != 0.f && factors.x != 0.f && factors.y != 0.f;
            }
            if (s.cachedColor != latch) s.cachedColor = latch;
        }
        if (s.flags & (1u << 19u))
            visible = visible && s.colorChannel < u.count.z && blends[s.colorChannel] == ((s.flags >> 20u) & 1u);
    }

    scan[lane] = uint(visible);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint step = 1; step < 128; step <<= 1) {
        uint n = lane >= step ? scan[lane - step] : 0;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        scan[lane] += n;
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (!lane) {
        uint n = scan[127];
        base = n ? atomic_fetch_add_explicit(used, n, memory_order_relaxed) : 0u;
        commands[tile] = DrawCmd{n * 6u, 1u, 0u, int(base * 4u), 0u};
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (!visible || base + scan[127] > u.count.y) return;
    uint dst = base + scan[lane] - 1u;
    ids[dst] = i;
    device const GpuSprite& s = sprites[i];
    for (uint j = 0; j < 4; ++j) {
        float2 local = s.localP[j];
        if (s.flags & (4096u | 8192u)) local = affine.xy * local.x + affine.zw * local.y;
        float2 p = translation + local * scale;
        vertices[dst * 4u + j] = GpuVertex{p.x, p.y, s.startAngle, packed, s.uv[j]};
    }
}

kernel void stitch_commands(device const GpuVertex* input [[buffer(0)]],
                            device GpuVertex* vertices [[buffer(1)]],
                            device const DrawCmd* commands [[buffer(2)]],
                            device atomic_uint* used [[buffer(5)]],
                            device const uint* sourceIds [[buffer(6)]],
                            device uint* ids [[buffer(7)]],
                            device DrawCmd* stitched [[buffer(8)]],
                            constant Constants& u [[buffer(16)]],
                            uint tile [[threadgroup_position_in_grid]],
                            uint lane [[thread_index_in_threadgroup]]) {
    threadgroup uint sums[128];
    uint total = atomic_load_explicit(used, memory_order_relaxed);
    if (!tile && !lane)
        stitched[0] = DrawCmd{total * 6u, uint(total <= u.count.y), 0u, 0, 0u};
    if (total > u.count.y) return;
    DrawCmd cmd = commands[tile];
    if (!cmd.count) return;
    uint sum = 0;
    for (uint j = lane; j < tile; j += 128) sum += commands[j].count / 6u;
    sums[lane] = sum;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint step = 64; step; step >>= 1) {
        if (lane < step) sums[lane] += sums[lane + step];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (lane >= cmd.count / 6u || cmd.baseVertex < 0) return;
    uint src = uint(cmd.baseVertex) / 4u + lane, dst = sums[0] + lane;
    if (src >= total || dst >= total) return;
    ids[dst] = sourceIds[src];
    for (uint j = 0; j < 4; ++j) vertices[dst * 4u + j] = input[src * 4u + j];
}
