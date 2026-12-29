

#pragma once

#include <string>

namespace gdopti::gpu::shaders {

inline void appendGroupJournal(std::string& source, bool fp32) {
    source += R"GLSL(
struct TransformStep {
    dvec2 movement;
    vec4 affine;
    vec2 translation;
    vec2 pivot;
    vec2 returnOffset;
    float angle;
    uint operation;
};

layout(std430, binding = 0) buffer SpriteBuffer { GpuSprite b_sprites[]; };
layout(std430, binding = 1) readonly buffer Commands { TransformStep b_commands[]; };
layout(std430, binding = 2) readonly buffer ReplayChunks { uvec4 b_replayChunks[]; };
layout(std430, binding = 3) readonly buffer ReplayIndices { uint b_replayIndices[]; };
layout(std430, binding = 4) buffer ScaleOffsets { vec2 b_scaleOffsets[]; };
uniform uint u_firstChunk;
#ifdef GDOPTI_AREA_JOURNAL
uniform vec2 u_sectionFactor;
// GD stores the selected side against the visit counter. Skipped
// visits break the chain, as does a new instance of the trigger.
void selectAreaCurve(inout AreaStep area, TransformStep step, vec2 p, float progress, uint variance, uint index) {
    if (step.angle == 0.0) return;
    uint slot = uint(step.movement.y) + index;
    uint mode = area.flags >> 8u;
    if (!(progress < 1.0)) {
        if (mode == 0u) b_scaleOffsets[slot] = vec2(0.0);
        return;
    }
    // The native loops only call the easing function for a nonzero
    // amount. A zero axis pair leaves a gap in the sequence of visits.
    uint base = mode == 2u ? 12u : mode == 1u ? 18u : (area.flags & 2u) != 0u ? 8u : 10u;
    precise float amount = area.values.x + areaVariation(area.easingAndFactorVariance.z, variance + base);
    if (amount == 0.0) {
        if (base == 10u || base == 18u) return;
        precise float second = area.values.y + areaVariation(area.easingAndFactorVariance.w, variance + base + 1u);
        if (second == 0.0) return;
    }
    uvec2 last = floatBitsToUint(b_scaleOffsets[slot]);
    uvec2 stamp = floatBitsToUint(step.pivot);
    uint prior = last.x == stamp.x ? last.y : 0u;
    bool reversed = step.angle < 0.0;
    // Both radial comparisons in getAreaObjectValue use center.x.
    float origin = area.shape.w == 2.0 ? area.range.y : area.range.x;
    bool show = reversed ? origin >= (area.shape.w == 2.0 ? p.y : p.x)
                         : (area.shape.w == 1.0 ? p.x : p.y) >= origin;
    if (progress > 0.01 && progress < 0.99) {
        if (prior == stamp.y - 2u) show = false;
        if (prior == stamp.y - 1u) show = true;
        // Endpoint samples choose a curve but do not refresh its stamp.
        b_scaleOffsets[slot] = uintBitsToFloat(uvec2(stamp.x, stamp.y + uint(show)));
    }
    if (!show) area.easingAndFactorVariance.xy = step.affine.zw;
}
#endif
#ifdef GDOPTI_AREA_POSITION
shared vec2 linkedLocal[128];
#endif
void main() {
    uvec4 chunk = b_replayChunks[u_firstChunk + gl_WorkGroupID.x];
    uint lane = gl_LocalInvocationID.x;
#ifdef GDOPTI_AREA_POSITION
    bool ordered = (chunk.y & 0x80000000u) != 0u;
    chunk.y &= 0x7fffffffu;
    bool padding = lane >= chunk.y;
    if (padding && !ordered) return;
    // Padding lanes participate in both workgroup barriers without writing sprites.
    if (padding) lane = 0u;
    chunk.x &= 0x7fffffffu;
    uint positionSlot = b_replayIndices[0] + chunk.x + lane;
    precise vec2 displacement = b_scaleOffsets[positionSlot];
#else
    if (lane >= chunk.y) return;
#endif
    uint index = b_replayIndices[chunk.x + lane];
    GpuSprite sp = b_sprites[index];
    uvec2 range = chunk.zw;
)GLSL";
    source += fp32 ? "    precise vec2 center = vec2(sp.liveCenter);\n"
                   : "    precise dvec2 center = sp.liveCenter;\n";
    source += R"GLSL(    precise float angle = sp.liveAngle;
    precise float angleY = sp.boundsFactorOrAngles.x;
    bool independentAngles = (sp.flags & 8192u) != 0u;
    precise vec2 rotationOffset = sp.rotationOffset;
#ifdef GDOPTI_AREA_JOURNAL
    bool previousVisit = (sp.colorChannel & previousAreaVisit) != 0u;
    bool visited = false;
    uint journalFlags = sp.blendAndOpacity & journalAreaRotateFlags;
    bool journalsAreaScale = journalFlags == journalAreaScaleFlag;
    bool linkedScale = journalsAreaScale && (sp.colorChannel & linkedScaleAxes) != 0u;
    // Scalable sprites keep the group checkpoint shift in b_scaleOffsets.
    // Emission reserves their child cross terms for the linked axis residual.
    bool linkedAffine = linkedScale && (sp.flags & 1024u) != 0u;
    bool scaleBoundsDirty = false;
    bool journalsAreaRotate = journalFlags == journalAreaRotateFlags;
    // Rotate adds the same delta to both axes. Keep the other word for
    // the animation clock when a rotor also has independent base axes.
    precise vec2 previousAreaDelta = journalsAreaRotate ? sp.local23.ww : sp.local23.zw;
#endif
#ifdef GDOPTI_ROTATED_SCALE
    bool rotatedScale = (sp.flags & (1u << 30u)) != 0u;
#endif
    precise vec2 scale = sp.scale;
    bool writeScale = (sp.flags & 1024u) != 0u;
    int scaleLatch = sp.latchedEnterMode >= deferredGroupScale ? deferredGroupScale : 0;
    int enterMode = sp.latchedEnterMode - scaleLatch;
    bool tracksScaleOffset = writeScale;
#ifdef GDOPTI_AREA_JOURNAL
    tracksScaleOffset = tracksScaleOffset || journalsAreaScale || previousVisit;
#endif
    precise vec2 scaleOffset = tracksScaleOffset ? b_scaleOffsets[index] : vec2(0.0);
    bool writeScaleOffset = false;
    bool dirtyRect = false;
    // A cached texture origin is never a rotation delta.
    if ((u_shaderFlags.x & sfRetainedAreaRects) != 0u && retainsAreaOrigin(sp)) rotationOffset = vec2(0.0);
    precise vec2 displayScale = sp.cachedScale;
    for (uint i = 0; i < range.y; ++i) {
        TransformStep step = b_commands[range.x + i];
#ifdef GDOPTI_AREA_POSITION
        if (padding && step.operation != 12u) continue;
#endif
        if ((u_shaderFlags.x & sfRetainedAreaRects) != 0u &&
            (step.operation < 7u || step.operation == 9u || step.operation == 14u)) dirtyRect = true;
        if (step.operation == 14u) {
            precise float distanceY = step.affine.y - float(center.y);
            precise float movementY = distanceY * step.affine.x;
)GLSL";
    source += fp32 ? "            center.y += movementY;\n"
                   : "            center.y += double(movementY);\n";
    source += R"GLSL(            continue;
        }
        if (step.operation == 9u) {
)GLSL";
    source += fp32 ? "            center = vec2(step.movement);\n"
                   : "            center = step.movement;\n";
    source += R"GLSL(            continue;
        }
#ifdef GDOPTI_AREA_JOURNAL
        if (step.operation >= 7u) {
            if (step.operation == 12u) {
                AreaStep area = loadAreaStep(uint(step.movement.x));
#ifdef GDOPTI_AREA_POSITION
                // GD tests the displaced section, removes the previous
                // float sum once, then adds each new delta in double.
                if (!visitsArea(area, center, sp.baseColorAndVariance, u_sectionFactor)) continue;
                if (!visited) {
)GLSL";
    source += fp32 ? "                    center -= displacement;\n"
                   : "                    center -= dvec2(displacement);\n";
    source += R"GLSL(                    displacement = vec2(0.0);
                    visited = true;
                }
                precise vec2 delta = vec2(0.0);
                if ((area.flags & 64u) != 0u) {
                    if ((area.flags >> 8u) == 0u) delta = area.range.xy;
                    else {
                        precise vec2 old = vec2(center);
                        precise vec2 local = old - area.range.xy;
                        // Cocos advances one shared child's translation by the
                        // rounded position difference between consecutive targets.
                        if (ordered && (area.flags >> 8u) == 1u) {
                            if (!padding) linkedLocal[lane] = local;
                            barrier();
                            if (gl_LocalInvocationID.x == 0u) {
                                vec2 prior = linkedLocal[0];
                                precise vec2 translation = prior;
                                for (uint j = 1u; j < chunk.y; ++j) {
                                    vec2 current = linkedLocal[j];
                                    translation += current - prior;
                                    linkedLocal[j] = translation;
                                    prior = current;
                                }
                            }
                            barrier();
                            local = linkedLocal[lane];
                            barrier();
                        }
                        precise vec2 next = (area.shape.xy * local.x + area.shape.zw * local.y) + area.range.xy;
                        delta = next - old;
                    }
                } else if ((area.flags >> 8u) == 0u) {
                    uint variance = (sp.baseColorAndVariance >> 11u) & 2047u;
                    precise float progress = areaProgress(vec2(center), area, variance);
                    if ((u_shaderFlags.x & sfSideHistory) != 0u)
                        selectAreaCurve(area, step, vec2(center), progress, variance, chunk.x + lane);
                    if (!(progress < 1.0)) continue;
                    precise float weight = 1.0 - easeArea(progress, area.easingAndFactorVariance.xy);
                    delta = areaMoveDelta(area, vec2(center), variance, weight);
                }
                if (padding) continue;
                if ((sp.flags & 32u) != 0u) delta.x = 0.0;
                if ((u_shaderFlags.x & sfRetainedAreaRects) != 0u && any(notEqual(delta, vec2(0.0)))) dirtyRect = true;
)GLSL";
    source += fp32 ? "                center += delta;\n" : "                center += dvec2(delta);\n";
    source += R"GLSL(                displacement += delta;
#else
                if (step.affine.x != 0.0) {
                    // GD selects sections before clearing the previous Move,
                    // then evaluates falloff at the undisplaced position.
)GLSL";
    source += fp32 ? "                    vec2 prior = previousVisit ? scaleOffset : vec2(0.0);\n"
                   : "                    dvec2 prior = previousVisit ? dvec2(scaleOffset) : dvec2(0.0);\n";
    source += R"GLSL(                    visited = visitsArea(area, center + prior, sp.baseColorAndVariance, u_sectionFactor);
                    scaleOffset = vec2(0.0);
                    writeScaleOffset = true;
                    if (!visited) continue;
                    uint varianceIndex = (sp.baseColorAndVariance >> 11u) & 2047u;
                    float progress = areaProgress(vec2(center), area, varianceIndex);
                    if (!(progress < 1.0)) continue;
                    precise float weight = 1.0 - easeArea(progress, area.easingAndFactorVariance.xy);
                    scaleOffset = areaMoveDelta(area, vec2(center), varianceIndex, weight);
                    if ((sp.flags & 32u) != 0u) scaleOffset.x = 0.0;
                } else {
                    visited = visited || visitsArea(area, center, sp.baseColorAndVariance, u_sectionFactor);
                }
#endif
                continue;
            }
            if (step.operation == 13u) {
                // GD iterates the previous physics tick's list after Move.
                // A stale target resets even on a non-visible tick.
#ifdef GDOPTI_AREA_POSITION
                if (!visited) {
)GLSL";
    source += fp32 ? "                    if (step.affine.y == 0.0) center -= displacement;\n"
                   : "                    if (step.affine.y == 0.0) center -= dvec2(displacement);\n";
    source += R"GLSL(                    displacement = vec2(0.0);
                }
#endif
                if (previousVisit && !visited && journalsAreaScale) scaleBoundsDirty = true;
                if ((u_shaderFlags.x & sfRetainedAreaRects) != 0u && previousVisit && !visited) dirtyRect = true;
                // The previous-target loop commits both displayed axes on a
                // visible tick or on exit, even if Group Scale is paused.
                bool restoreAxes = previousVisit && (!visited || step.angle != 0.0);
                if (restoreAxes) scaleLatch = 0;
                if (restoreAxes && step.affine.x != 0.0) {
                    angle = sp.startAngle + rotationOffset.x;
                    angleY = sp.local23.y + rotationOffset.y;
                    // Leaving the Area list restores the axes even if no
                    // new quad is drawn. The next visibility check must
                    // not reuse an earlier Custom Enter rotation.
                    if (!visited && (sp.flags & (1024u | 32768u)) == 32768u &&
                        sp.positionOffset.y == 1.0 && angle != sp.cachedAngle)
                        b_sprites[index].cachedAngle = uintBitsToFloat(0x7fc00000u);
                }
                previousVisit = visited;
                visited = false;
                continue;
            }
            if (step.operation >= 10u) {
                if (!journalsAreaRotate) continue;
                if (step.operation == 10u) {
#ifdef GDOPTI_AREA_POSITION
                    // Removing a turn while detached dirties Cocos's affine.
                    // Its next attachment rebuilds even when the final angle
                    // matches the last drawn pose. Keep the translation itself
                    // intact for any intervening cached draw.
                    if ((sp.baseColorAndVariance & (1u << 29u)) == 0u &&
                        any(notEqual(previousAreaDelta, vec2(0.0))))
                        b_sprites[index].cachedAngle = uintBitsToFloat(0x7fc00000u);
#endif
                    rotationOffset -= previousAreaDelta;
                    previousAreaDelta = vec2(0.0);
                } else {
                    AreaStep area = loadAreaStep(uint(step.movement.x));
                    if (!visitsArea(area, center, sp.baseColorAndVariance, u_sectionFactor)) continue;
                    uint varianceIndex = (sp.baseColorAndVariance >> 11u) & 2047u;
                    if ((area.flags & 64u) != 0u) {
                        if ((sp.flags & 8u) == 0u) {
                            rotationOffset += vec2(area.values.x);
                            previousAreaDelta += vec2(area.values.x);
                        }
                        angle = sp.startAngle + rotationOffset.x;
                        angleY = sp.local23.y + rotationOffset.y;
                        continue;
                    }
                    precise float progress = areaProgress(vec2(center), area, varianceIndex);
                    if (!(progress < 1.0)) continue;
                    if ((u_shaderFlags.x & sfSideHistory) != 0u)
                        selectAreaCurve(area, step, vec2(center), progress, varianceIndex, chunk.x + lane);
                    precise float weight = 1.0 - easeArea(progress, area.easingAndFactorVariance.xy);
                    precise float rotation = area.values.x + areaVariation(area.easingAndFactorVariance.z, varianceIndex + 18u);
                    precise float delta = rotation * weight;
                    rotationOffset += vec2(delta);
                    previousAreaDelta += vec2(delta);
                }
                angle = sp.startAngle + rotationOffset.x;
                angleY = sp.local23.y + rotationOffset.y;
                continue;
            }
            if (!journalsAreaScale) continue;
            if (step.operation == 7u) {
                scale -= previousAreaDelta;
                if (linkedScale) {
                    rotationOffset -= linkedAffine ? sp.childCross : scaleOffset;
                    if (linkedAffine) sp.childCross = vec2(0.0);
                    angle = sp.startAngle + rotationOffset.x;
                    angleY = sp.local23.y + rotationOffset.y;
                }
                if (linkedScale && !linkedAffine) scaleOffset = vec2(0.0);
                else scaleOffset -= previousAreaDelta;
                previousAreaDelta = vec2(0.0);
                writeScale = true;
                writeScaleOffset = true;
                continue;
            }
            AreaStep area = loadAreaStep(uint(step.movement.x));
#ifdef GDOPTI_ROTATED_SCALE
            if (linkedScale && ((u_shaderFlags.x & sfJointAreaAxes) == 0u || (area.flags & 64u) != 0u)) {
                precise vec2 angles = vec2(sp.startAngle, sp.local23.y) + rotationOffset;
                vec4 change = (area.flags >> 8u) == 1u
                    ? vec4(0.0, 0.0, vec2((sp.flags & 8u) == 0u ? area.values.x : 0.0))
                    : linkedScaleDelta(area, angles, scale);
                scale += change.xy;
                previousAreaDelta += change.xy;
                rotationOffset += change.zw;
                if (linkedAffine) {
                    // GD rounds the combined Group + Area shift each visit.
                    // Checkpoints remove the Area contribution from that sum.
                    scaleOffset += change.xy;
                    sp.childCross += change.zw;
                } else scaleOffset += change.zw;
                angle = sp.startAngle + rotationOffset.x;
                angleY = sp.local23.y + rotationOffset.y;
                scaleBoundsDirty = writeScale = writeScaleOffset = true;
                continue;
            }
#endif
            if (!visitsArea(area, center, sp.baseColorAndVariance, u_sectionFactor)) continue;
            uint varianceIndex = (sp.baseColorAndVariance >> 11u) & 2047u;
            precise float progress = areaProgress(vec2(center), area, varianceIndex);
            if (!(progress < 1.0)) continue;
            if ((u_shaderFlags.x & sfSideHistory) != 0u)
                selectAreaCurve(area, step, vec2(center), progress, varianceIndex, chunk.x + lane);
            precise float weight = 1.0 - easeArea(progress, area.easingAndFactorVariance.xy);
            if ((u_shaderFlags.x & sfJointAreaAxes) != 0u && (area.flags >> 8u) == 1u) {
                precise float amount = area.values.x + areaVariation(area.easingAndFactorVariance.z, varianceIndex + 18u);
                precise vec2 change = vec2(amount * weight);
                rotationOffset += change;
                scaleOffset += change;
                angle = sp.startAngle + rotationOffset.x;
                angleY = sp.local23.y + rotationOffset.y;
                writeScaleOffset = true;
                continue;
            }
            precise vec2 delta = areaScaleDelta(area, varianceIndex, scale, weight);
            scale += delta;
            if ((u_shaderFlags.x & sfJointAreaAxes) == 0u || !linkedScale || linkedAffine) scaleOffset += delta;            previousAreaDelta += delta;
            if (any(notEqual(delta, vec2(0.0)))) scaleBoundsDirty = true;
            writeScale = true;
            writeScaleOffset = true;
            continue;
        }
#endif
        if (step.operation == 5u || step.operation == 6u) {
)GLSL";
    source += fp32 ? "            if (step.operation == 6u) center = vec2(step.movement);\n"
                   : "            if (step.operation == 6u) center = step.movement;\n";
    source += R"GLSL(            // A sampled anchor may have a different authored pose. The
            // shared affine steps already applied this member's exact axes.
            if (step.operation == 5u && (sp.colorChannel & ownKeyframeAxes) != 0u) continue;
            angle = step.affine.x;
            angleY = step.affine.y;
#ifdef GDOPTI_AREA_JOURNAL
            if (any(notEqual(scale, step.affine.zw))) scaleBoundsDirty = true;
#endif
            scale = step.affine.zw;
            scaleLatch = 0;
            writeScale = true;
            rotationOffset = step.translation;
            continue;
        }
        if (step.operation == 0u) {
)GLSL";
    source += fp32 ? "            center += vec2((sp.flags & 32u) == 0u ? float(step.movement.x) : 0.0, float(step.movement.y));\n"
                   : "            center += dvec2((sp.flags & 32u) == 0u ? step.movement.x : 0.0LF, step.movement.y);\n";
    source += R"GLSL(            continue;
        }
        const uint edgeFade = 32768u | (1u << 29u);
)GLSL";
    source += fp32 ? "        vec2 offset = (sp.flags & edgeFade) == 0u ? sp.positionOffset : vec2(0.0);\n"
                   : "        dvec2 offset = (sp.flags & edgeFade) == 0u ? dvec2(sp.positionOffset) : dvec2(0.0LF);\n";
    source += fp32 ? "        if ((u_shaderFlags.x & sfRetainedAreaRects) != 0u && (sp.radius <= -15.0 || retainsAreaOrigin(sp))) offset = vec2(0.0);\n"
                   : "        if ((u_shaderFlags.x & sfRetainedAreaRects) != 0u && (sp.radius <= -15.0 || retainsAreaOrigin(sp))) offset = dvec2(0.0LF);\n";
    source += R"GLSL(#ifdef GDOPTI_AREA_POSITION
)GLSL";
    source += fp32 ? "        offset += displacement;\n"
                   : "        offset += dvec2(displacement);\n";
    source += R"GLSL(#endif
        if (step.operation == 1u) {
#ifdef GDOPTI_PRECISE_PIVOT
            // A nonzero pair carries the unit-length rotation for visual-only replay.
)GLSL";
    source += fp32 ? R"GLSL(            vec2 rotation = vec2(step.movement);
            if (any(notEqual(rotation, vec2(0.0)))) {
                precise vec2 local = (center - offset) - step.pivot;
                precise vec2 rotated = rotation * local.x + vec2(-rotation.y, rotation.x) * local.y;
                center = (rotated + step.translation) + (step.returnOffset + offset);
)GLSL"
                   : R"GLSL(            if (any(notEqual(step.movement, dvec2(0.0LF)))) {
                precise dvec2 local = (center - offset) - dvec2(step.pivot);
                precise dvec2 rotated = step.movement * local.x +
                    dvec2(-step.movement.y, step.movement.x) * local.y;
                center = (rotated + dvec2(step.translation)) + (dvec2(step.returnOffset) + offset);
)GLSL";
    source += R"GLSL(            } else
#endif
            {
)GLSL";
    source += fp32 ? R"GLSL(                precise vec2 local = (center - offset) - step.pivot;
                precise vec2 transformed = step.affine.xy * local.x + step.affine.zw * local.y;
                center = (step.returnOffset + (transformed + step.translation)) + offset;
)GLSL"
                   : R"GLSL(                // GD rounds both the pivot-relative input and the affine result to float.
                precise vec2 local = vec2((center - offset) - dvec2(step.pivot));
                precise dvec2 transformed = dvec2(step.affine.xy) * double(local.x)
                                               + dvec2(step.affine.zw) * double(local.y);
                precise vec2 position = step.returnOffset + vec2(transformed + dvec2(step.translation));
                center = ((dvec2(position) - center) + offset) + center;
)GLSL";
    source += R"GLSL(            }
        }
        if (step.operation >= 3u) {
            if ((sp.flags & 1024u) == 0u) continue;
#ifdef GDOPTI_AREA_JOURNAL
            // Both group Scale loops invalidate the texture size, even
            // when the pivot only moves the object or the axes are unchanged.
            scaleBoundsDirty = true;
#endif
            if (step.operation == 3u) {
)GLSL";
    source += fp32 ? R"GLSL(                precise vec2 relative = center - offset;
                precise vec2 local = relative - step.pivot;
)GLSL"
                   : R"GLSL(                precise dvec2 relative = center - offset;
                precise vec2 local = vec2(relative - dvec2(step.pivot));
)GLSL";
    source += R"GLSL(                precise vec2 tx0 = step.affine.xy * local.x;
                precise vec2 tx1 = step.affine.zw * local.y;
                precise vec2 transformed = tx0 + tx1;
                precise vec2 position = (transformed + step.translation) + step.returnOffset;
)GLSL";
    source += fp32 ? R"GLSL(                center = clamp(position + offset, -10000000.0, 10000000.0);
                if (float(step.movement.x) != 0.0) {
)GLSL"
                   : R"GLSL(                center = clamp((dvec2(position) - relative) + center, -10000000.0LF, 10000000.0LF);
                if (step.movement.x != 0.0LF) {
)GLSL";
    source += R"GLSL(                    // Only Move preserves the lengths and applies the
                    // combined Rotate without decomposing the basis.
                    if ((sp.flags & 8u) == 0u) {
                        rotationOffset += vec2(step.angle);
                        angle += step.angle;
                        if (independentAngles) angleY += step.angle;
                    }
                    continue;
                }
                precise vec2 axisScale = scale;
#ifdef GDOPTI_AREA_JOURNAL
                if (journalsAreaScale) axisScale -= previousAreaDelta;
#endif
                precise vec4 axes = step.affine * axisScale.xxyy;
#ifdef GDOPTI_ROTATED_SCALE
                if (rotatedScale) {
                    vec2 startAngles = vec2(sp.startAngle, sp.local23.y);
                    precise vec2 localAngles = startAngles + rotationOffset;
#ifdef GDOPTI_AREA_JOURNAL
                    if (journalsAreaRotate) localAngles -= previousAreaDelta;
                    if (linkedAffine) localAngles -= sp.childCross;
#endif
                    vec2 scX = replaySinCos(localAngles.x, true);
                    vec2 scY = replaySinCos(localAngles.y, true);
                    precise vec2 xBasis = scY.yx * axisScale.x;
                    precise vec2 yBasis = vec2(-scX.x, scX.y) * axisScale.y;
                    precise vec2 ax0 = xBasis.x * step.affine.xy;
                    precise vec2 ax1 = xBasis.y * step.affine.zw;
                    axes.xy = ax0 + ax1;
                    precise vec2 ay0 = yBasis.x * step.affine.xy;
                    precise vec2 ay1 = yBasis.y * step.affine.zw;
                    axes.zw = ay0 + ay1;
)GLSL";
    source += fp32 ? R"GLSL(                    vec2 targetAngles = vec2(90.0 - replayAtan2(axes.w, axes.z) * 57.29577951,
                                             -replayAtan2(axes.y, axes.x) * 57.29577951);
                    rotationOffset = (targetAngles - localAngles) + rotationOffset;
)GLSL"
                   : R"GLSL(                    precise double degX = double(replayAtan2(axes.w, axes.z)) * 57.29577951308232LF;
                    precise double degY = double(replayAtan2(axes.y, axes.x)) * -57.29577951308232LF;
                    vec2 targetAngles = vec2(-float(degX - 90.0LF), float(degY));
                    rotationOffset = vec2((dvec2(targetAngles) - dvec2(localAngles)) +
                        dvec2(rotationOffset));
)GLSL";
    source += R"GLSL(                    angle = sp.startAngle + rotationOffset.x;
                    angleY = startAngles.y + rotationOffset.y;
                }
#endif
                precise vec2 lenSq0 = axes.xz * axes.xz;
                precise vec2 lenSq1 = axes.yw * axes.yw;
                precise vec2 lengthSquared = lenSq0 + lenSq1;
)GLSL";
    source += fp32 ? "                precise vec2 delta = sqrt(lengthSquared) - scale;\n"
                   : R"GLSL(                // Stock SQRTSS rounds to nearest. Evaluate in double before rounding to float.
                precise vec2 delta = vec2(sqrt(dvec2(lengthSquared))) - scale;
)GLSL";
    source += R"GLSL(#ifdef GDOPTI_AREA_JOURNAL
                // Pivot Scale removes the current Area contribution from its
                // input axes, then preserves it in the resulting scale.
                if (journalsAreaScale) delta += previousAreaDelta;
#endif
                scale += delta;
                scaleOffset += delta;
                writeScaleOffset = true;
            } else {
)GLSL";
    source += fp32 ? "                precise vec2 delta = scale * vec2(step.movement) - scale;\n"
                   : R"GLSL(                precise dvec2 oldScale = dvec2(scale);
                precise vec2 delta = vec2(oldScale * dvec2(step.movement) - oldScale);
)GLSL";
    source += R"GLSL(                scale += delta;
                scaleOffset += delta;
                writeScaleOffset = true;
            }
            // A TimeWarp transition can end the frame on a hidden tick.
            // Both Scale loops still advance position, bounds and base axes,
            // but only a reset calls the Cocos scale setter.
            scaleLatch = step.angle == 0.0 && !isnan(sp.cachedAngle)
                ? deferredGroupScale : 0;
            if (step.angle != 0.0)
                displayScale = mix(scale, -scale, notEqual(uvec2(sp.baseColorAndVariance) &
                    uvec2(1u << 30u, 1u << 31u), uvec2(0u)));
            // Reattachment after a position-only write keeps the prior
            // translation. An offscreen Scale setter invalidates it even
            // if a later step returns to the original scale.
            if ((sp.blendAndOpacity & rebuildOnActivationFlag) != 0u &&
                (sp.baseColorAndVariance & (1u << 29u)) == 0u && step.angle != 0.0 &&
                (any(notEqual(scale, sp.scale)) || angle != sp.liveAngle))
                b_sprites[index].cachedAngle = uintBitsToFloat(0x7fc00000u);
            // A synced sprite can go through a whole Scale cycle while
            // inactive. Its animation frame survives, but any display setter
            // which changed an axis invalidated the last drawn translation.
            if ((u_shaderFlags.x & sfScaledAnimation) != 0u &&
                step.angle != 0.0 && (sp.radius == -10.0 || sp.radius == -12.0) &&
                any(notEqual(scale, sp.scale)))
                b_sprites[index].cachedTranslation.x = uintBitsToFloat(0x7fc00000u);
            continue;
        }
        if ((sp.flags & 8u) == 0u) {
            // A Rotate in Place dirties the affine even if an inverse
            // rotation restores the last drawn angle before reattachment.
            if ((u_shaderFlags.x & sfMovingSelfPivot) != 0u &&
                step.operation == 2u && angle + step.angle != angle)
                b_sprites[index].cachedTranslation.x = uintBitsToFloat(0x7fc00000u);
            // Different pivots can restore the last drawn angle while
            // leaving a new center. Cocos still rebuilds the dirty affine.
            if ((u_shaderFlags.x & sfOverlappingRotations) != 0u &&
                ((angle != sp.cachedAngle && angle + step.angle == sp.cachedAngle) ||
                 (independentAngles && angleY != sp.boundsFactorOrAngles.y &&
                  angleY + step.angle == sp.boundsFactorOrAngles.y)))
                b_sprites[index].cachedTranslation.x = uintBitsToFloat(0x7fc00000u);
            // GD separately rounds the accumulated offset and the displayed angle.
            rotationOffset += vec2(step.angle);
            angle += step.angle;
            if (independentAngles) angleY += step.angle;
        }
    }
#ifdef GDOPTI_AREA_POSITION
    if (padding) return;
    b_scaleOffsets[positionSlot] = displacement;
    if ((u_shaderFlags.x & sfRetainedAreaRects) != 0u) {
        if (retainsAreaOrigin(sp)) {
            rotationOffset = sp.rotationOffset;
            if (dirtyRect || scaleBoundsDirty) rotationOffset.x = uintBitsToFloat(0x7fc00000u);
        }
        // Resetting a previous displacement alone leaves the cached
        // texture rect clean. Only a setter or a stale visit dirties it.
        if (sp.radius <= -15.0 && (dirtyRect || angle != sp.liveAngle))
            b_sprites[index].positionOffset.x = uintBitsToFloat(0x7fc00000u);
    }
#endif
    // A hidden tick can follow a visible setter in this dispatch.
    // An inactive sprite can also be paused before its next draw.
    bool retainDisplay = scaleLatch != 0 || ((sp.baseColorAndVariance & (1u << 29u)) == 0u && !isnan(sp.cachedAngle));
    if ((u_shaderFlags.x & sfClassicScaleHandoff) != 0u)
        retainDisplay = retainDisplay || (sp.baseColorAndVariance & (1u << 25u)) != 0u;
    if (retainDisplay && any(notEqual(displayScale, sp.cachedScale))) {
        b_sprites[index].cachedScale = displayScale;
        b_sprites[index].cachedTranslation.x = uintBitsToFloat(0x7fc00000u);
    }
    // A dirty Cocos transform stays dirty across invisible visits, even
    // when another action returns both angles to their previous values.
    if ((u_shaderFlags.x & (sfClassicScaleHandoff | sfSmallAngles)) != 0u &&
        (sp.baseColorAndVariance & (1u << 28u)) != 0u &&
        (angle != sp.liveAngle || (independentAngles && angleY != sp.boundsFactorOrAngles.x) ||
         any(notEqual(scale, sp.scale))))
        b_sprites[index].cachedTranslation.x = uintBitsToFloat(0x7fc00000u);
)GLSL";
    source += fp32 ? R"GLSL(    if ((u_shaderFlags.x & sfMovingAreaOrigin) != 0u && sp.radius == -18.0 && any(notEqual(center, vec2(sp.liveCenter))))
        b_sprites[index].positionOffset.x = 1.0;
)GLSL" : R"GLSL(    if ((u_shaderFlags.x & sfMovingAreaOrigin) != 0u && sp.radius == -18.0 && any(notEqual(center, sp.liveCenter)))
        b_sprites[index].positionOffset.x = 1.0;
)GLSL";
    source += R"GLSL(    b_sprites[index].liveCenter = center;
    b_sprites[index].liveAngle = angle;
    if (independentAngles) b_sprites[index].boundsFactorOrAngles.x = angleY;
    if (writeScale) b_sprites[index].scale = scale;
    // An edge visit owns its scale. A settled Classic or plain Fade
    // can keep the old display when a pause follows a hidden tick.
    if ((enterMode == 0 || enterMode == classicScaleSettled) && enterMode + scaleLatch != sp.latchedEnterMode)
        b_sprites[index].latchedEnterMode = enterMode + scaleLatch;
    if (writeScaleOffset) b_scaleOffsets[index] = scaleOffset;
    b_sprites[index].rotationOffset = rotationOffset;
#ifdef GDOPTI_AREA_JOURNAL
    if (previousVisit != ((sp.colorChannel & previousAreaVisit) != 0u))
        b_sprites[index].colorChannel = sp.colorChannel ^ previousAreaVisit;
    // Removing the last Area delta alone leaves the texture rect clean.
    // Keep invalidations pending across hidden ticks and checkpoint flushes
    // until the section scan actually queries getObjectTextureRect.
    if ((scaleBoundsDirty || angle != sp.liveAngle) && retainsAreaScaleBounds(sp))
        b_sprites[index].stockTextureSize.x = uintBitsToFloat(0x7fc00000u);
    if (linkedAffine) b_sprites[index].childCross = sp.childCross;
    if (journalsAreaScale) b_sprites[index].local23.zw = previousAreaDelta;
    if (journalsAreaRotate) b_sprites[index].local23.w = previousAreaDelta.y;
#endif
}
)GLSL";
}

}
