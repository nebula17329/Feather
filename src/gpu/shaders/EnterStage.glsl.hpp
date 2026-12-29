

#pragma once

#include <string>

namespace gdopti::gpu::shaders {

inline void appendEnterStage(std::string& source) {
    source += R"GLSL(
#ifdef GDOPTI_ENTER
float enterSample(int index) {
    return b_enter[uint(index) / 4u][uint(index) % 4u];
}

float enterVariation(float amount, uint index) {
    if (amount == 0.0) return 0.0;
    return amount * enterSample(int(b_enter[1].w) + int(index));
}

float easeEnter(float progress, float easing, float rate) {
    if (easing < 0.0) return easeDirect(progress, easing, rate);
    int sampleIndex = int(progress * 100.0);
    int index = int(b_enter[0].w) + int(easing) + sampleIndex;
    precise float base = enterSample(index);
    precise float result = (progress - float(sampleIndex) * 0.01) *
        (enterSample(index + 1) - base) * 100.0 + base;
    return result;
}

#ifdef GDOPTI_CLASSIC_ENTER
void evaluateClassicEnter(inout GpuSprite sp, uint spriteIdx, int selected, bool right, inout vec2 position,
                          inout float opacity, inout vec2 scale, inout bool settled) {
    if (selected != -14 && (sp.flags & enterIgnoreFade) == 0u) {
        if (selected != -2 || (sp.flags & 1u) == 0u ||
            (sp.latchedEnterMode != 0 && sp.latchedEnterMode != -2)) {
            opacity = ordinaryEdgeOpacity(position.x, right, sp.positionOffset.x);
        }
    }
    float progress = ordinaryEdgeOpacity(position.x, right, 0.0);
    int mode = -abs(sp.latchedEnterMode);
    bool upper = sp.latchedEnterMode > 0;
#ifdef GDOPTI_RANDOM_ENTER
    const int randomLatchTag = 65536;
    int randomLatch = sp.latchedEnterMode >= randomLatchTag ? sp.latchedEnterMode : 0;
    if (randomLatch != 0) mode = -11;
#endif
    // The live mode controls opacity. Geometry keeps the mode and direction
    // sampled on entry until the object clears the visibility edge.
    if (progress == 1.0) {
        // No-Fade restores position but keeps a different side latched.
        // GD writes unit multipliers only if its scale reset is pending
        // (activation or a released Classic side). Custom never sets it.
        bool retainsPriorMode = selected == -14 && sp.latchedEnterMode != 0 && mode != -14;
        // A settled Classic side has a unit display multiplier. The signed
        // cached quad already includes the previous Group Scale and flips.
        // Keep the journal's current axes when Scale owns the base pose.
        if (retainsPriorMode && settled && (sp.flags & 1024u) == 0u) scale = sp.cachedScale;
        // With no pending reset, the settled visit sets position only.
        // Undo the authored signs here because the quad applies them later.
        if ((u_shaderFlags.x & sfClassicScaleHandoff) != 0u &&
            settled && (mode == 0 || retainsPriorMode) && (sp.flags & 1024u) != 0u)
            scale = mix(sp.cachedScale, -sp.cachedScale, notEqual(uvec2(sp.baseColorAndVariance) &
                uvec2(1u << 30u, 1u << 31u), uvec2(0u)));
        settled = mode == 0 || retainsPriorMode;
        if (!retainsPriorMode) sp.latchedEnterMode = 0;
        rememberEnterSide(sp, right, retainsPriorMode);
        return;
    }
    if (mode == 0 || (selected == -14 && mode != -14)) {
        mode = selected;
        upper = mode <= -9 && mode >= -13 && position.y > u_classicEnterMidY;
    }
    precise float inverse = 1.0 - progress;
    precise float amount = inverse * 100.0;
    precise vec2 offset = vec2(0.0);
    switch (mode) {
        case -3: scale *= progress; break;
        case -4: {
            precise float factor = inverse * 0.75 + 1.0;
            scale *= factor;
            break;
        }
        case -5: offset.y = amount; break;
        case -6: offset.y = -amount; break;
        case -7: offset.x = -amount; break;
        case -8: offset.x = amount; break;
#ifdef GDOPTI_RANDOM_ENTER
        case -11: {
            uint root = b_randomEnterRoots[spriteIdx];
#ifdef GDOPTI_RANDOM_ENTER_STOCK_ANGLES
            vec2 nativeDirection = b_enter[uint(b_enter[2].w) + root].xy;
            offset = amount * nativeDirection;
            randomLatch = randomLatchTag;
#else
            if (randomLatch == 0) {
                uint seed = uint(b_enter[2].w) | (uint(b_enter[3].w) << 16u);
                uint x = seed ^ (root * 0x9e3779b9u) ^ (right ? 0x85ebca6bu : 0xc2b2ae35u);
                x ^= x >> 16u; x *= 0x7feb352du;
                x ^= x >> 15u; x *= 0x846ca68bu;
                x ^= x >> 16u;
                randomLatch = randomLatchTag | int(x & 32767u);
            }
            precise float ratio = float(randomLatch & 32767) / 32767.0;
            precise float angle = (2.0 * ratio - 1.0) * 180.0;
            precise float radians = (angle - 90.0) * 0.01745329238474369;
            offset = amount * vec2(cos(radians), sin(radians));
#endif
            break;
        }
#endif
        case -9: case -10: case -12: case -13: {
            uint index = mode == -9 ? 0u : mode == -10 ? 1u : mode == -12 ? 2u : 3u;
            vec4 directions = b_enter[GDOPTI_ENTER_SIDE_COUNT + index];
            offset = amount * (upper ? directions.zw : directions.xy);
            break;
        }
    }
    precise vec2 moved = position + offset;
    position = moved;
    if (progress == 0.0) settled = false;
    sp.latchedEnterMode = progress == 0.0 ? 0 : (upper ? -mode : mode);
#ifdef GDOPTI_RANDOM_ENTER
    if (progress != 0.0 && mode == -11) sp.latchedEnterMode = randomLatch;
#endif
    rememberEnterSide(sp, right, progress != 0.0);
}
#endif

// A Custom visit writes the angle from the authored axes plus the group
// offsets. A Classic visit leaves it alone. On a scaled sprite the next
// pivot can replace it before visibility tests the activation rectangle.
#ifdef GDOPTI_ENTER_ROTATION_STATE
// One bit per Enter channel whose Custom Rotate angle persists. A uniform
// keeps the program source independent of the level.
uniform uvec4 u_enterRotationState;
#endif
bool keepsEnterRotation(GpuSprite sp, uint channel) {
    // The first Area Scale visit still sees the preceding Custom rotation.
    // The previous-target pass restores the base axes on subsequent ticks.
    if ((sp.flags & enterAffine) != 0u && sp.positionOffset.y == 1.0 &&
        ((sp.flags & 1024u) != 0u ||
         (sp.blendAndOpacity & journalAreaRotateFlags) == journalAreaScaleFlag))
        return true;
#ifdef GDOPTI_ENTER_ROTATION_STATE
    return (u_enterRotationState[channel >> 5u] & (1u << (channel & 31u))) != 0u;
#else
    return false;
#endif
}

void evaluateEnter(inout GpuSprite sp, uint spriteIdx, uint channel, inout vec2 position, inout float opacity,
                   inout float rotation, inout vec2 scale, inout vec3 color, bool separateColor, out bool customScale,
                   out bool changedAxes) {
    changedAxes = false;
    float x = (sp.flags & 16u) != 0u ? float(sp.liveCenter.x) : sp.startCenter.x;
    bool right = enterRight(sp.flags, x);
    vec4 list = b_enter[channel * 2u + (right ? 0u : 1u)];
    customScale = list.z == -15.0;
#ifdef GDOPTI_CLASSIC_ENTER
    // Both blend copies visit Enter, including the currently hidden one.
    // Unpack the scale state before interpreting the signed direction.
    bool settled = sp.latchedEnterMode >= classicScaleSettled / 2;
    if (settled) sp.latchedEnterMode -= classicScaleSettled;
    if (list.z != -15.0 && (sp.baseColorAndVariance & (1u << 25u)) != 0u) {
        evaluateClassicEnter(sp, spriteIdx, int(list.z), right, position, opacity, scale, settled);
        if (settled) sp.latchedEnterMode += classicScaleSettled;
        return;
    }
#endif
    bool latch = false;
    if (list.z == -15.0) {
        // Area Scale and Enter share the high flag pair. Rebuild from the
        // rounded offsets on this route too, except when the fields hold
        // a retained rectangle or the synced animation clock.
        if ((sp.blendAndOpacity & enterResetsAngleFlag) != 0u ||
            ((sp.blendAndOpacity & journalAreaScaleFlag) != 0u &&
                !retainsAreaOrigin(sp) && sp.radius != -12.0)) {
            // Custom Enter calls setRRotation on each visit. Move, Scale,
            // opacity and Tint use the current accumulated rotation offset.
            precise vec2 angles = vec2(sp.startAngle, sp.local23.y) + sp.rotationOffset;
            sp.liveAngle = angles.x;
            sp.boundsFactorOrAngles.x = angles.y;
        }
        float edge = right ? u_enterCamera.w : u_enterCamera.x;
        float side = right ? -1.0 : 1.0;
        // GD starts at the object's position and rounds each Move addition to float.
        precise vec2 movedPosition = position;
        precise vec2 scaleProduct = vec2(1.0);
        precise float angleOffset = 1.0;
        bool rotates = false;
        precise float fade = 1.0;
        uint varianceIndex = (sp.baseColorAndVariance >> 11u) & 2047u;
        for (uint i = uint(list.x); i < uint(list.y); i += 3u) {
            vec4 range = b_enter[i];
            vec4 value = b_enter[i + 1u];
            vec4 variance = b_enter[i + 2u];
            precise float distance = (x - (edge + range.y) + enterVariation(variance.y, varianceIndex + 1u)) * side;
            precise float length = range.x + enterVariation(variance.x, varianceIndex);
#ifdef GDOPTI_ZERO_LENGTH_ENTER
            // GD's signed division clamps negative infinity to zero. Positive
            // infinity and the unordered sample at the origin skip the effect.
            bool zeroLength = int(length) == 0;
            if (zeroLength && !(distance < 0.0)) continue;
            precise float progress = zeroLength ? 0.0 : effectProgress(distance, length, range.z);
#else
            precise float progress = effectProgress(distance, length, range.z);
#endif
            if (progress >= 1.0) continue;
            latch = true;
            // Polar Move uses the sign bit for its mode and the magnitude for its easing rate.
            bool polar = (floatBitsToUint(range.w) & 0x80000000u) != 0u;
            uint kind = polar ? 0u : uint(range.w) & 7u;
            if (kind == 4u) {
                uint flags = uint(range.w) >> 3u;
                bool detail = (sp.flags & detailSprite) != 0u;
                if (separateColor || (flags & (detail ? 4u : 2u)) != 0u) continue;
                if ((flags & 1u) != 0u) {
                    uint hsvFlags = uint(value.w);
                    color = tintHsv(color, vec4(value.yz, float(hsvFlags & 1u), float(hsvFlags >> 1u)),
                                    progress, value.x);
                } else {
                    precise float strength = min(progress * value.w + (1.0 - value.w), 1.0);
                    precise vec3 tinted = (color - value.rgb) * strength + value.rgb;
                    color = strength <= 0.0 ? value.rgb : floor(tinted);
                }
                continue;
            }
            float rate = polar ? -range.w : value.w;
            progress = easeEnter(progress, value.z, rate);
            precise float inverse = 1.0 - progress;
            if (kind == 0u) {
                if (polar) {
                    precise float amount = value.w + enterVariation(variance.z, varianceIndex + 10u);
                    vec2 direction = value.xy;
                    if (variance.w != 0.0) {
                        precise float angle = value.x + enterVariation(variance.w, varianceIndex + 11u);
                        direction = replaySinCos(90.0 - angle, false).yx;
                    }
                    movedPosition += direction * (inverse * amount);
                } else {
                    precise vec2 amount = value.xy + vec2(enterVariation(variance.z, varianceIndex + 8u),
                                                          enterVariation(variance.w, varianceIndex + 9u));
                    movedPosition += (amount * side) * inverse;
                }
            } else if (kind == 1u) {
                precise float amount = value.x + enterVariation(variance.z, varianceIndex + 18u);
                if (amount != 0.0) {
                    angleOffset += inverse * amount;
                    rotates = true;
                }
            } else if (kind == 2u) {
                precise vec2 amount = value.xy + vec2(enterVariation(variance.z, varianceIndex + 12u),
                                                      enterVariation(variance.w, varianceIndex + 13u));
                if (any(notEqual(amount, vec2(0.0)))) scaleProduct *= (amount - 1.0) * inverse + 1.0;
            } else if (kind == 3u && (sp.flags & enterIgnoreFade) == 0u) {
                fade *= progress;
            }
        }
        position = movedPosition;
        opacity = fade;
#ifdef GDOPTI_CLASSIC_ENTER
        if (latch && (sp.baseColorAndVariance & (1u << 25u)) != 0u) sp.latchedEnterMode = -15;
#endif
        changedAxes = (rotates && angleOffset != 0.0) || any(notEqual(scaleProduct, vec2(1.0)));
        scale *= scaleProduct;
        if (rotates) rotation = angleOffset;
        if (keepsEnterRotation(sp, channel) && (sp.flags & (enterAffine | 64u)) != 0u) {
            // Like setRRotation on any Custom visit: the base pose includes
            // the accumulated Group Rotate offset.
            // Inline animations have no Group Rotate offset. Their two
            // offset slots hold the clock even on visual-only Enter visits.
            bool inlineClock = sp.radius == -9.0 || sp.radius == -10.0 || sp.radius == -13.0;
            precise vec2 angles = vec2(sp.startAngle, sp.local23.y);
            if (!inlineClock) angles += sp.rotationOffset;
            if (rotates) angles += vec2(angleOffset);
            sp.liveAngle = angles.x;
            if ((sp.flags & 8192u) != 0u) sp.boundsFactorOrAngles.x = angles.y;
            rotation = 0.0;
        }
    } else {
        // Mode -14 (ID 1915) forces full input opacity in GD's visibility pass.
        if (list.z != -14.0 && (sp.flags & (1u | enterIgnoreFade)) == 0u)
            opacity = ordinaryEdgeOpacity(x, right, sp.positionOffset.x);
        float progress = ordinaryEdgeOpacity(x, right, 0.0);
        bool hadSide = (sp.flags & (enterRightSide | enterLeftSide)) != 0u;
        // GD keeps a mode -14 side latched even at full progress while -14
        // remains selected. Crossing past the edge clears the latch.
        bool retainsNoFade = list.z == -14.0 && sp.latchedEnterMode == -14;
        latch = progress > 0.0 && (progress < 1.0 || retainsNoFade);
        if (latch && !hadSide) sp.latchedEnterMode = int(list.z);
    }
    if (!latch) sp.latchedEnterMode = 0;
#ifdef GDOPTI_CLASSIC_ENTER
    if (settled) sp.latchedEnterMode += classicScaleSettled;
#endif
    rememberEnterSide(sp, right, latch);
}
#endif
)GLSL";
}

}
