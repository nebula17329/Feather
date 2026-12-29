

#pragma once

#include <string>

namespace gdopti::gpu::shaders {

inline void appendCullStage(std::string& source, bool fp32) {
    source += R"GLSL(
bool outsideSections(ivec2 section) {
    return any(lessThan(section, u_sections.xy)) || any(greaterThan(section, u_sections.zw));
}

float activationAngle(GpuSprite sp, uint replayFlags) {
#ifdef GDOPTI_ENTER_ROTATION_STATE
    // Persistent Custom rotations share the displayed angle with the
    // journal. Group Rotate can replace it while a Toggle hides the sprite.
    if ((u_shaderFlags.x & sfEnterRotationState) != 0u) {
        uint channel = (sp.flags >> 16u) & 127u;
        if (channel != 0u && channel != 127u && keepsEnterRotation(sp, channel - 1u))
            return sp.liveAngle;
    }
#endif
    // Scaled Enter keeps the displayed angle in the journal. Group Scale
    // can rebuild it before this visit, even when the batch still has the
    // last drawn quad. Unscaled Enter uses the cached angle until an Area
    // visit restores the base axes.
    if ((sp.flags & (1024u | enterAffine)) == enterAffine && sp.positionOffset.y == 1.0 &&
        !isnan(sp.cachedAngle) && (replayFlags & previousAreaVisit) == 0u)
        return sp.cachedAngle;
    return sp.liveAngle;
}

bool skipOffscreenSprite(uint index) {
#ifdef GDOPTI_BOUNDS_AUDIT
    return false;
#else
    uint flags = b_sprites[index].flags;
#ifdef GDOPTI_UI
    if (((flags >> 16u) & 127u) == 127u) return false;
#endif
    uint combo = b_sprites[index].comboIndex;
    if ((u_shaderFlags.x & sfLinkedVisibility) != 0u && b_groups[combo].visible == 2u) return false;
    const uint areaModes = b_groups[combo].areaModes;
    if ((areaModes & sampledActivation) != 0u) return (areaModes & sampledAffine) == 0u;
    bool exactReplay = (flags & 64u) != 0u;
    if (exactReplay) {
#ifdef GDOPTI_AREA
        if (b_groups[combo].areaGeometryCount != 0u ||
            ((b_groups[combo].areaModes & areaScaleBit) != 0u && (flags & (enterAffine | (1u << 29u))) != 0u)) return false;
#endif
#if defined(GDOPTI_ENTER) || defined(GDOPTI_ORDINARY_EDGE_FADE)
        // These sprites can change their cached fade margin outside the active sections.
        if ((flags & 1024u) != 0u && (flags & (enterAffine | (1u << 29u))) != 0u) return false;
#endif
    } else if (combo != 0u) {
        return false;
    }
)GLSL";
    source += fp32 ? "    ivec2 section = ivec2(max(vec2(b_sprites[index].liveCenter), vec2(0.0)) * u_sectionFactor);\n"
                   : "    ivec2 section = ivec2(max(b_sprites[index].liveCenter, dvec2(0.0LF)) * dvec2(u_sectionFactor));\n";
    source += R"GLSL(    if (!outsideSections(section)) return false;

    // An off-section sprite cannot refresh or draw its cached quad. It can
    // still lose its active bit and its latched Enter side on deactivation.
    const uint wasActive = 1u << 29u;
    uint state = b_sprites[index].baseColorAndVariance;
    if ((state & wasActive) != 0u) b_sprites[index].baseColorAndVariance = state & ~wasActive;
#if defined(GDOPTI_ENTER) || defined(GDOPTI_ORDINARY_EDGE_FADE)
    const uint enterSide = enterRightSide | enterLeftSide;
    if ((exactReplay || (flags & (1u << 29u)) != 0u) &&
        ((flags & enterSide) != 0u || (state & wasActive) != 0u)) {
        b_sprites[index].flags = flags & ~enterSide;
        b_sprites[index].latchedEnterMode =
            b_sprites[index].latchedEnterMode >= deferredGroupScale ? deferredGroupScale : 0;
    }
#endif
    return true;
#endif
}
)GLSL";
}

}
