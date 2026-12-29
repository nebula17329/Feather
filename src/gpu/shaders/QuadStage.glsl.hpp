

#pragma once

#include <string>

namespace gdopti::gpu::shaders {

inline void appendQuadMain(std::string& source, bool fp32) {
    source += R"GLSL(
#if defined(GDOPTI_ROTATING_DECORATIONS) || defined(GDOPTI_SYNCED_ATLAS)
uint animationSlot(GpuSprite sp) {
    // With a scale journal, the clock shares the start Y slot only
    // for equal axes or fixed axes that never need a rotation reset.
    return uint((sp.blendAndOpacity & journalAreaRotateFlags) == journalAreaScaleFlag
        ? sp.local23.y : sp.local23.z);
}
#endif
void main() {
    uint tid = gl_LocalInvocationID.x;
    uint command = u_chunkOffset + gl_WorkGroupID.x;
    uvec2 chunk = b_chunks[command];
    if ((chunk.y & 0x80000000u) != 0u) {
        uint count = chunk.y & 0x7fffffffu;
        if (tid == 0u) b_cmds[command] = DrawCmd(count, 1u, 0u, int(u_stockOffset + chunk.x * 4u), 0u);
        return;
    }
    bool premultiplied = (chunk.x & 0x80000000u) != 0u;
    bool cullAdditiveBlack = (chunk.x & 0x20000000u) != 0u;
    uint chunkStart = chunk.x & 0x1fffffffu;
    uint chunkEnd = chunk.y;
    uint spriteIdx = chunkStart + tid;
    bool inRange = spriteIdx < chunkEnd;
#ifdef GDOPTI_SCREEN_FLIP
    // The transition also shifts UI positions, but only world objects flip axes.
    const bool screenFlip = u_screenFlip.x != 0.0;
    const int mirrorAction = int(u_screenFlip.w);
#else
    const bool screenFlip = false;
#endif

    bool visible = false;
    GpuSprite sp;
    vec2 q0 = vec2(0.0);
    vec2 q1 = vec2(0.0);
    vec2 q2 = vec2(0.0);
    vec2 q3 = vec2(0.0);
    uint rgba = 0u;

#ifdef GDOPTI_ARRIVAL
    bool ordered = (chunk.x & 0x40000000u) != 0u;
    bool attached = false;
#endif
    if (inRange && !skipOffscreenSprite(spriteIdx)) {
        sp = b_sprites[spriteIdx];
#ifdef GDOPTI_UI
        bool screenSpace = ((sp.flags >> 16u) & 127u) == 127u;
#else
        const bool screenSpace = false;
#endif
        const uint pendingHeldFrame = 1u << 25u;
        const uint replayFlags = sp.colorChannel & (ownKeyframeAxes | pendingHeldFrame | previousAreaVisit);
        sp.colorChannel &= ~(ownKeyframeAxes | pendingHeldFrame | previousAreaVisit);
#ifdef GDOPTI_SCREEN_FLIP
        uint mirrorFlips = (sp.colorChannel >> 27u) & 3u;
        sp.colorChannel &= ~(3u << 27u);
#endif
#ifdef GDOPTI_POTATO_MODE
        // Intrinsic opacity is positive in stock. Its sign tags decorative quads
        // without changing the shared sprite layout or transform journal.
        bool potatoDecoration = sp.intrinsicOpacity < 0.0;
        sp.intrinsicOpacity = abs(sp.intrinsicOpacity);
#endif
        GroupState st = b_groups[sp.comboIndex];
        const bool retainsPivotAxes = (sp.baseColorAndVariance & retainScaleAxes) != 0u;
        uint blendMode = (sp.flags >> 1u) & 3u;
        bool blendOk = blendMode == 0u || b_blending[(sp.blendAndOpacity >> 20u) & 2047u] == blendMode - 1u;
#ifdef GDOPTI_DUAL_BLEND
        if (blendMode == 3u) {
            uint mainBit = b_blending[(sp.blendAndOpacity >> 20u) & 2047u];
            uint detailBit = b_blending[(sp.blendAndOpacity >> 2u) & 2047u];
            blendOk = (mainBit | (detailBit << 1u)) == ((sp.blendAndOpacity >> 13u) & 3u);
        }
#endif
        bool outside = false;
        bool audioScale = false;
#ifdef GDOPTI_AUDIO_SCALE
        audioScale = (sp.baseColorAndVariance & (1u << 22u)) != 0u;
#endif
        bool scalable = (sp.flags & 1024u) != 0u;
        bool areaGeometry = false;
        bool areaScale = false;
#ifdef GDOPTI_AREA
        areaGeometry = st.areaGeometryCount != 0u;
        areaScale = (st.areaModes & areaScaleBit) != 0u;
        uint varianceIndex = (sp.baseColorAndVariance >> 11u) & 2047u;
        if (areaGeometry && st.visible != 0u) evaluateAreaGeometry(sp, st, varianceIndex, (replayFlags & previousAreaVisit) != 0u);
#endif
        bool pendingBounds = (replayFlags & pendingHeldFrame) != 0u;
#ifdef GDOPTI_SPECIAL_BOUNDS
        pendingBounds = pendingBounds || (scalable && (sp.flags & 512u) != 0u && sp.radius <= -4.0);
#endif
        uint enterChannel = 0u;
        bool exactEdgeFade = false;
        float edgeMargin = sp.positionOffset.x;
#if defined(GDOPTI_ENTER) || defined(GDOPTI_ORDINARY_EDGE_FADE)
        exactEdgeFade = (sp.flags & (1u << 29u)) != 0u;
#endif
        vec2 enterPosition = vec2(sp.liveCenter);
        float enterOpacity = 1.0;
#ifdef GDOPTI_ENTER
        enterChannel = screenSpace ? 0u : (sp.flags >> 16u) & 127u;
        if ((u_shaderFlags.x & sfAreaFadeChannel) != 0u && exactEdgeFade) enterChannel = 0u;
#endif
        if (!screenSpace && !screenFlip && (sp.flags & 64u) != 0u && !scalable && !areaGeometry && !audioScale &&
            !areaScale && sp.radius >= 0.0 && (sp.flags & enterAffine) == 0u) {
            vec2 center = vec2(sp.liveCenter);
            // Test a conservative bound before computing any rotated corners.
            vec2 padding = vec2(sp.radius) + abs(center) * 0.000001;
            outside = any(greaterThan(center - padding, u_viewRect.zw)) ||
                      any(lessThan(center + padding, u_viewRect.xy));
        }
        bool fixedOpacity = false;
#ifdef GDOPTI_SPRITE_TREES
        fixedOpacity = sp.baseOpacity < 0.0;
#endif
        bool drawCandidate = !pendingBounds && blendOk && st.visible != 0u && (st.opacity > 0.0 || fixedOpacity);
        bool updateCache = false;
        bool drawCached = false;
        const uint wasActive = 1u << 29u;
#ifdef GDOPTI_BOUNDS_AUDIT
        vec4 auditedBounds = vec4(0.0);
#endif
        const bool exactReplay = (sp.flags & 64u) != 0u;
)GLSL";
    source += fp32 ? "        const ivec2 section = ivec2(max(vec2(sp.liveCenter), vec2(0.0)) * u_sectionFactor);\n"
                   : "        const ivec2 section = ivec2(max(sp.liveCenter, dvec2(0.0LF)) * dvec2(u_sectionFactor));\n";
    source += R"GLSL(        const bool inSections = screenSpace || !outsideSections(section);
        if (!exactReplay && sp.comboIndex == 0u) {
            // The baked quad can extend beyond the object bounds GD uses to activate it.
            const bool inStockView = inSections && ((sp.flags & 256u) != 0u || (
                all(lessThanEqual(sp.stockUnrotatedSize, u_stockView.zw)) &&
                all(greaterThanEqual(sp.stockUnrotatedSize + sp.stockTextureSize, u_stockView.xy))));
            drawCandidate = drawCandidate && inStockView;
#ifdef GDOPTI_ARRIVAL
            attached = inStockView;
#endif
            updateCache = exactEdgeFade && inStockView;
        }
        if (!pendingBounds && exactReplay && st.visible != 0u) {
            // GD's active-object scan uses the gameplay camera and texture rect.
#ifdef GDOPTI_AREA
            // A disabled or off-section object can lose its Area delta
            // before Stock measures the dirty texture rect.
            if (isnan(sp.stockTextureSize.x) && retainsAreaScaleBounds(sp)) {
                sp.stockTextureSize = sp.scale;
                if (inSections) b_sprites[spriteIdx].stockTextureSize = sp.scale;
            }
#endif
            vec2 size = sp.stockTextureSize;
            bool customScaleBounds = (scalable || areaScale) && (sp.flags & 512u) != 0u;
            bool customRotatingBounds = sp.radius == -7.0 || sp.radius == -8.0;
            bool fixedCustomBounds = sp.radius == -13.0 || sp.radius == -14.0;
            if ((u_shaderFlags.x & sfMovingAreaOrigin) != 0u)
                fixedCustomBounds = fixedCustomBounds || (sp.radius == -18.0 && sp.positionOffset.x == 0.0);
            bool retainRect = (u_shaderFlags.x & sfRetainedAreaRects) != 0u && sp.radius <= -15.0 && sp.radius >= -17.0;
            if (retainRect && sp.radius <= -16.0) customRotatingBounds = true;
            if (customScaleBounds || customRotatingBounds) {
                // GameObject::getObjectRect applies the hitbox multipliers after scaling the dimensions.
                bool signedBounds = (u_shaderFlags.x & sfSignedCustomBounds) != 0u;
                precise vec2 scaledSize = (sp.stockUnrotatedSize *
                    ((signedBounds && customScaleBounds) ? sp.scale : abs(sp.scale))) * sp.stockTextureSize;
                if ((u_shaderFlags.x & sfRetainedAreaRects) != 0u && retainsAreaOrigin(sp)) {
                    scaledSize = sp.stockUnrotatedSize * (signedBounds ? sp.stockTextureSize : abs(sp.stockTextureSize));
                }
                // Custom bounds use the same last displayed angle as
                // texture bounds, including an unscaled Enter rotation.
                float boundsAngle = activationAngle(sp, replayFlags);
                float angle = abs(boundsAngle);
                bool initiallySwapped = sp.radius == 1.0 || sp.radius == -2.0 || sp.radius == -8.0 ||
                    ((u_shaderFlags.x & sfRetainedAreaRects) != 0u && sp.radius == -17.0);
                bool swapAxes = boundsAngle == sp.startAngle ? initiallySwapped : angle == 90.0 || angle == 270.0;
                size = swapAxes ? scaledSize.yx : scaledSize;
            } else if (scalable || areaScale || (sp.flags & 512u) == 0u) {
                vec2 unrotated = sp.stockUnrotatedSize;
                if (scalable || areaScale) {
                    vec2 boundsScale = retainsAreaScaleBounds(sp) ? sp.stockTextureSize : sp.scale;
                    // getObjectTextureRect skips multiplication at unit scale.
                    // A collapsed axis contributes zero, even for diagonal bounds.
                    unrotated *= abs(boundsScale);
                }
                float boundsAngle = activationAngle(sp, replayFlags);
                if (scalable || areaScale || boundsAngle != sp.startAngle) {
                    float angle = abs(boundsAngle);
                    precise float sizeSquared = unrotated.x * unrotated.x + unrotated.y * unrotated.y;
                    size = angle == 90.0 || angle == 270.0 ? unrotated.yx :
                        angle == 0.0 || angle == 180.0 ? unrotated : vec2(sqrt(sizeSquared));
                }
            }
            precise vec2 minimum = fixedCustomBounds ? sp.stockUnrotatedSize :
)GLSL";
    source += fp32 ? "                vec2(sp.liveCenter) - 0.5 * size;\n"
                   : R"GLSL(                (customScaleBounds || customRotatingBounds) ? vec2(sp.liveCenter) - 0.5 * size :
                vec2(sp.liveCenter - dvec2(0.5 * size));
)GLSL";
    source += R"GLSL(            if ((u_shaderFlags.x & sfRetainedAreaRects) != 0u) {
                if (retainRect) {
                    // getObjectTextureRect only consumes its dirty bit during
                    // the section scan, after the last physics step.
                    if (!isnan(sp.positionOffset.x)) minimum = sp.positionOffset;
                    else if (inSections) b_sprites[spriteIdx].positionOffset = minimum;
                } else if (retainsAreaOrigin(sp)) {
                    if (!isnan(sp.rotationOffset.x)) minimum = sp.rotationOffset;
                    else if (inSections) b_sprites[spriteIdx].rotationOffset = minimum;
                }
            }
#ifdef GDOPTI_SPECIAL_BOUNDS
            if (customScaleBounds && sp.radius < 0.0) {
                precise vec2 center = vec2(sp.liveCenter);
                center += sp.childCross;
                if (sp.radius == -3.0) {
                    vec4 bounds = orientedBounds(sp, center);
                    minimum = bounds.xy;
                    size = bounds.zw;
                } else {
                    minimum = center - 0.5 * size;
                }
            }
#endif
            if ((u_shaderFlags.x & sfSignedCustomBounds) != 0u && customScaleBounds) size = max(size, vec2(0.0));
            precise vec2 maximum = minimum + size;
#ifdef GDOPTI_BOUNDS_AUDIT
            auditedBounds = vec4(minimum, size);
#endif
            updateCache = ((u_shaderFlags.x & sfLinkedVisibility) != 0u && st.visible == 2u) ||
                (inSections && ((sp.flags & 256u) != 0u || (
                all(lessThanEqual(minimum, screenSpace ? u_screenSize : u_stockView.zw)) &&
                all(greaterThanEqual(maximum, screenSpace ? vec2(0.0) : u_stockView.xy)))));
#if defined(GDOPTI_ENTER) || defined(GDOPTI_ORDINARY_EDGE_FADE)
            // Custom Area rectangles change activation, independently of
            // the texture width that supplies the Enter fade margin.
            // The bounds query that latches a wide margin runs during
            // GD's section walk. Scale can continue changing offscreen
            // after the last visited pose, including before a restart.
            if (inSections && (exactEdgeFade || (sp.flags & enterAffine) != 0u) &&
                (scalable || areaScale) && !customScaleBounds && size.x > 30.0) {
                sp.positionOffset.x = size.x * 0.5 - 15.0;
                b_sprites[spriteIdx].positionOffset.x = sp.positionOffset.x;
                edgeMargin = sp.positionOffset.x;
            }
            bool retainAreaMargin = false;
#ifdef GDOPTI_AREA_POSITION
            retainAreaMargin = (st.areaModes & (1u << 29u)) != 0u;
#endif
            // A rotated texture wider than one block writes the margin.
            // Both direct and linked Area Rotate can visit a narrow pose
            // later. A narrow query leaves the last wide margin intact.
            if (inSections && (sp.flags & enterAffine) != 0u && !scalable && !areaScale &&
                !customRotatingBounds && (sp.flags & (256u | 512u)) == 0u &&
                (retainAreaMargin || size.x != sp.stockTextureSize.x ||
                 (size.x > 30.0 && sp.positionOffset.x != size.x * 0.5 - 15.0))) {
                if (size.x > 30.0) {
                    sp.positionOffset.x = size.x * 0.5 - 15.0;
                    b_sprites[spriteIdx].positionOffset.x = sp.positionOffset.x;
                }
            }
            if (inSections && exactEdgeFade && (!areaGeometry || (st.areaModes & 2u) != 0u || sp.positionOffset.y != 0.0) &&
                !scalable && !areaScale && !customRotatingBounds && (sp.flags & (256u | 512u)) == 0u &&
                (size.x != sp.stockTextureSize.x ||
                 (size.x > 30.0 && sp.positionOffset.x != size.x * 0.5 - 15.0))) {
                // Rotating the texture rect also changes GD's fade margin.
                // A wide rotation updates the margin for subsequent visits
                // at the original narrow bounds, including a Practice reset.
                edgeMargin = max(size.x * 0.5 - 15.0, 0.0);
                if (edgeMargin > 0.0 && (!areaGeometry || (st.areaModes & 2u) != 0u)) b_sprites[spriteIdx].positionOffset.x = edgeMargin;
            }
#endif
        }
        if (!pendingBounds && exactReplay) {
            // A Move queues native deactivation outside the previous sections.
            // Entering the new section range cancels removal even if the
            // visibility pass skips refreshing the quad after a Toggle.
            drawCached = !screenSpace && !updateCache && inSections && (sp.baseColorAndVariance & wasActive) != 0u &&
                any(notEqual(vec2(sp.liveCenter), sp.cachedPosition)) &&
                (any(lessThan(section, u_previousSections.xy)) ||
                 any(greaterThan(section, u_previousSections.zw)));
            drawCandidate = drawCached || (drawCandidate && updateCache);
        }
        if ((st.areaModes & sampledActivation) != 0u) {
            updateCache = (st.areaModes & sampledAffine) != 0u;
            drawCandidate = updateCache && blendOk && st.visible != 0u && (st.opacity > 0.0 || fixedOpacity);
            drawCached = false;
        }
#ifdef GDOPTI_BOUNDS_AUDIT
        if (!pendingBounds && scalable && sp.radius < 0.0 && (sp.flags & 512u) != 0u) {
            uint widthBits = floatBitsToUint(abs(auditedBounds.z));
            auditedBounds.z = uintBitsToFloat(widthBits | (updateCache ? 0u : 0x80000000u));
            b_sprites[spriteIdx].childTransform = auditedBounds;
        }
#endif
        drawCandidate = drawCandidate && (!outside || drawCached);
        bool priorActive = (sp.baseColorAndVariance & wasActive) != 0u;
        bool activeNow = updateCache || drawCached;
#ifdef GDOPTI_ARRIVAL
        if (ordered && !drawCached) {
            // Attachment is a visibility event, independent of alpha,
            // shader clipping and whether a quad survives render culling.
            attached = blendOk && st.visible != 0u && (attached || updateCache);
            uint stamp = arrivalAddress(spriteIdx);
            uint previous = b_arrival[stamp];
            if (attached && previous == 0u) {
                b_arrival[stamp] = u_arrivalPass;
                b_arrival[stamp + 1u] = (uint(section.x) << 16u) | uint(section.y);
            } else if (!attached && previous != 0u) b_arrival[stamp] = 0u;
        }
#endif
        if (activeNow != priorActive) {
            b_sprites[spriteIdx].baseColorAndVariance =
                (sp.baseColorAndVariance & ~wasActive) | (activeNow ? wasActive : 0u);
        }
        bool customEnterScale = false;
        bool enterChangedAxes = false;
        float enterRotation = 0.0;
        vec2 scale = sp.scale;
        bool separateColor = (sp.colorChannel & (1u << 31u)) != 0u;
        vec3 enterColor = vec3(0.0);
#if defined(GDOPTI_ENTER) || defined(GDOPTI_ORDINARY_EDGE_FADE)
        uint previousFlags = sp.flags;
        int savedMode = sp.latchedEnterMode;
        bool pendingScale = savedMode >= deferredGroupScale;
        if (pendingScale) sp.latchedEnterMode -= deferredGroupScale;
        int previousEnterMode = sp.latchedEnterMode;
        if (!activeNow && (exactReplay || exactEdgeFade)) {
            rememberEnterSide(sp, false, false);
            // A Toggle releases Enter state but does not call the scale setter.
            sp.latchedEnterMode = 0;
        }
#ifdef GDOPTI_ENTER
        if (enterChannel != 0u && (st.areaModes & sampledActivation) == 0u &&
            (updateCache || (drawCandidate && (sp.flags & 64u) == 0u))) {
            vec4 col = b_colors[separateColor ? (sp.baseColorAndVariance & 2047u) : sp.colorChannel];
            enterColor = (sp.flags & 2048u) != 0u ? vec3(0.0) : round(col.rgb * 255.0);
            evaluateEnter(sp, spriteIdx, enterChannel - 1u, enterPosition, enterOpacity, enterRotation, scale, enterColor, separateColor, customEnterScale, enterChangedAxes);
            // Custom Enter and the edge/reset paths issue display setters.
            if (customEnterScale || sp.latchedEnterMode != previousEnterMode ||
                (sp.flags & (enterRightSide | enterLeftSide)) != 0u) pendingScale = false;
            bool writesAngle = (sp.blendAndOpacity & enterResetsAngleFlag) != 0u ||
                keepsEnterRotation(sp, enterChannel - 1u);
            if (writesAngle) {
                b_sprites[spriteIdx].liveAngle = sp.liveAngle;
                if ((sp.flags & 8192u) != 0u) b_sprites[spriteIdx].boundsFactorOrAngles.x = sp.boundsFactorOrAngles.x;
            }
        }
#endif
        if (sp.flags != previousFlags) b_sprites[spriteIdx].flags = sp.flags;
        if (pendingScale) sp.latchedEnterMode += deferredGroupScale;
        if (sp.latchedEnterMode != savedMode) b_sprites[spriteIdx].latchedEnterMode = sp.latchedEnterMode;
#endif
        bool pulseChangedAxes = false;
        // Classic Enter writes its temporary scale before the pulse.
        // Custom Enter instead owns both axes, including its settled visit.
        // Neither displayed scale feeds the next group transform.
#ifdef GDOPTI_AUDIO_SCALE
        if (audioScale) {
            vec2 limits = sp.local23.zw;
            bool customAudio = (sp.baseColorAndVariance & (1u << 23u)) != 0u;
            bool orb = !customAudio && sp.local01.w == -1.0;
            if (!customAudio) sp.local01.w = sp.local01.y;
#ifdef GDOPTI_SPRITE_TREES
            if (customAudio) {
                limits = b_spriteTreeSteps[uint(sp.local01.w)].axes.xy;
                sp.local01.w = sp.local01.y;
            }
#endif
            if (u_audioPulse.y == 0.0) {
                // The opening atlas has a resolved scale before the first visibility update.
                scale = sp.cachedScale;
            } else {
                precise float pulse = u_audioPulse.x;
                if (customAudio) {
                    // PlayLayer subtracts the pulse floor before applying the authored range.
                    pulse = (limits.y - limits.x) * (pulse - 0.1) + limits.x;
                }
                precise vec2 pulsedScale = pulse * sp.scale;
                if (orb) pulsedScale = min(pulse + 0.3, 1.2) * sp.scale;
                // Area and Group Scale restore a unit multiplier before
                // the pulse. RingObject::setRScale caps that input at 1.2,
                // so a saturated pulse can leave both axes untouched.
                if ((st.areaModes & 7u) != 0u || scalable) {
                    vec2 restored = orb ? 1.2 * sp.scale : sp.scale;
                    pulseChangedAxes = any(notEqual(pulsedScale, restored));
                }
                if (!customEnterScale) scale = pulsedScale;
                else pulseChangedAxes = pulseChangedAxes || any(notEqual(pulsedScale, scale));
            }
        }
#endif
        if (drawCandidate || updateCache) {
#ifdef GDOPTI_SYNCED_ATLAS
            if (sp.radius == -10.0 || sp.radius == -12.0) {
                bool sparse = sp.radius == -12.0;
                uint animation = animationSlot(sp);
                uint frameState = sparse ? b_animationState[animation + 2u] : floatBitsToUint(sp.boundsFactorOrAngles.y);
                int frame = int(frameState & 65535u) - 1;
                // GD evaluates the animation before applying this visit's opacity.
                uint opacity = atomicAdd(b_animationState[sparse ? b_animationState[animation] : animation], 0u);
                bool hadOpacity = (((opacity >> 4u) == u_syncedVisit ? opacity >> 2u : opacity) & 3u) != 0u;
                if (updateCache && u_syncedClock.y != 0.0 && (frame < 0 || hadOpacity)) {
                    float phase = sparse ? uintBitsToFloat(b_animationState[animation + 3u]) : sp.rotationOffset.x;
                    float period = sparse ? uintBitsToFloat(b_animationState[animation + 4u]) : sp.rotationOffset.y;
                    precise float localTime = u_syncedClock.x + phase;
)GLSL";
    source += fp32 ? "                    precise float cycles = localTime / period;\n"
                   : "                    precise float cycles = float(double(localTime) / double(period));\n";
    source += R"GLSL(                    int frameCount = int((frameState >> 16u) & 32767u);
                    frame = int(max(floor(cycles), 0.0)) % frameCount;
                    if ((frameState & (1u << 31u)) != 0u) frame = frameCount - frame - 1;
                    frameState = (frameState & 0xffff0000u) | uint(frame + 1);
                    if (sparse) b_animationState[animation + 2u] = frameState;
                    else b_sprites[spriteIdx].boundsFactorOrAngles.y = uintBitsToFloat(frameState);
                }
                if (frame >= 0) {
                    uint first = sparse ? b_animationState[animation + 1u] : uint(sp.boundsFactorOrAngles.x);
                    SyncedAtlasFrame frameData = b_syncedFrames[first + uint(frame)];
                    sp.local01 = vec4(frameData.rect.xy, frameData.rect.zy);
                    sp.local23.x = frameData.rect.w;
                    sp.uv01 = frameData.uv01;
                    sp.uv23 = frameData.uv23;
                }
            }
#endif
            // Native decomposes geometry using the raw scale, then applies authored flips to the sprite.
            // The opening cache already includes both authored flips.
#ifdef GDOPTI_AUDIO_SCALE
            if (!audioScale || u_audioPulse.y != 0.0)
#endif
            scale *= vec2((sp.baseColorAndVariance & (1u << 30u)) != 0u ? -1.0 : 1.0,
                          (sp.baseColorAndVariance & (1u << 31u)) != 0u ? -1.0 : 1.0);
            mat2 pmat = mat2(st.posMat01.xy, st.posMat01.zw);
            // A rotate trigger can move the center without turning the sprite.
            mat2 rmat = (sp.flags & 8u) != 0u ? mat2(1.0)
                : mat2(st.rotMat01.xy, st.rotMat01.zw);
            if (sp.comboIndex == 0u && (sp.flags & 64u) == 0u) {
                q0 = sp.local01.xy;
                q1 = sp.local01.zw;
                q2 = sp.local23.xy;
                q3 = sp.local23.zw;
)GLSL";
}

inline constexpr const char* kSampledAffineReplay = R"GLSL(            } else if ((st.areaModes & sampledAffine) != 0u) {
                precise vec2 a = pmat[0];
                precise vec2 b = pmat[1];
                precise vec2 origin = st.posOffset;
                if ((sp.flags & 128u) != 0u) {
                    origin = (a * sp.childTransform.z + b * sp.childTransform.w) + origin;
                    precise vec2 childA = a * sp.childTransform.x + b * sp.childCross.x;
                    precise vec2 childB = a * sp.childCross.y + b * sp.childTransform.y;
                    a = childA;
                    b = childB;
                }
                q0 = stockCorner(sp.local01.xy, a, b, origin);
                q1 = stockCorner(sp.local01.zw, a, b, origin);
                q2 = stockCorner(vec2(sp.local01.z, sp.local23.x), a, b, origin);
                q3 = stockCorner(vec2(sp.local01.x, sp.local23.x), a, b, origin);
)GLSL";

inline void appendQuadTail(std::string& source, bool fp32, bool frameExtrapolation = false) {
    source += R"GLSL(            } else if ((sp.flags & 64u) != 0u) {
                bool independentAngles = (sp.flags & 8192u) != 0u;
                precise float angle = sp.liveAngle;
                precise float angleY = sp.boundsFactorOrAngles.x;
                if (enterRotation != 0.0) {
                    angle += enterRotation;
                    angleY += enterRotation;
                }
#ifdef GDOPTI_SCREEN_FLIP
                // Enter can change the axes before screenFlipObject restores
                // last frame's angles. The intervening setter dirties Cocos.
                const bool mirrorDirty = !screenSpace && mirrorAction != 0 && updateCache &&
                    (angle != sp.cachedAngle || (independentAngles && angleY != sp.boundsFactorOrAngles.y));
                if (!screenSpace && mirrorAction != 0 && updateCache) {
                    const float absAngle = abs(angle);
                    const uint axis = absAngle == 90.0 || absAngle == 270.0 ? 2u : 1u;
                    uint nextFlips = mirrorFlips;
                    if (mirrorAction == 1) nextFlips |= axis;
                    else if (mirrorAction == 2) nextFlips = 0u;
                    else nextFlips &= ~axis;
                    if (nextFlips != mirrorFlips) {
                        mirrorFlips = nextFlips;
                        b_sprites[spriteIdx].colorChannel = sp.colorChannel | replayFlags | (mirrorFlips << 27u);
                    }
                    if (mirrorAction == 2 || int(absAngle) % 90 != 0) {
                        angle = (mirrorAction == 1 || mirrorAction == 4) ? -sp.startAngle : sp.startAngle;
                        angleY = angle;
                        b_sprites[spriteIdx].liveAngle = angle;
                        if (independentAngles) b_sprites[spriteIdx].boundsFactorOrAngles.x = angle;
                    }
                }
                if ((mirrorFlips & 1u) != 0u) scale.x = -scale.x;
                if ((mirrorFlips & 2u) != 0u) scale.y = -scale.y;
#endif
                // Move can leave the Cocos position latched while Rotate
                // changes its axes and invalidates the old affine.
                const bool retainAxes = drawCached && ((sp.flags & enterAffine) != 0u || screenFlip);
                bool deferred = false;
#ifdef GDOPTI_AREA
                if ((u_shaderFlags.x & sfDeferAreaAxes) != 0u) {
                    // A hidden physics tick updates Area without calling its
                    // display setters. A later Enter visit can still write axes.
                    deferred = areaGeometry && priorActive && (replayFlags & previousAreaVisit) != 0u &&
                        (st.areaModes & 6u) != 0u && b_area[0].z != 0.0 && !customEnterScale;
                    bool writesScale = audioScale;
#ifdef GDOPTI_CLASSIC_ENTER
                    // A settled full visit only updates position. On the edge
                    // Classic sets both scales, even for a unit multiplier.
                    writesScale = writesScale || (enterChannel != 0u && updateCache &&
                        (previousEnterMode != classicScaleSettled || sp.latchedEnterMode != classicScaleSettled));
#endif
                    if (deferred && !writesScale) scale = sp.cachedScale;
                }
#endif
                if (retainAxes || deferred) {
                    angle = sp.cachedAngle;
                    angleY = sp.boundsFactorOrAngles.y;
                }
                bool deferredScale = scalable && !areaScale && !audioScale &&
                    sp.latchedEnterMode >= deferredGroupScale;
                if (retainAxes || deferredScale || (drawCached && audioScale)) {
                    scale = sp.cachedScale;
                }
                vec2 scX = replaySinCos(angle, true);
                vec2 scY = independentAngles ? replaySinCos(angleY, true) : scX;
                precise vec2 a = scY.yx * scale.x;
                precise vec2 b = vec2(-scX.x, scX.y) * scale.y;
                vec2 anchor = sp.startCenter;
                precise vec2 offset = vec2((-anchor.x * scY.y) * scale.x - (-anchor.y * scX.x) * scale.y,
                                         (-anchor.y * scX.y) * scale.y - (anchor.x * scY.x) * scale.x);
                precise vec2 position = enterPosition;
#ifdef GDOPTI_SCREEN_FLIP
                if (screenFlip) {
                    precise float relativeX = position.x - u_screenFlip.y;
                    position.x += (u_screenFlip.z - (relativeX + relativeX)) * u_screenFlip.x;
                }
#endif
                if (drawCached) position = sp.cachedPosition;
                else if (u_visibilityOnly != 1) position += st.posOffset;
)GLSL";
    if (frameExtrapolation) {
        source += R"GLSL(                const bool skipExtrapCacheWrite = u_visibilityOnly != 1 &&
                    (any(notEqual(st.posOffset, vec2(0.0))) || (st.areaModes & (1u << 28u)) != 0u);
)GLSL";
    }
    source += R"GLSL(                precise vec2 translation = position + offset;
                if (!audioScale && (sp.blendAndOpacity & journalAreaScaleFlag) == 0u &&
                    sp.radius != -10.0 && sp.radius != -11.0 && sp.radius != -12.0 &&
                    any(notEqual(sp.local23.zw, vec2(0.0)))) {
                    // Cocos concatenates the shear, then translates by the negative anchor.
                    precise vec2 skewA = a + b * sp.local23.w;
                    precise vec2 skewB = a * sp.local23.z + b;
                    a = skewA;
                    b = skewB;
                    translation = (a * -anchor.x + position) + b * -anchor.y;
                }
                // Cocos adds the rounded position delta to the cached affine
                // when only translation changes.
                bool rebuildAreaDetail = false;
#ifdef GDOPTI_AREA
                // A separately batched detail can attach with a fresh affine
                // while the root still carries its previous translation.
                rebuildAreaDetail = !priorActive && updateCache && (st.areaModes & areaFadeBit) != 0u &&
                    (sp.flags & (detailSprite | 128u | (1u << 31u))) == detailSprite;
#endif
                bool rebuildOnActivation = !priorActive && updateCache &&
                    (sp.blendAndOpacity & rebuildOnActivationFlag) != 0u;
#ifdef GDOPTI_STRICT_PIVOT_AFFINE
                // Reattachment by itself is a position-only write under Classic handoff.
                // Position-only updates keep a pivot's previous translation.
                // Group replay invalidates it when a setter changes the axes.
                rebuildOnActivation = (u_shaderFlags.x & sfClassicScaleHandoff) != 0u
                    ? false : (rebuildOnActivation && !retainsPivotAxes);
#elif defined(GDOPTI_POTATO_STRICT_GAMEPLAY)
                rebuildOnActivation = rebuildOnActivation &&
                    (potatoDecoration || abs(angle) == 90.0 || abs(angle) == 270.0);
#endif
                // GD's Area Rotate resets and reapplies its angle, dirtying the
                // affine even when the final displayed axes equal the cached axes.
                const bool rebuildAreaRotate = (sp.blendAndOpacity & journalAreaRotateFlags) == journalAreaRotateFlags &&
                    sp.local23.w != 0.0;
                // Area and Group Scale can restore the base between pulses.
                // Custom Enter can undo a pulse on the same visit. An
                // unchanged intermediate scale leaves the affine reusable.
                bool cacheValid = !(areaGeometry && enterChangedAxes) && !pulseChangedAxes &&
#ifdef GDOPTI_SCREEN_FLIP
                    !mirrorDirty &&
#endif
                    (((u_shaderFlags.x & (sfClassicScaleHandoff | sfInvalidateAffine)) == 0u) ||
                     !isnan(sp.cachedTranslation.x)) &&
                    !rebuildAreaDetail && !rebuildOnActivation && !rebuildAreaRotate &&
                    angle == sp.cachedAngle &&
                    (!independentAngles || angleY == sp.boundsFactorOrAngles.y) &&
                    all(equal(scale, sp.cachedScale));
                if (cacheValid) {
                    translation = drawCached ? sp.cachedTranslation :
                        sp.cachedTranslation + (position - sp.cachedPosition);
                }
                if (updateCache || drawCached) {
                    // Visibility-only pre-passes never call Cocos nodeToParentTransform().
                    // Updating cachedPosition/cachedTranslation there splits a position-only
                    // move across two float additions, drifting by 1 ULP from Stock's draw.
                    if (u_visibilityOnly == 1) {
                        if (!cacheValid) {
                            b_sprites[spriteIdx].cachedTranslation.x = uintBitsToFloat(0x7fc00000u);
                            b_sprites[spriteIdx].cachedAngle = angle;
                            if (independentAngles) b_sprites[spriteIdx].boundsFactorOrAngles.y = angleY;
                            b_sprites[spriteIdx].cachedScale = scale;
                        }
                    } else if (!cacheValid || any(notEqual(position, sp.cachedPosition))) {
)GLSL";
    if (frameExtrapolation) {
        source += R"GLSL(                        if (!skipExtrapCacheWrite) {
                            b_sprites[spriteIdx].cachedPosition = position;
                            b_sprites[spriteIdx].cachedTranslation = translation;
                            b_sprites[spriteIdx].cachedAngle = angle;
                            if (independentAngles) b_sprites[spriteIdx].boundsFactorOrAngles.y = angleY;
                            b_sprites[spriteIdx].cachedScale = scale;
                        }
)GLSL";
    } else {
        source += R"GLSL(                        b_sprites[spriteIdx].cachedPosition = position;
                        b_sprites[spriteIdx].cachedTranslation = translation;
                        b_sprites[spriteIdx].cachedAngle = angle;
                        if (independentAngles) b_sprites[spriteIdx].boundsFactorOrAngles.y = angleY;
                        b_sprites[spriteIdx].cachedScale = scale;
)GLSL";
    }
    source += R"GLSL(                    }
                }
)GLSL";
    if (frameExtrapolation) {
        source += R"GLSL(                if (!drawCached && u_visibilityOnly != 1 && (st.areaModes & (1u << 28u)) != 0u) {
                    if (st.rotMat01.x != 0.0 && (sp.flags & 8u) == 0u) {
                        angle += st.rotMat01.x;
                        angleY += st.rotMat01.x;
                    }
                    if (st.posMat01.x != 0.0 || st.posMat01.y != 0.0) {
                        scale *= vec2(1.0 + st.posMat01.x, 1.0 + st.posMat01.y);
                    }
                    if (st.rotMat01.w != 0.0) {
                        float cs = cos(st.rotMat01.w);
                        float sn = sin(st.rotMat01.w);
                        vec2 rel = position - st.rotMat01.yz;
                        position = st.rotMat01.yz + vec2(rel.x * cs - rel.y * sn, rel.x * sn + rel.y * cs);
                    }
                    if ((st.areaModes & (1u << 27u)) != 0u) {
                        position = st.posMat01.zw + (position - st.posMat01.zw) * vec2(1.0 + st.posMat01.x, 1.0 + st.posMat01.y);
                    }
                    scX = replaySinCos(angle, true);
                    scY = independentAngles ? replaySinCos(angleY, true) : scX;
                    a = scY.yx * scale.x;
                    b = vec2(-scX.x, scX.y) * scale.y;
                    offset = vec2((-anchor.x * scY.y) * scale.x - (-anchor.y * scX.x) * scale.y,
                                  (-anchor.y * scX.y) * scale.y - (anchor.x * scY.x) * scale.x);
                    translation = position + offset;
                    if (!audioScale && (sp.blendAndOpacity & journalAreaScaleFlag) == 0u &&
                        sp.radius != -10.0 && sp.radius != -11.0 && sp.radius != -12.0 &&
                        any(notEqual(sp.local23.zw, vec2(0.0)))) {
                        precise vec2 skewA = a + b * sp.local23.w;
                        precise vec2 skewB = a * sp.local23.z + b;
                        a = skewA;
                        b = skewB;
                        translation = (a * -anchor.x + position) + b * -anchor.y;
                    }
                }
)GLSL";
    }
    source += R"GLSL(#ifdef GDOPTI_SPRITE_TREES
                // An affine flag without the single-child flag selects a transform path.
                if ((sp.flags & ((1u << 31u) | 128u)) == (1u << 31u)) {
                    uint first = uint(sp.childTransform.x);
                    uint end = first + uint(sp.childTransform.y);
                    for (uint i = first; i < end; ++i) {
                        SpriteTreeTransform step = b_spriteTreeSteps[i];
                        translation = (a * step.translation.x + b * step.translation.y) + translation;
                        precise vec2 childA = a * step.axes.x + b * step.axes.y;
                        precise vec2 childB = a * step.axes.z + b * step.axes.w;
                        a = childA;
                        b = childB;
                    }
                }
#endif
                if ((sp.flags & 128u) != 0u) {
#ifdef GDOPTI_ROTATING_DECORATIONS
                    if (sp.radius == -9.0 || sp.radius == -11.0 || sp.radius == -13.0) {
                        // GD advances the clock only on visits, then rotates each child from its tag.
                        bool sparse = sp.radius == -11.0;
                        bool scaledClock = sparse && !audioScale &&
                            (sp.blendAndOpacity & journalAreaRotateFlags) == journalAreaScaleFlag;
                        uint animation = scaledClock ? uint(sp.local01.w) : animationSlot(sp);
                        if (scaledClock) sp.local01.w = sp.local01.y;
                        precise float childAngle = sparse ? uintBitsToFloat(b_animationState[animation + 1u]) : sp.boundsFactorOrAngles.y;
                        if (updateCache && u_rotationStep.y != 0.0 && (!sparse || blendOk)) {
                            float elapsedBefore = sparse ? uintBitsToFloat(b_animationState[animation + 2u]) : sp.rotationOffset.x;
                            float speed = sparse ? uintBitsToFloat(b_animationState[animation + 3u]) : sp.rotationOffset.y;
                            float tag = sparse ? uintBitsToFloat(b_animationState[animation]) : sp.boundsFactorOrAngles.x;
                            precise float elapsed = elapsedBefore + u_rotationStep.x;
                            childAngle = elapsed * speed + tag;
                            if (sparse) {
                                b_animationState[animation + 2u] = floatBitsToUint(elapsed);
                                b_animationState[animation + 1u] = floatBitsToUint(childAngle);
                            } else {
                                b_sprites[spriteIdx].rotationOffset.x = elapsed;
                                b_sprites[spriteIdx].boundsFactorOrAngles.y = childAngle;
                            }
                        }
)GLSL";
    if (frameExtrapolation) {
        source += R"GLSL(                        if (u_extrapSubTickSec != 0.0 && u_visibilityOnly != 1) {
                            float extrapSpeed = sparse ? uintBitsToFloat(b_animationState[animation + 3u]) : sp.rotationOffset.y;
                            childAngle += u_extrapSubTickSec * extrapSpeed;
                        }
)GLSL";
    }
    source += R"GLSL(                        vec2 childSinCos = replaySinCos(childAngle, true);
                        precise vec2 localA = childSinCos.yx * sp.childTransform.x;
                        precise vec2 localB = vec2(-childSinCos.x, childSinCos.y) * sp.childTransform.y;
                        precise vec2 childOffset = vec2(
                            (-sp.childCross.x * childSinCos.y) * sp.childTransform.x -
                                (-sp.childCross.y * childSinCos.x) * sp.childTransform.y,
                            (-sp.childCross.y * childSinCos.y) * sp.childTransform.y -
                                (sp.childCross.x * childSinCos.x) * sp.childTransform.x);
                        precise vec2 childPosition = sp.childTransform.zw + childOffset;
                        translation = (a * childPosition.x + b * childPosition.y) + translation;
                        precise vec2 childA = a * localA.x + b * localA.y;
                        precise vec2 childB = a * localB.x + b * localB.y;
                        a = childA;
                        b = childB;
#ifdef GDOPTI_SPRITE_TREES
                        if ((u_shaderFlags.x & sfRotatingDetail) != 0u &&
                            (sp.flags & (detailSprite | (1u << 31u))) == (detailSprite | (1u << 31u))) {
                            SpriteTreeTransform leaf = b_spriteTreeSteps[uint(sp.local01.w)];
                            sp.local01.w = sp.local01.y;
                            translation = (a * leaf.translation.x + b * leaf.translation.y) + translation;
                            precise vec2 leafA = a * leaf.axes.x + b * leaf.axes.y;
                            precise vec2 leafB = a * leaf.axes.z + b * leaf.axes.w;
                            a = leafA;
                            b = leafB;
                        }
#endif
                    } else
#endif
                    {
                        precise vec2 childTranslation = (a * sp.childTransform.z + b * sp.childTransform.w) + translation;
#ifdef GDOPTI_AFFINE_CHILDREN
                        if ((sp.flags & (1u << 31u)) != 0u) {
                            precise vec2 childA = a * sp.childTransform.x + b * sp.childCross.x;
                            precise vec2 childB = a * sp.childCross.y + b * sp.childTransform.y;
                            a = childA;
                            b = childB;
                        } else
#endif
                        {
                            a *= sp.childTransform.x;
                            b *= sp.childTransform.y;
                        }
                        translation = childTranslation;
                    }
                }
                q0 = stockCorner(sp.local01.xy, a, b, translation);
                q1 = stockCorner(sp.local01.zw, a, b, translation);
                q2 = stockCorner(vec2(sp.local01.z, sp.local23.x), a, b, translation);
                q3 = stockCorner(vec2(sp.local01.x, sp.local23.x), a, b, translation);
            } else {
                vec2 center = pmat * sp.startCenter + st.posOffset;
                if ((sp.flags & 16u) != 0u) {
                    center = vec2(sp.liveCenter);
                    float delta = radians(sp.startAngle - sp.liveAngle);
                    float cs = cos(delta);
                    float sn = sin(delta);
                    rmat = mat2(cs, sn, -sn, cs);
                }
                q0 = rmat * sp.local01.xy + center;
                q1 = rmat * sp.local01.zw + center;
                q2 = rmat * sp.local23.xy + center;
                q3 = rmat * sp.local23.zw + center;
            }

#ifdef GDOPTI_SCREEN_FLIP
            if (screenFlip && (sp.flags & 64u) == 0u) {
                precise float x = float(sp.liveCenter.x);
                precise float relativeX = x - u_screenFlip.y;
                precise float drawX = x + (u_screenFlip.z - (relativeX + relativeX)) * u_screenFlip.x;
                vec4 quadX = vec4(q0.x, q1.x, q2.x, q3.x);
                quadX = mirrorAction == 1 ? (x - quadX) + drawX : quadX + (drawX - x);
                q0.x = quadX.x;
                q1.x = quadX.y;
                q2.x = quadX.z;
                q3.x = quadX.w;
            }
#endif

            // Cocos can turn a quad into a triangle by moving corners along its vertical edges.
            if ((sp.flags & (collapseBottomLeft | collapseBottomRight | collapseTopRight | collapseTopLeft)) != 0u) {
#ifdef GDOPTI_SPRITE_TREES
                if ((u_shaderFlags.x & sfFractionalCorners) != 0u && (sp.flags & 128u) == 0u && sp.childTransform.w > 0.0) {
                    // Both endpoints read the original edge. Cocos subtracts
                    // from the top for a bottom cut and adds to the bottom for a top cut.
                    vec4 weights = b_spriteTreeSteps[uint(sp.childTransform.w) - 1u].axes;
                    precise vec2 left = q3 - q0;
                    precise vec2 right = q2 - q1;
                    precise vec2 bl = q3 - left * weights.x;
                    precise vec2 br = q2 - right * weights.y;
                    precise vec2 tr = q1 + right * weights.z;
                    precise vec2 tl = q0 + left * weights.w;
                    if ((sp.flags & collapseBottomLeft) != 0u) q0 = bl;
                    if ((sp.flags & collapseBottomRight) != 0u) q1 = br;
                    if ((sp.flags & collapseTopRight) != 0u) q2 = tr;
                    if ((sp.flags & collapseTopLeft) != 0u) q3 = tl;
                } else
#endif
                {
                    vec2 bottomLeft = q0;
                    vec2 bottomRight = q1;
                    if ((sp.flags & collapseBottomLeft) != 0u) q0 = q3;
                    if ((sp.flags & collapseBottomRight) != 0u) q1 = q2;
                    if ((sp.flags & collapseTopRight) != 0u) q2 = bottomRight;
                    if ((sp.flags & collapseTopLeft) != 0u) q3 = bottomLeft;
                }
            }
            vec2 aabbMin = min(min(q0, q1), min(q2, q3));
            vec2 aabbMax = max(max(q0, q1), max(q2, q3));

            bool intersectsView = screenSpace || (aabbMin.x <= u_viewRect.z && aabbMax.x >= u_viewRect.x &&
                aabbMin.y <= u_viewRect.w && aabbMax.y >= u_viewRect.y);
            bool trackedBlack = (sp.baseColorAndVariance & tracksBlackOpacity) != 0u;
            bool legacyBlack = (sp.baseColorAndVariance & legacyBlackFade) != 0u;
            bool refreshCachedFade = false;
#ifdef GDOPTI_AREA
            // A section jump can leave the old quad attached without a new
            // visibility visit. The later Area Fade pass still visits it.
            refreshCachedFade = drawCached && (st.areaModes & areaFadeBit) != 0u &&
                st.areaGeometryCount < st.areaCount &&
                (loadAreaStep(st.areaStart + st.areaGeometryCount).flags >> 8u) == 3u;
#endif
            const uint childLayout = detailSprite | 128u | (1u << 31u);
            if ((st.areaModes & sampledActivation) != 0u && (sp.flags & childLayout) == 0u) {
                // Native Area activates the root and can retain its vertex
                // color across a Pulse even when replay has the new channel RGB.
                uvec4 color = uvec4(st.rotMat01);
                rgba = color.r | (color.g << 8u) | (color.b << 16u) | (color.a << 24u);
                visible = drawCandidate && intersectsView && color.a != 0u;
            } else if ((drawCached && !refreshCachedFade)
#ifdef GDOPTI_AREA_FADE_STATE
                       || ((u_shaderFlags.x & sfAreaFadeState) != 0u && u_visibilityOnly == 0 &&
                           (st.areaModes & areaFadeBit) != 0u &&
                           st.areaGeometryCount < st.areaCount && (updateCache || drawCached))
#endif
                      ) {
                rgba = sp.cachedColor;
                visible = intersectsView && (rgba >> 24u) != 0u;
            } else
            if ((blendOk || (trackedBlack && !legacyBlack)) &&
                (updateCache || refreshCachedFade || (drawCandidate && intersectsView))) {
                bool fixedColor = false;
#if defined(GDOPTI_SPRITE_TREES) || defined(GDOPTI_CUSTOM_GLOW)
                fixedColor = (sp.colorChannel & (1u << 31u)) != 0u;
#endif
                bool backgroundGlow = false;
#ifdef GDOPTI_CUSTOM_GLOW
                backgroundGlow = (sp.colorChannel & (1u << 30u)) != 0u;
#endif
                bool separateColor = fixedColor || backgroundGlow;
                vec4 col = b_colors[separateColor ? (sp.baseColorAndVariance & 2047u) : sp.colorChannel];
                bool keepOpacity = false;
                float fade = enterOpacity;
#ifdef GDOPTI_ORDINARY_EDGE_FADE
                if (exactEdgeFade) {
                    float x = float(sp.liveCenter.x);
                    bool right = enterRight(sp.flags, x);
                    fade = ordinaryEdgeOpacity(x, right, edgeMargin);
                    bool fullOpacity = (sp.flags & 1u) != 0u;
                    // Only the center enters the side latch. The margin extends opacity alone.
                    float distanceToEdge = right ? u_enterCamera.y - x : x - u_enterCamera.x;
                    bool insideFade = distanceToEdge > 0.0 && distanceToEdge < 70.0;
#ifdef GDOPTI_ENTER
                    uint channel = (u_shaderFlags.x & sfAreaFadeChannel) != 0u ? ((sp.flags >> 16u) & 127u) : 0u;
                    if (channel != 0u) {
                        float mode = b_enter[2u * (channel - 1u) + (right ? 0u : 1u)].z;
                        fullOpacity = (fullOpacity && mode == -2.0) || mode == -14.0;
                        // Custom with motion disabled bypasses both setters.
                        // Preserve the last visibility byte before Area Fade.
                        keepOpacity = mode == -15.0;
                        float progress = ordinaryEdgeOpacity(x, right, 0.0);
                        bool retained = mode == -14.0 && sp.latchedEnterMode == -14;
                        bool latch = progress > 0.0 && (progress < 1.0 || retained);
                        if (!latch) sp.latchedEnterMode = 0;
                        else if ((sp.flags & (enterRightSide | enterLeftSide)) == 0u) sp.latchedEnterMode = int(mode);
                        b_sprites[spriteIdx].latchedEnterMode = sp.latchedEnterMode;
                        rememberEnterSide(sp, right, latch);
                    } else
#endif
                    rememberEnterSide(sp, right, insideFade);
                    b_sprites[spriteIdx].flags = sp.flags;
                    if (fullOpacity) fade = 1.0;
                }
#endif
                if (enterChannel == 0u && !exactEdgeFade && (sp.flags & 1u) == 0u) {
                    float centerX = 0.5 * (aabbMin.x + aabbMax.x);
                    fade = clamp(min(centerX - u_viewRect.x, u_viewRect.z - centerX) / 70.0, 0.0, 1.0);
                }
                float inputOpacity = float(uint(int(255.0 * fade)) & 255u);
                if ((u_shaderFlags.x & sfAreaFadeChannel) != 0u) {
                    if (keepOpacity) inputOpacity = float(sp.beforeAreaColor >> 24u);
                    else if (exactEdgeFade && updateCache && ((sp.flags >> 16u) & 127u) != 0u &&
                             (st.areaModes & areaFadeBit) == 0u && uint(inputOpacity) != (sp.beforeAreaColor >> 24u))
                        b_sprites[spriteIdx].beforeAreaColor = uint(inputOpacity) << 24u;
                }                vec3 colorBytes = (sp.flags & 2048u) != 0u ? vec3(0.0) : round(col.rgb * 255.0);
                if (separateColor) {
                    uint rgb = sp.colorChannel;
#ifdef GDOPTI_CUSTOM_GLOW
                    if (backgroundGlow) rgb = (rgb & (1u << 29u)) != 0u ? u_glowLightBackground : u_glowBackground;
#endif
                    colorBytes = vec3(rgb & 255u, (rgb >> 8u) & 255u, (rgb >> 16u) & 255u);
                }
#ifdef GDOPTI_ENTER
                if (enterChannel != 0u && !separateColor) colorBytes = enterColor;
#endif
#ifdef GDOPTI_AREA
                if (refreshCachedFade) {
                    uint color = sp.beforeAreaColor;
                    colorBytes = vec3(color & 255u, (color >> 8u) & 255u, (color >> 16u) & 255u);
                    inputOpacity = float(color >> 24u);
                } else if (updateCache && (st.areaModes & areaFadeBit) != 0u) {
                    uvec3 rgb = uvec3(colorBytes);
                    uint color = rgb.r | (rgb.g << 8u) | (rgb.b << 16u) | (uint(inputOpacity) << 24u);
                    if (color != sp.beforeAreaColor) b_sprites[spriteIdx].beforeAreaColor = color;
                }
#endif
                bool trackedGlow = (sp.baseColorAndVariance & cachesGlowOpacity) != 0u;
                bool advanceBlackState = u_visibilityOnly != 0;
                uint opacityMask = trackedGlow ? journalAreaScaleFlag - 1u : 3u;
                uint opacityState = sp.blendAndOpacity & opacityMask;
                uint nextOpacityState = opacityState;
                uint previousBlackState = trackedGlow ? opacityState >> 16u : opacityState;
                uint opacityBlackState = trackedGlow || (trackedBlack && !legacyBlack)
                    ? (advanceBlackState ? blackColorState(colorBytes, previousBlackState) : previousBlackState)
                    : untrackedBlackState;
#ifdef GDOPTI_SYNCED_ATLAS
                bool syncedFrame = sp.radius == -10.0 || sp.radius == -12.0;
#endif
                // GameObject::setChildColor alternates the black state on
                // each visit. The main sprite instead saturates at two.
                if (advanceBlackState && (sp.flags & detailSprite) != 0u && trackedBlack && all(equal(colorBytes, vec3(0.0))))
                    opacityBlackState = previousBlackState == 1u ? 2u : 1u;
                uint finalBlackState = opacityBlackState;
#ifdef GDOPTI_AREA
                bool keepCachedFadeRgba = false;
                if (st.areaGeometryCount < st.areaCount) {
                    float areaOpacity;
                    bool fadeApplied;
                    colorBytes = evaluateAreaVisuals(spriteIdx, st, vec2(sp.liveCenter), varianceIndex,
                                                    (sp.flags & detailSprite) != 0u, separateColor,
                                                    advanceBlackState && (updateCache || refreshCachedFade),
                                                    colorBytes, areaOpacity, fadeApplied, finalBlackState);
                    if (fadeApplied) {
                        // GD multiplies its saved byte, truncates to a signed int,
                        // then passes that int's low byte to its opacity setter.
                        precise float scaled = inputOpacity * areaOpacity;
                        inputOpacity = scaled >= -2147483648.0 && scaled < 2147483648.0
                            ? float(uint(int(scaled)) & 255u) : 0.0;
                    } else if (refreshCachedFade) {
                        keepCachedFadeRgba = true;
                    }
                }
#endif
                float channelAndGroupOpacity = col.a * st.opacity;
                float objectOpacity = floor(floor(inputOpacity * sp.intrinsicOpacity) * channelAndGroupOpacity);
                float displayOpacity = fixedOpacity ? -sp.baseOpacity - 1.0 : floor(objectOpacity * sp.baseOpacity);
                if (trackedGlow) {
                    // The native opacity setter only refreshes glow when its comparison
                    // against the current main opacity byte fails. Color changes alone
                    // can leave the old glow opacity after a black group Pulse.
                    uint mainByte = opacityState & 255u;
                    uint glowByte = (opacityState >> 8u) & 255u;
                    precise float nextMain = floor(inputOpacity * sp.intrinsicOpacity) * channelAndGroupOpacity;
                    if (opacityBlackState == 2u && b_blending[sp.baseColorAndVariance & 2047u] != 0u) nextMain = 0.0;
                    if (advanceBlackState && nextMain != float(mainByte)) {
                        mainByte = uint(int(nextMain)) & 255u;
                        glowByte = ((u_shaderFlags.x & sfBlackChildOpacity) != 0u && (sp.flags & 2048u) != 0u)
                            ? (uint(int(nextMain * sp.baseOpacity)) & 255u)
                            : (opacityBlackState == 2u ? 0u : uint(int(float(mainByte) * sp.baseOpacity)) & 255u);
                    }
                    nextOpacityState = mainByte | (glowByte << 8u) | (finalBlackState << 16u);
                    displayOpacity = float(glowByte);
                }
                if (trackedBlack) {
                    if (legacyBlack) {
                        if (all(equal(colorBytes, vec3(0.0))) || opacityState == 2u) displayOpacity = 0.0;
                    } else {
                        // Visibility sets opacity before Area Tint writes RGB and changes the color state.
                        nextOpacityState = finalBlackState;
                        if (opacityBlackState == 2u && b_blending[sp.baseColorAndVariance & 2047u] != 0u) displayOpacity = 0.0;
                    }
                }
                if (advanceBlackState && nextOpacityState != opacityState)
                    b_sprites[spriteIdx].blendAndOpacity = (sp.blendAndOpacity & ~opacityMask) | nextOpacityState;
                visible = drawCandidate && intersectsView && displayOpacity > 0.0;
                if (premultiplied) {
                    // An opacity byte divides in float: one reciprocal step with an
                    // exact FMA remainder gives float(double(i) / 255.0) for all 256
                    // bytes (checked on the CPU). Other values keep the double division.
                    float normalizedOpacity;
                    if (displayOpacity >= 0.0 && displayOpacity <= 255.0 && displayOpacity == floor(displayOpacity)) {
                        float reciprocal = uintBitsToFloat(0x3b808081u); // RN(1/255)
                        precise float quotient = displayOpacity * reciprocal;
                        precise float remainder = fma(-quotient, 255.0, displayOpacity);
                        normalizedOpacity = fma(remainder, reciprocal, quotient);
                    } else {
)GLSL";
    source += fp32 ? "                        normalizedOpacity = displayOpacity / 255.0;\n"
                   : "                        normalizedOpacity = float(double(displayOpacity) / 255.0LF);\n";
    source += R"GLSL(                    }
                    colorBytes = floor(colorBytes * normalizedOpacity);
                }
                uvec3 rgb = uvec3(colorBytes);
                rgba = rgb.r | (rgb.g << 8u) | (rgb.b << 16u) | (uint(displayOpacity) << 24u);
#ifdef GDOPTI_AREA
                if (keepCachedFadeRgba) {
                    rgba = sp.cachedColor;
                    visible = drawCandidate && intersectsView && (rgba >> 24u) != 0u;
                }
#endif
                uint cachedColor = blendOk ? rgba : 0u;
                if ((updateCache || refreshCachedFade) && cachedColor != sp.cachedColor) b_sprites[spriteIdx].cachedColor = cachedColor;
#ifdef GDOPTI_SYNCED_ATLAS
                if (syncedFrame && blendOk && updateCache && u_syncedClock.y != 0.0) {
                    uint opacityBit = (sp.flags & detailSprite) != 0u ? 2u : 1u;
                    uint animation = animationSlot(sp);
                    rememberSyncedOpacity(sp.radius == -12.0 ? b_animationState[animation] : animation, opacityBit, displayOpacity > 0.0);
                }
#endif
            } else if (updateCache && sp.cachedColor != 0u) {
                // This copy of a blend-routed sprite has no attached native quad.
                b_sprites[spriteIdx].cachedColor = 0u;
            }
        }
#ifdef GDOPTI_POTATO_MODE
        // Render-only cuts leave activation, cached opacity and effects intact.
        if (visible && potatoDecoration && u_visibilityOnly != 1) {
            visible = (rgba >> 24u) >= 32u;
            if (visible && u_potatoHalfViewport.x > 0.0) {
                vec2 p0 = potatoClipPosition(q0);
                vec2 p1 = potatoClipPosition(q1);
                vec2 p2 = potatoClipPosition(q2);
                vec2 p3 = potatoClipPosition(q3);
                vec2 low = min(min(p0, p1), min(p2, p3));
                vec2 high = max(max(p0, p1), max(p2, p3));
                vec2 size = (high - low) * u_potatoHalfViewport;
                visible = !all(lessThan(size, vec2(3.0))) &&
                    all(lessThanEqual(low, vec2(1.1))) && all(greaterThanEqual(high, vec2(-1.1)));
            }
        }
#endif
    }
#ifdef GDOPTI_ARRIVAL
    else if (ordered && inRange) b_arrival[arrivalAddress(spriteIdx)] = 0u;
#endif

    // The TimeWarp pre-pass updates sprite replay state without replacing
    // the vertices and commands used by the current draw.
    if (u_visibilityOnly == 1) return;
    // On non-shader levels, RGB=(0,0,0) on additive blending adds zero to every pixel.
    if (visible && cullAdditiveBlack && (rgba & 0x00ffffffu) == 0u) visible = false;
    uvec4 tightHull = uvec4(0xffffffffu);
    uint extraQuads = 0u;
#ifdef GDOPTI_OVERDRAW_PASS
    if (visible && u_tightQuadOffset != 0xffffffffu) {
        tightHull = floatBitsToUint(b_blockerRects[u_tightQuadOffset + spriteIdx]);
        if (tightHull.x != 0xffffffffu && tightHull.z != 0xffffffffu) {
            extraQuads = (tightHull.w != 0xffffffffu) ? 2u : 1u;
        }
    }
#endif
    if (tid < 4u) {
        s_visible[tid] = 0u;
#ifdef GDOPTI_OVERDRAW_PASS
        s_extraQuad1[tid] = 0u;
        s_extraQuad2[tid] = 0u;
#endif
    }
    barrier();
    uint word = tid >> 5u;
    uint bit = 1u << (tid & 31u);
    if (visible) {
        atomicOr(s_visible[word], bit);
#ifdef GDOPTI_OVERDRAW_PASS
        if (extraQuads >= 1u) atomicOr(s_extraQuad1[word], bit);
        if (extraQuads >= 2u) atomicOr(s_extraQuad2[word], bit);
#endif
    }
    barrier();

    uint chunkBaseQuad = chunkStart;
#ifdef GDOPTI_OVERDRAW_PASS
    if (u_tightQuadOffset != 0xffffffffu) {
        chunkBaseQuad = floatBitsToUint(b_blockerRects[u_quadOffsetBase + (chunkStart >> 2u)][chunkStart & 3u]);
    }
#endif
    uint chunkBaseVertex = chunkBaseQuad * 4u;

    if (visible) {
        // Count accepted lanes before this one to keep primitive submission
        // in the original order even when only part of the block is visible.
        uint maskBefore = bit - 1u;
        uint exclusive = uint(bitCount(s_visible[word] & maskBefore));
        for (uint i = 0u; i < word; ++i) exclusive += uint(bitCount(s_visible[i]));
#ifdef GDOPTI_OVERDRAW_PASS
        if (u_tightQuadOffset != 0xffffffffu) {
            exclusive += uint(bitCount(s_extraQuad1[word] & maskBefore)) +
                         uint(bitCount(s_extraQuad2[word] & maskBefore));
            for (uint i = 0u; i < word; ++i) {
                exclusive += uint(bitCount(s_extraQuad1[i])) + uint(bitCount(s_extraQuad2[i]));
            }
        }
#endif
        uint vBase = chunkBaseVertex + exclusive * 4u;
#ifdef GDOPTI_ARRIVAL
        if (ordered) b_arrival[arrivalAddress(chunkStart + exclusive) + 3u] = arrivalAddress(spriteIdx);
#endif
        vec2 t0 = sp.uv01.xy;
        vec2 t1 = sp.uv01.zw;
        vec2 t2 = sp.uv23.xy;
        vec2 t3 = sp.uv23.zw;

        float depthZ = 0.0;
#ifdef GDOPTI_OVERDRAW_PASS
        uvec2 occlusion = u_occlusionTable != 0xffffffffu ? b_chunks[u_occlusionTable + command] : uvec2(0u);
        uint depthOrder = occlusion.x + spriteIdx;
#ifdef GDOPTI_ARRIVAL
        // The final permutation is not yet known. Keep the depth band,
        // but never let one member hide another via a pre-sort blocker.
        if (ordered) occlusion.y &= ~2u;
#endif
        // Z changes only depth. The orthographic projection has no Z term in X, Y or W.
        if ((occlusion.y & 1u) != 0u) depthZ = occlusionDepth(depthOrder, 0u);
        if ((occlusion.y & 2u) != 0u && (rgba >> 24u) == 255u)
            emitBlocker(spriteIdx, depthOrder, q0, q1, q2, q3, t0, t1, t2, t3);
        if (tightHull.x != 0xffffffffu) {
            vec2 dqA = q1 - q0;
            vec2 dqB = q3 - q0;
            vec2 dtA = t1 - t0;
            vec2 dtB = t3 - t0;
            vec4 h01 = unpackUnorm4x8(tightHull.x);
            vec4 h23 = unpackUnorm4x8(tightHull.y);
            vec2 p0 = q0 + h01.x * dqA + h01.y * dqB;
            vec2 u0 = t0 + h01.x * dtA + h01.y * dtB;
            vec2 p1 = q0 + h01.z * dqA + h01.w * dqB;
            vec2 u1 = t0 + h01.z * dtA + h01.w * dtB;
            vec2 p2 = q0 + h23.x * dqA + h23.y * dqB;
            vec2 u2 = t0 + h23.x * dtA + h23.y * dtB;
            vec2 p3 = q0 + h23.z * dqA + h23.w * dqB;
            vec2 u3 = t0 + h23.z * dtA + h23.w * dtB;
            b_vertices[vBase + 0u] = GpuVertex(p3.x, p3.y, depthZ, rgba, u3);
            b_vertices[vBase + 1u] = GpuVertex(p0.x, p0.y, depthZ, rgba, u0);
            b_vertices[vBase + 2u] = GpuVertex(p2.x, p2.y, depthZ, rgba, u2);
            b_vertices[vBase + 3u] = GpuVertex(p1.x, p1.y, depthZ, rgba, u1);
            if (extraQuads >= 1u) {
                vec4 h45 = unpackUnorm4x8(tightHull.z);
                vec2 p4 = q0 + h45.x * dqA + h45.y * dqB;
                vec2 u4 = t0 + h45.x * dtA + h45.y * dtB;
                vec2 p5 = q0 + h45.z * dqA + h45.w * dqB;
                vec2 u5 = t0 + h45.z * dtA + h45.w * dtB;
                b_vertices[vBase + 4u] = GpuVertex(p5.x, p5.y, depthZ, rgba, u5);
                b_vertices[vBase + 5u] = GpuVertex(p0.x, p0.y, depthZ, rgba, u0);
                b_vertices[vBase + 6u] = GpuVertex(p4.x, p4.y, depthZ, rgba, u4);
                b_vertices[vBase + 7u] = GpuVertex(p3.x, p3.y, depthZ, rgba, u3);
                if (extraQuads >= 2u) {
                    vec4 h67 = unpackUnorm4x8(tightHull.w);
                    vec2 p6 = q0 + h67.x * dqA + h67.y * dqB;
                    vec2 u6 = t0 + h67.x * dtA + h67.y * dtB;
                    vec2 p7 = q0 + h67.z * dqA + h67.w * dqB;
                    vec2 u7 = t0 + h67.z * dtA + h67.w * dtB;
                    b_vertices[vBase + 8u] = GpuVertex(p7.x, p7.y, depthZ, rgba, u7);
                    b_vertices[vBase + 9u] = GpuVertex(p0.x, p0.y, depthZ, rgba, u0);
                    b_vertices[vBase + 10u] = GpuVertex(p6.x, p6.y, depthZ, rgba, u6);
                    b_vertices[vBase + 11u] = GpuVertex(p5.x, p5.y, depthZ, rgba, u5);
                }
            }
        } else
#endif
        {
            b_vertices[vBase + 0u] = GpuVertex(q3.x, q3.y, depthZ, rgba, t3);
            b_vertices[vBase + 1u] = GpuVertex(q0.x, q0.y, depthZ, rgba, t0);
            b_vertices[vBase + 2u] = GpuVertex(q2.x, q2.y, depthZ, rgba, t2);
            b_vertices[vBase + 3u] = GpuVertex(q1.x, q1.y, depthZ, rgba, t1);
        }
    }

    if (tid == 0u) {
        uint count = uint(bitCount(s_visible[0]) + bitCount(s_visible[1]) +
                          bitCount(s_visible[2]) + bitCount(s_visible[3]));
#ifdef GDOPTI_OVERDRAW_PASS
        if (u_tightQuadOffset != 0xffffffffu) {
            count += uint(bitCount(s_extraQuad1[0]) + bitCount(s_extraQuad1[1]) +
                          bitCount(s_extraQuad1[2]) + bitCount(s_extraQuad1[3]) +
                          bitCount(s_extraQuad2[0]) + bitCount(s_extraQuad2[1]) +
                          bitCount(s_extraQuad2[2]) + bitCount(s_extraQuad2[3]));
        }
#endif
        b_cmds[command] = DrawCmd(count * 6u, 1u, 0u, int(chunkBaseVertex),
#ifdef GDOPTI_ARRIVAL
            ordered ? chunkStart : 0u
#else
            0u
#endif
        );
    }
}
)GLSL";
}

}
