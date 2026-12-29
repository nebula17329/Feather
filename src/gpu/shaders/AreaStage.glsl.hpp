

#pragma once

#include <string>

namespace gdopti::gpu::shaders {

inline void appendAreaStage(std::string& source, bool fp32) {
    source += R"GLSL(
#ifdef GDOPTI_AREA
void evaluateAreaGeometry(inout GpuSprite sp, GroupState st, uint varianceIndex, bool visited) {
)GLSL";
    source += fp32 ? "    precise vec2 center = vec2(sp.liveCenter);\n"
                   : "    precise dvec2 center = sp.liveCenter;\n";
    source += R"GLSL(    precise vec2 scale = sp.scale;
    precise vec2 rotationOffset = sp.rotationOffset;
    bool rotated = false;
    for (uint i = 0u; i < st.areaGeometryCount; ++i) {
        AreaStep step = loadAreaStep(st.areaStart + i);
        uint mode = step.flags >> 8u;
#ifdef GDOPTI_AREA_POSITION
        bool placed = (st.areaModes & (1u << 29u)) != 0u;
        if (placed && mode == 0u) continue;
#endif
        bool journalScale = (sp.blendAndOpacity & journalAreaRotateFlags) == journalAreaScaleFlag;
        bool journalRotate = (sp.blendAndOpacity & journalAreaRotateFlags) == journalAreaRotateFlags;
#ifdef GDOPTI_AREA_POSITION
        if ((u_shaderFlags.x & sfJointAreaAxes) != 0u)
            journalRotate = journalRotate || (placed && journalScale && (step.flags & 64u) == 0u);
#endif
        // Linked transforms still displace the center after the journal
        // resolves the axes. A direct journaled step has no displacement.
        if ((step.flags & 64u) == 0u && ((mode == 2u && journalScale) || (mode == 1u && journalRotate))) continue;
        if (mode == 0u && (step.flags & 16u) != 0u) {
            if (!visited) continue;
        } else if (!visitsArea(step, center, sp.baseColorAndVariance, u_sectionFactor)) continue;
#ifdef GDOPTI_ROTATED_SCALE
        if ((step.flags & 64u) != 0u) {
            if (mode == 0u) {
                // Native applies the same displacement to the whole pivot list.
)GLSL";
    source += fp32 ? "                center += vec2((sp.flags & 32u) != 0u ? 0.0 : step.range.x, step.range.y);\n"
                   : "                center += dvec2((sp.flags & 32u) != 0u ? 0.0 : step.range.x, step.range.y);\n";
    source += R"GLSL(                continue;
            }
            // GD keeps a linked pivot live and supplies the affine it uses for its native targets.
            precise vec2 oldPosition = vec2(center);
            precise vec2 local = oldPosition - step.range.xy;
            precise vec2 translated = (step.shape.xy * local.x + step.shape.zw * local.y) + step.range.xy;
            precise vec2 delta = translated - oldPosition;
            if ((sp.flags & 32u) != 0u) delta.x = 0.0;
#ifdef GDOPTI_AREA_POSITION
            if (!placed)
#endif
)GLSL";
    source += fp32 ? "                center += delta;\n"
                   : "                center += dvec2(delta);\n";
    source += R"GLSL(            if (mode == 2u) {
                if (journalScale) continue;
                precise vec2 angles = vec2(sp.startAngle, sp.local23.y) + rotationOffset;
                vec4 change = linkedScaleDelta(step, angles, scale);
                scale += change.xy;
                rotationOffset += change.zw;
                rotated = true;
            } else if (!journalScale && !journalRotate && (sp.flags & 8u) == 0u) {
                rotationOffset += vec2(step.values.x);
                rotated = rotated || step.values.x != 0.0;
            }
            continue;
        }
#endif
        float progress = areaProgress(vec2(center), step, varianceIndex);
        if (!(progress < 1.0)) continue;
        precise float weight = 1.0 - easeArea(progress, step.easingAndFactorVariance.xy);
        if (mode == 2u) {
            scale += areaScaleDelta(step, varianceIndex, scale, weight);
        } else if (mode == 1u) {
            precise float rotation = step.values.x + areaVariation(step.easingAndFactorVariance.z, varianceIndex + 18u);
            precise float offset = rotation * weight;
            rotationOffset += vec2(offset);
            rotated = rotated || offset != 0.0;
        } else {
            precise vec2 move = areaMoveDelta(step, vec2(center), varianceIndex, weight);
            if ((sp.flags & 32u) != 0u) move.x = 0.0;
)GLSL";
    source += fp32 ? "            center += move;\n"
                   : "            center += dvec2(move);\n";
    source += R"GLSL(        }
    }
    sp.liveCenter = center;
    sp.scale = scale;
    if (rotated) {
        // GD accumulates into the rotation offset before adding the authored angle.
        // Custom Enter reconstructs both axes from this same offset. Keep
        // the Area contribution local to this draw, outside the group journal.
        sp.rotationOffset = rotationOffset;
        sp.liveAngle = sp.startAngle + rotationOffset.x;
        sp.boundsFactorOrAngles.x = sp.local23.y + rotationOffset.y;
    }
}

vec3 evaluateAreaVisuals(uint spriteIdx, GroupState st, vec2 position, uint varianceIndex, bool onDetail, bool separateColor,
                         bool trackFadeState, vec3 color, out float opacity, out bool fadeApplied, inout uint blackState) {
    opacity = 1.0;
    fadeApplied = false;
#ifdef GDOPTI_AREA_FADE_STATE
    bool useFadeState = (u_shaderFlags.x & sfAreaFadeState) != 0u;
    uint fadeSlot = u_areaFadeState.x + 2u * spriteIdx;
    uint fadeCmdIdx = u_areaFadeState.y;
    bool track = useFadeState && trackFadeState && (st.areaModes & areaFadeBit) != 0u;
    uint prevFadeIdx = track ? b_animationState[fadeSlot] : 0u;
    float prevFadeVal = track ? uintBitsToFloat(b_animationState[fadeSlot + 1u]) : 0.0;
#endif
    bool hasFade = false;
    float bestFade = 0.0;
    for (uint i = st.areaGeometryCount; i < st.areaCount; ++i) {
        AreaStep step = loadAreaStep(st.areaStart + i);
        uint mode = step.flags >> 8u;
        if (mode == 4u && (separateColor || (step.flags & (onDetail ? 16u : 32u)) != 0u)) continue;
        precise float progress = (step.flags & 64u) != 0u ? step.range.z :
            areaProgress(position, step, varianceIndex);
        if (mode == 4u && progress < 1.0) {
            color = applyAreaTint(color, step, progress);
            // updateSecondaryColor delegates to setChildColor on each
            // Tint, including repeated writes of black.
            if ((u_shaderFlags.x & sfTintDetailState) != 0u && onDetail && blackState == 2u && all(equal(color, vec3(0.0))))
                blackState = 1u;
            else if (blackState != untrackedBlackState) blackState = blackColorState(color, blackState);
        }
        if (mode == 3u) {
#ifdef GDOPTI_AREA_FADE_STATE
            if (useFadeState) {
                // Matches GameObject::setAreaOpacity: applies when m_areaOpacityIndex
                // differs from m_commandIndex, or when progress is strictly smaller
                // than the stored m_areaOpacityValue (NaN fails prevFadeVal > progress).
                if (!track || prevFadeIdx != fadeCmdIdx || prevFadeVal > progress) {
                    prevFadeIdx = fadeCmdIdx;
                    prevFadeVal = progress;
                    precise float scaledFade = progress * step.values.y;
                    precise float factor = scaledFade + step.values.x;
                    opacity = isnan(factor) ? 0.0 : factor;
                    fadeApplied = true;
                }
            } else
#endif
            if (!hasFade || progress < bestFade) {
                // GD accepts the first fade even when a collapsed deadzone
                // produces NaN. Its opacity-byte conversion yields zero there.
                hasFade = true;
                bestFade = progress;
                precise float scaledFade = progress * step.values.y;
                precise float factor = scaledFade + step.values.x;
                opacity = isnan(factor) ? 0.0 : factor;
                fadeApplied = true;
            }
        }
    }
#ifdef GDOPTI_AREA_FADE_STATE
    if (track && fadeApplied) {
        b_animationState[fadeSlot] = prevFadeIdx;
        b_animationState[fadeSlot + 1u] = floatBitsToUint(prevFadeVal);
    }
#endif
    return color;
}
#endif
)GLSL";
}

}
