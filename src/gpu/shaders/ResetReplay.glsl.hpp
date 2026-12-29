#pragma once

namespace gdopti::gpu::shaders {

inline constexpr const char* kResetReplay = R"GLSL(
struct ResetSeed {
    dvec2 center;
    vec2 scale;
    vec2 rounded;
    vec2 angles;
    vec2 baseAngles;
    vec2 rotationOffset;
    vec2 cachedScale;
    float margin;
    uint color;
    uint beforeArea;
    uint route;
};
layout(std430, binding = 0) buffer Live { GpuSprite sprites[]; };
layout(std430, binding = 1) readonly buffer Seeds { ResetSeed initial[]; };
layout(std430, binding = 2) buffer Scale { vec2 offsets[]; };
layout(std430, binding = 3) buffer Checkpoint { uint saved[]; };
layout(std430, binding = 4) buffer Animation { uint animation[]; };
layout(std430, binding = 5) readonly buffer Clocks { uvec2 clocks[]; };

layout(std430, binding = 6) buffer DetailArrivals { uint arrival[]; };
uniform uvec2 u_ranges; // Arrival slots and position pairs. Zero disables each optional range.
uniform uint u_mode; // 0 restart, 1 save, 2 restore
uniform uint u_count;
uniform uint u_clocks;
uniform uint u_clockBase;
const uint activeBit = 1u << 29u;
const uint detailSprite = 1u << 24u;
const uint mirrorMask = 3u << 27u;
const uint enterSides = (1u << 12u) | (1u << 14u);
const uint absolutePose = 1u << 31u;
const uint resetDetailAffine = 1u << 30u;
const uint slotCenter = 1u << 29u;
const uint slotAngles = 1u << 28u;
const uint slotScale = 1u << 27u;
const uint slotExtra = 1u << 26u;
const uint slotOffsetMask = (1u << 26u) - 1u;
const uint noSlot = slotOffsetMask;

void savePair(uint p, vec2 v) {
    saved[p] = floatBitsToUint(v.x);
    saved[p+1u] = floatBitsToUint(v.y);
}
vec2 loadPair(uint p) {
    return uintBitsToFloat(uvec2(saved[p], saved[p+1u]));
}

// Native checkpoint loads remove the previous Area Rotate contribution.
float withoutArea(float value, float delta) {
    precise float v = value - delta;
    return delta != 0.0 && abs(v) <= 4.76837158203125e-7 * max(1.0, abs(delta)) ? 0.0 : v;
}

void main() {
    uint i = gl_GlobalInvocationID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x * gl_WorkGroupSize.x;
    // Practice rebuilds the separate batch in the next section walk.
    // Its original activation order no longer describes the new attachments.
    if (u_mode != 1u && i < u_ranges.x) {
        uint slot = ((u_count + 127u) >> 7u) + 4u * i;
        arrival[slot] = 0u;
        arrival[slot + 1u] = 0u;
    }
    uint positions = u_ranges.y;
    if (i < positions) {
        uint dst = u_clockBase - 2u * (positions - i);
        if (u_mode == 1u) savePair(dst, offsets[u_count + i]);
        else offsets[u_count + i] = u_mode == 2u ? loadPair(dst) : vec2(0.0);
    }
    if (i < u_clocks) {
        uvec2 task = clocks[i];
        uint index = task.x & 0x7fffffffu;
        // Continuously rotating children restart from their tag, even on restore.
        bool restart = (task.x & 0x80000000u) != 0u;
        if (u_mode == 1u) {
            if (!restart) saved[u_clockBase+i] = animation[index];
        } else if (restart) {
            animation[index] = task.y;
        }
        // Stock retains the last synced frame and displayed opacity across both
        // normal retries and Practice checkpoint restores (CheckpointObject does
        // not save EnhancedGameObject's synced frame cursor or sprite opacity).
    }
    if (i >= u_count) return;

    ResetSeed seed = initial[i];
    uint p = seed.route & slotOffsetMask;
    bool anchored = (seed.route & absolutePose) != 0u;
    bool hasCenter = (seed.route & slotCenter) != 0u;
    bool hasAngles = (seed.route & slotAngles) != 0u;
    bool hasScale = (seed.route & slotScale) != 0u;
    bool hasExtra = (seed.route & slotExtra) != 0u;
    bool restore = u_mode == 2u && p != noSlot;
    if (u_mode == 1u && p == noSlot) return;

    GpuSprite s = sprites[i];
    bool separateY = (s.flags & 8192u) != 0u;
    bool rotating = s.radius == -9.0 || s.radius == -13.0;
    bool synced = s.radius == -10.0;
    uint journal = s.blendAndOpacity & journalAreaRotateFlags;
    // Group Scale dirties the texture rect on load. Without it the saved
    // scale pair can hold the last bounds until the center is restored.
    bool retainsBounds = retainsAreaScaleBounds(s);
    bool saveBounds = retainsBounds && !anchored && (s.flags & 1024u) == 0u;
    if (u_mode == 1u) {
        // Store only the mutable pose fields selected for this sprite's slot mask.
        saved[p] = s.cachedColor;
        saved[p+1u] = (s.colorChannel & mirrorMask) | (s.baseColorAndVariance & activeBit);
        uint cur = p + 2u;
        if (hasCenter) {
            uvec2 x = unpackDouble2x32(s.liveCenter.x);
            uvec2 y = unpackDouble2x32(s.liveCenter.y);
            saved[cur] = x.x;
            saved[cur+1u] = x.y;
            saved[cur+2u] = y.x;
            saved[cur+3u] = y.y;
            cur += 4u;
        }
        if (hasAngles || hasScale) {
            precise vec2 shift = hasScale ? offsets[i] : vec2(0.0);
            precise vec2 rotation = s.rotationOffset;
            precise vec2 angle = vec2(s.liveAngle, s.boundsFactorOrAngles.x);
            if (journal == journalAreaScaleFlag && (s.colorChannel & linkedScaleAxes) != 0u) {
                bool scalable = (s.flags & 1024u) != 0u;
                vec2 delta = scalable ? s.childCross : shift;
                rotation.x = withoutArea(rotation.x, delta.x);
                rotation.y = withoutArea(rotation.y, delta.y);
                if (scalable) shift -= s.local23.zw;
                else shift = vec2(0.0);
            } else if (journal == journalAreaScaleFlag) shift -= s.local23.zw;
            if (journal == journalAreaRotateFlags) {
                // Pivot Scale decomposes both axes independently. A tiny
                // residual on either axis is part of the checkpoint pose.
                if ((s.flags & (1u << 30u)) != 0u) rotation -= vec2(s.local23.w);
                else {
                    rotation.x = withoutArea(rotation.x, s.local23.w);
                    rotation.y = withoutArea(rotation.y, s.local23.w);
                }
            }
            if (hasAngles) {
                if (!anchored && !rotating && !synced && !retainsAreaOrigin(s) &&
                    (journal == journalAreaRotateFlags || any(notEqual(angle, seed.angles)) ||
                     any(notEqual(rotation, seed.rotationOffset)))) {
                    angle.x = seed.baseAngles.x + rotation.x;
                    if (separateY) angle.y = seed.baseAngles.y + rotation.y;
                }
                savePair(cur, angle);
                savePair(cur+2u, rotation);
                cur += 4u;
            }
            if (hasScale) {
                // Unanchored journaled scale restores from shift, freeing its
                // scale pair for the cached activation bounds.
                savePair(cur, saveBounds ? s.stockTextureSize : s.scale);
                savePair(cur+2u, shift);
                cur += 4u;
            }
        }
        if (hasExtra) {
            saved[cur] = s.beforeAreaColor;
            saved[cur+1u] = floatBitsToUint(s.boundsFactorOrAngles.y);
        }
        return;
    }

    bvec2 resetScale = notEqual(s.scale, seed.scale);
    precise vec2 scale = mix(seed.scale, seed.rounded, resetScale);
    vec2 angle = seed.angles;
    vec2 rotation = seed.rotationOffset;
    vec2 shift = vec2(0.0);
    dvec2 center = seed.center;
    uint bits = 0u;
    uint cachedColor = seed.color;
    uint beforeArea = seed.beforeArea;
    vec2 savedBoundsScale = scale;
    if (restore) {
        cachedColor = saved[p];
        bits = saved[p+1u];
        uint cur = p + 2u;
        if (hasCenter) {
            center = dvec2(packDouble2x32(uvec2(saved[cur], saved[cur+1u])),
                           packDouble2x32(uvec2(saved[cur+2u], saved[cur+3u])));
            cur += 4u;
        }
        if (hasAngles) {
            angle = loadPair(cur);
            rotation = loadPair(cur+2u);
            cur += 4u;
        }
        if (hasScale) {
            savedBoundsScale = loadPair(cur);
            vec2 savedShift = loadPair(cur+2u);
            if (!anchored && ((s.flags & 1024u) != 0u || journal == journalAreaScaleFlag)) {
                shift = savedShift;
                scale = mix(scale, scale + shift, notEqual(shift, vec2(0.0)));
            } else {
                scale = mix(scale, savedBoundsScale, notEqual(savedBoundsScale, seed.scale));
            }
            cur += 4u;
        }
        if (hasExtra) {
            beforeArea = saved[cur];
        }
    }

    // A position-only change preserves Cocos' last rounded translation.
    if ((s.flags & 64u) != 0u) {
        vec2 signedScale = mix(scale, -scale, notEqual(uvec2(s.baseColorAndVariance) &
            uvec2(1u << 30u, 1u << 31u), uvec2(0u)));
        // Loading a checkpoint can keep a moving detail attached. In that
        // case Cocos changes only its position and retains the rounded
        // translation. A previously detached detail needs fresh axes even
        // when the checkpoint restores its active bit before the next draw.
        bool rebuildDetail = (seed.route & resetDetailAffine) != 0u;
        bool movingDetail = (s.flags & detailSprite) != 0u && (s.blendAndOpacity & rebuildOnActivationFlag) != 0u;
        bool screenSpace = ((s.flags >> 16u) & 127u) == 127u;
        if (restore && (bits & activeBit) != 0u && movingDetail && !screenSpace && !synced && s.radius != -12.0) {
            rebuildDetail = (s.baseColorAndVariance & activeBit) == 0u;
        }
        // resetObject forces a Cocos setter on each changed base scale.
        // An offscreen Scale can dirty the affine even when the last drawn
        // scale still matches the reset pose.
        // Removing a checkpoint's linked Area scale dirties the child's
        // affine, even if the restored base equals the last drawn scale.
        bool resetLinked = restore && journal == journalAreaScaleFlag &&
            (s.colorChannel & linkedScaleAxes) != 0u && any(notEqual(savedBoundsScale, seed.scale));
        bool reusable = !rebuildDetail && !resetLinked && !any(resetScale) && s.cachedAngle == seed.angles.x &&
            (!separateY || s.boundsFactorOrAngles.y == seed.angles.y) &&
            all(equal(s.cachedScale, signedScale)) &&
            (u_mode == 0u || (angle.x == seed.angles.x && (!separateY || angle.y == seed.angles.y)
                              && all(equal(scale, seed.scale))));
        if (!reusable) {
            sprites[i].cachedAngle = uintBitsToFloat(0x7fc00000u);
            sprites[i].cachedScale = seed.cachedScale;
        }
    }
    if (rotating) {
        rotation.x = 0.0;
        sprites[i].boundsFactorOrAngles.y = angle.y;
    }
    // Synced sprites keep their last displayed frame cursor (or 0 before first visit)
    // across both normal retries and Practice checkpoint restores, matching Stock.
    if (journal == journalAreaScaleFlag) sprites[i].local23.zw = vec2(0.0);
    if (journal == journalAreaRotateFlags) sprites[i].local23.w = 0.0;
    if (journal == journalAreaScaleFlag && (s.colorChannel & linkedScaleAxes) != 0u && (s.flags & 1024u) != 0u)
        sprites[i].childCross = vec2(0.0);
    offsets[i] = shift;
    sprites[i].liveCenter = center;
    sprites[i].liveAngle = angle.x;
    sprites[i].boundsFactorOrAngles.x = angle.y;
    // Restoring a displaced dynamic object dirties GD's texture rectangle.
    // Its first visit measures the reset axes before Area runs again.
    if (retainsBounds) {
        bool reuse = restore && saveBounds && all(equal(center, seed.center));
        sprites[i].stockTextureSize = reuse ? savedBoundsScale : scale;
    }
    sprites[i].scale = scale;
    sprites[i].rotationOffset = rotation;
    // GD updates the fade margin only when the transformed width exceeds
    // one block. A smaller reset pose keeps the previous visibility visit's
    // margin until the next wide visit, even across checkpoint restores.
    const uint fadeRoutes = (1u << 29u) | 32768u; // ordinary edge fade or Enter affine
    if ((s.flags & fadeRoutes) == 0u) sprites[i].positionOffset.x = seed.margin;
    sprites[i].flags = s.flags & ~enterSides;
    sprites[i].latchedEnterMode = 0;
    sprites[i].baseColorAndVariance = (s.baseColorAndVariance & ~activeBit) | (bits & activeBit);
    sprites[i].colorChannel = (s.colorChannel & ~(mirrorMask | previousAreaVisit)) | (bits & mirrorMask);
    sprites[i].cachedColor = cachedColor;
    sprites[i].beforeAreaColor = beforeArea;
    // The low opacity bytes in blendAndOpacity survive a native reset.
}
)GLSL";

}
