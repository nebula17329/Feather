#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRendererInternal.hpp"
#include <Geode/Geode.hpp>
#include "TriggerGraph.hpp"
#include <Geode/binding/GJSpriteColor.hpp>
using namespace geode::prelude;
namespace gdopti::gpu {

bool GpuStaticRenderer::acceptsEffects(GameObject& obj, const setup::TriggerGraph& graph, ComboKey& combo,
                                      EffectRejections* counts) const {

    using R = EffectRejections;
    const auto reject = [counts](size_t R::* field) {
        if (counts) ++(counts->*field);
        return false;
    };
    if (obj.m_groupCount < 0 || obj.m_groupCount > 10 || (obj.m_groupCount && !obj.m_groups))
        return reject(&R::group);
    const auto blocked = [&](int group) {
        if (counts) {
            if (auto it = graph.blockers.find(group); it != graph.blockers.end()) {
                const auto& cause = it->second;
                ++counts->ids[cause.id];
                counts->remapped += cause.remapped;
                counts->pivot += cause.pivot;
                counts->pivotTarget += cause.pivotTarget;
                counts->linked += cause.linked;
            } else ++counts->parent;
        }
        return reject(&R::unsupported);
    };
    const auto colorReject = [&](size_t R::* reason) {
        if (counts) ++(counts->*reason);
        return reject(&R::colorGroup);
    };
    if (obj.m_colorGroupCount < 0 || obj.m_colorGroupCount > 10) return colorReject(&R::colorCount);
    if (obj.m_colorGroupCount && (!obj.m_colorGroups || !layer_->m_effectManager))
        return colorReject(&R::colorMissing);
    bool colorAlphaOverlap = false;
    for (int i = 0; i < obj.m_colorGroupCount; ++i) {
        const int group = (*obj.m_colorGroups)[i];
        if (group <= 0 || group >= kOpacityGroupCount) return colorReject(&R::colorId);
        if (graph.unsupportedGroups.contains(0)) return colorReject(&R::colorBlocked);
        if (graph.unsupportedGroups.contains(group)) combo.live = true;
        if (layer_->m_groupParents.contains(group)) return colorReject(&R::colorParent);
        if (counts && graph.alphaGroups.contains(group)) colorAlphaOverlap = true;
    }
    if (counts && colorAlphaOverlap) ++counts->colorAlphaOverlap;

    if (obj.m_opacityGroupCount < 0 || obj.m_opacityGroupCount > 10 ||
        (obj.m_opacityGroupCount && (!obj.m_opacityGroups || !layer_->m_effectManager ||
         (obj.m_goEffectManager && obj.m_goEffectManager != layer_->m_effectManager))))
        return reject(&R::opacityGroup);
    for (int i = 0; i < obj.m_opacityGroupCount; ++i) {
        const int id = (*obj.m_opacityGroups)[i];
        if (id <= 0 || id >= kOpacityGroupCount || layer_->m_groupParents.contains(id))
            return reject(&R::opacityGroup);
        if (graph.unsupportedGroups.contains(0)) return blocked(0);
        if (graph.unsupportedGroups.contains(id)) combo.live = true;
        combo.opacity.ids[combo.opacity.count++] = short(id);
    }
    const auto validHsv = [](const GJSpriteColor* color, bool active) {
        if (!color) return !active;
        const auto& hsv = color->m_hsv;
        return (!active && !color->m_usesHSV) ||
               (std::abs(hsv.h) <= 360.f && std::isfinite(hsv.s) && std::isfinite(hsv.v));
    };
    if (!validHsv(obj.m_baseColor, obj.m_baseUsesHSV) || !validHsv(obj.m_detailColor, obj.m_detailUsesHSV))
        return reject(&R::hsv);
    if (!obj.m_isDontEnter && !obj.m_ignoreEnter && graph.nativeEnterChannels.contains(obj.m_enterChannel)) combo.live = true;
    if (obj.m_groupCount && graph.unsupportedGroups.contains(0)) return blocked(0);
    auto& key = combo.motion;
    bool rotate = false, scale = false;
    unsigned areaModes = 0;
    bool stacked = false, playerArea = false;
    for (int i = 0; i < obj.m_groupCount; ++i) {
        const int id = (*obj.m_groups)[i];
        if (id <= 0) return reject(&R::group);
        if (layer_->m_groupParents.contains(id)) return blocked(id);
        if (graph.unsupportedGroups.contains(id)) combo.live = true;
        if (auto it = graph.areaModes.find(id); it != graph.areaModes.end()) {
            playerArea |= graph.playerAreaMove.contains(id);
            if (graph.repeatedMove.contains(id) ||
                (areaModes & it->second & areaModeBit(GJAreaActionType::Move))) stacked = true;
            areaModes |= it->second;
            combo.area.ids[combo.area.count++] = short(id);
        }
        const bool turns = graph.rotatingGroups.contains(id), scales = graph.scaleGroups.contains(id);
        rotate |= turns;
        scale |= scales;
        if (turns || scales || graph.moveGroups.contains(id) || graph.toggleGroups.contains(id)) {
            if (size_t(id) >= layer_->m_groups.size() || !layer_->m_groups[id]) return reject(&R::group);
            key.ids[key.count++] = short(id);
        }
    }

    combo.live |= rotate || scale || obj.m_objectType != GameObjectType::Decoration;

    if (obj.m_objectID == 1888 && (areaModes & areaModeBit(GJAreaActionType::Tint))) combo.live = true;
    const bool enter = graph.usesEnter(obj, 0) || graph.usesEnter(obj, 1);

    if (enter && graph.classicEnterGeometry[obj.m_enterChannel]) {
        switch (obj.m_objectID) {
            case 144: case 204: case 206: case 459: case 694:
                combo.live = true;
                break;
        }
        if (graph.enterGeometry[obj.m_enterChannel] &&
            (obj.m_isDontFade || obj.m_intrinsicDontFade || std::fmod(obj.m_fRotationX, 90.f) != 0.f))
            combo.live = true;
    }
    if (enter && graph.randomEnterChannels[obj.m_enterChannel]) {
        const float pad = std::max(2048.f, layer_->m_cameraWidth * 2.f);
        if (obj.m_positionX + pad >= graph.firstRandom[obj.m_enterChannel] &&
            obj.m_positionX - pad <= graph.resetAfterRandom[obj.m_enterChannel]) combo.live = true;
    }

    if (stacked && (playerArea || key.count || (areaModes & kAreaAxes))) combo.live = true;
    if (!combo.live) {

        if ((areaModes || graph.usesEnter(obj, 0) || graph.usesEnter(obj, 1)) &&
            (obj.m_varianceIndex < 0 || size_t(obj.m_varianceIndex) + kLastEffectVarianceOffset >=
                layer_->m_varianceValues.size())) return reject(&R::group);
        const bool enterAxes = enter && graph.enterScale[obj.m_enterChannel];

        if ((areaModes & areaModeBit(GJAreaActionType::Rotate)) ||
            (enterAxes && graph.enterRotate[obj.m_enterChannel])) {
            const float angle = std::abs(obj.m_fRotationX);
            if (obj.m_useObjectRect || (angle != 0.f && angle != 90.f && angle != 180.f && angle != 270.f)) {
                combo.live = true;
            }
        }
        const bool independent = obj.m_fRotationX != obj.m_fRotationY;
        const bool changesAxes = enterAxes || (areaModes & kAreaAxes);

        if (independent && (changesAxes || (hasMirror_ && (obj.m_objectID == 211 ||
                std::fmod(std::abs(obj.m_fRotationX), 90.f) < 1.f)))) combo.live = true;
        if ((hasMirror_ || changesAxes) &&
            (obj.isIgnoreAnchorPointForPosition() || obj.getSkewX() || obj.getSkewY())) combo.live = true;
    }
    const auto end = key.ids.begin() + key.count;
    std::sort(key.ids.begin(), end);
    if (std::adjacent_find(key.ids.begin(), end) != end) return reject(&R::group);
    if (!combo.live && !key.count && (obj.m_isGroupDisabled || obj.m_isGroupDisabledTemp)) return reject(&R::disabled);
    return true;
}

}
#else
#include "SpriteClassifierInternal.hpp"

namespace gdopti::gpu {

using namespace setup;
using namespace classifier;
using namespace setup::group_flags;
using census::family;
using census::gate;
using census::keep;
using census::condition;

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::effects() {
    const auto& key = groups.key;
    linkedLists = objectRoute->links;
    linkedTargets = linkedLists.empty() ? nullptr : linkedLists.front().targets;
    const auto linkedModes = objectRoute->linkedModes;
    linkedTintTarget = linkedModes == areaModeBit(GJAreaActionType::Tint);
    groups.effects = objectRoute->effects;
    hasEnterTriggers = authoredEnter;

    const auto enter = resolveEnterStage({
        .obj = obj, .graph = &ctx.graph, .effects = groups.effects, .keyCapacity = key.ids.size(),
        .varianceValues = ctx.layer->m_varianceValues.size(), .childSprites = childSprites,
        .allowEnter = ctx.allowEnter, .authoredEnter = authoredEnter, .nativeEnter = nativeEnter,
        .gameplay = gameplay, .keepNativeObject = keepNativeObject, .nativeMotion = nativeMotion,
        .replaysClassicGeometry = replaysClassicGeometry,
        .easedClassicEnter = easedClassicEnter, .shadedDetail = shadedDetail,
        .blackChildren = blackChildren, .canBlend = canBlend,

        .animatedAxes = (rotatingDecoration && !audioScale) || syncedDecoration,
    });
    affectedEnter = enter.affectedEnter;
    const bool needsEnterAffine = enter.needsEnterAffine;
    stackedEnterScaleFade = enter.stackedEnterScaleFade;
    requiresEnterDetachment = enter.requiresEnterDetachment;
    usesEnterVariance = enter.usesEnterVariance;
    classicKeyframeScale = enter.classicKeyframeScale;
    journalScaledEnter = enter.scaledGeometry;
    usesEnter = enter.usesEnter;
    usesEnterAffine = enter.usesEnterAffine;
    const bool unsupportedEnter = enter.unsupportedEnter;
    shadedDetailNeedsDetachment = shadedDetail &&
        ((usesEnter && ctx.graph.enterTint[enterChannel]) || obj->m_isObjectBlack);
    const auto motionGroupCount = groups.motionCount;

    const auto& groupStage = objectRoute->groupStage;
    bool unsupportedEffect = groupStage.unsupportedEffect;
    usesScale = groupStage.usesScale;
    usesPivotScale = groupStage.usesPivotScale;
    usesReflectivePivotScale = groupStage.usesReflectivePivotScale;
    usesSelfPivotDivideScale = groupStage.usesSelfPivotDivideScale;
    const bool nativeScale = groupStage.nativeScale;
    if constexpr (Observe) {
        auto& r = audit->row();
        r.check(unsupportedEnter, gate("unsupported Enter"), family("Enter"));
        r.check(nativeScale, gate("native Scale"), family("Scale"));
        if (unsupportedEnter) r.enter = enterRejectionName(enter.rejection);
    }
    if (gameplay && ((usesScale && hasGroup(ScalesRelatively)) ||
        hasGroup(HasExpandedArea))) {
        if constexpr (Observe) {
            auto& r = audit->row();
            r.check(usesScale && hasGroup(ScalesRelatively), gate("relative gameplay"), family("Scale"));
            r.check(hasGroup(HasExpandedArea), gate("expanded gameplay"), family("Area"));
            r.block(usesScale && hasGroup(ScalesRelatively) ? "gameplay relative Scale" :
                "gameplay expanded Area", family("Gameplay"));
        }
        if (!registerLiveAtlasObject(obj, LiveDecoration::Effect))
            registerLiveFallback(obj, LiveDecoration::Effect);
        return false;
    }
    rotates = groupStage.rotates;

    const auto& area = objectRoute->area;
    usesArea = area.usesArea;
    requireAreaDetachment = hasGroup(DirectAreaOnly) &&
        (linkedLists.empty() || std::ranges::any_of(std::span(key.ids).first(key.count), [&](int group) {
            return ctx.graph.directAreaOnly.contains(group) &&
                std::ranges::none_of(linkedLists, [group](const auto& route) { return route.group == group; });
        }));
    bool nativeArea = objectRoute->nativeArea;
    routedDirectTarget = objectRoute->routedDirect;
    if constexpr (Observe) audit->row().check(nativeArea && !area.nativeAreaGroup, gate("routed tint mismatch"), family("Area"));
    if constexpr (Observe) audit->row().check(area.nativeAreaGroup, gate("native Area group"), family("Area"));
    ctx.stats.areaTriggerRejections += nativeArea;
    linkedArea = area.linkedAreaGroup || linkedTintTarget;
    usesAreaVariance = area.variance;
    objectAreaModes = area.modes;
    const bool keyframe = groupStage.keyframe;
    const bool advancedFollow = groupStage.advancedFollow;
    const bool followY = groupStage.followY;
    const bool dynamicRotate = groupStage.dynamicRotate;
    if (nativeScale) ++ctx.stats.rejectedScaleSettings;
    if (unsupportedEnter) {
        ++ctx.stats.rejectedEnter;
        if (!unsupportedEffect) ++ctx.stats.rejectedOnlyEnter;
        ctx.stats.randomEnterRejections += enterChannel < kEnterChannelCount && ctx.graph.randomEnterChannels[enterChannel];
        ++ctx.stats.stageAudit.enter[static_cast<size_t>(enter.rejection)];
        if (enter.rejection == EnterRejection::NativeChannel) {
            const auto reasons = ctx.graph.nativeEnterReasons[enterChannel];
            for (size_t bit = 0; bit < kNativeEnterReasonCount; ++bit)
                ctx.stats.stageAudit.nativeEnterChannel[bit] += (reasons >> bit) & 1u;
            ctx.stats.stageAudit.nativeEnterChannel[kNativeEnterReasonCount] += reasons == 0;
        }
    }
    unsupportedEffect |= unsupportedEnter;
    areaGeometry = area.geometric;
    areaTint = area.tint;
    if ((shadedDetail && unsupportedEnter) || (keepNativeObject && shadedDetailNeedsDetachment)) {
        if constexpr (Observe) audit->row().blockers |= family("Detail") | family("Color");
        useLiveLayout("shaded detail effects");
        return false;
    }
    areaRotate = area.rotate;
    areaScale = area.scale;
    const auto* motion = objectRoute->motion;
    motionArray = motion ? motion->array : nullptr;

    const bool singleFollow = motionGroupCount == 1 || (advancedFollow && keyframe &&
        std::ranges::count_if(std::span(key.ids).first(key.count), [&](int group) {
            return ctx.graph.advancedFollowGroups.contains(group);
        }) == 1);
    sharedMotion = nativeMotion && singleFollow && advancedFollow && !followY && !dynamicRotate &&
        motionArray && motion->sharedTranslation &&
        std::binary_search(key.ids.begin(), key.ids.begin() + key.count, motion->group);
    const bool keyframeRoute = keyframe && ctx.graph.scaleJournal && (!advancedFollow ? !motionArray : sharedMotion) &&
        !followY && !dynamicRotate;
    optimizedMove = objectRoute->optimized;

    const bool directKeyframeMove = area.move && !linkedTargets && !areaScale && !areaRotate;
    keyframeEnterReplay = keyframeRoute && usesEnterAffine && !keepNativeObject &&
        (!areaGeometry || linkedTargets || directKeyframeMove) && !nativeArea && !nativeScale &&
        (directKeyframeMove || (!ctx.graph.enterRotate[enterChannel] && !ctx.graph.enterScale[enterChannel])) &&
        !ctx.graph.mixedEnterOppositeStacks[enterChannel];
    replayKeyframe = keyframeRoute && (!usesEnterAffine || keyframeEnterReplay);
    const bool constrainedY = followY && !ctx.graph.constrainedFollowYGroups.empty() &&
        std::ranges::any_of(std::span(key.ids).first(key.count), [&](int group) {
            return ctx.graph.constrainedFollowYGroups.contains(group);
        });
    journalFollowY = followY && !constrainedY && !groups.repeatedGroups;
    sampleFollowY = followY && !keyframe && !advancedFollow && !dynamicRotate &&
        !nativeScale && !motionArray && (journalFollowY || (!rotates && !usesScale && !usesArea));

    sampleNativePose = dynamicRotate && !audioScale && !advancedFollow && !followY &&
        !nativeScale && !usesEnterAffine && !motionArray &&
        (!(usesScale || keyframe) || (!obj->m_isFlipX && !obj->m_isFlipY));

    const bool motionRoute = sampleNativePose || sampleFollowY || (keyframe ? replayKeyframe : sharedMotion);
    const bool incompatibleArea = nativeArea || (obj->m_hasAreaParent && !linkedTargets) ||
        (areaGeometry && (sampleNativePose || (!linkedTargets && (areaScale || areaRotate))));
    if (nativeMotion && (!motionRoute ||
        key.count == 0 || obj->m_groupCount > key.ids.size() ||
        incompatibleArea || obj->m_hasGroupParentsString ||
        obj->m_positionXOffset != 0.0f || obj->m_positionYOffset != 0.0f ||
        obj->m_scaleXOffset != 0.0f || obj->m_scaleYOffset != 0.0f ||
        obj->m_isScaleStick || obj->isIgnoreAnchorPointForPosition() ||
        obj->getSkewX() != 0.0f || obj->getSkewY() != 0.0f ||
        obj->m_rotationXOffset != 0.0f || obj->m_rotationYOffset != 0.0f ||
        obj->m_unk2A8 != 0.0f || obj->m_unk2B0 != 0.0f)) {
        if constexpr (Observe) {
            auto& r = audit->row();
            r.test(!motionRoute, condition("motion unsupported topology"));
            r.test(key.count == 0 || obj->m_groupCount > key.ids.size(), condition("motion group limit"));
            r.test(incompatibleArea, condition("motion Area"), family("Area"));
            r.test(obj->m_hasGroupParentsString, condition("motion parent"), family("GroupParent"));
            r.test(obj->m_positionXOffset || obj->m_positionYOffset || obj->m_scaleXOffset || obj->m_scaleYOffset ||
                   obj->m_rotationXOffset || obj->m_rotationYOffset, condition("motion offset"));
            r.test(obj->m_isScaleStick, condition("motion audio/stick"));
            r.test(obj->isIgnoreAnchorPointForPosition() || obj->getSkewX() || obj->getSkewY(), condition("motion anchor/skew"));
            r.test(obj->m_unk2A8 || obj->m_unk2B0, condition("motion extra transform"));
        }
        if constexpr (Observe) audit->row().block("motion topology", family("NativeMotion"));
        useLiveMotion();
        return false;
    }

    const bool compositeMotion = usesArea || (sampleFollowY && (usesScale || rotates)) ||
        (sampleNativePose && (usesScale || keyframe)) ||
        (sharedMotion && (keyframe || (usesSelfPivotDivideScale && !usesEnterAffine)));
    if (nativeMotion && compositeMotion) layoutFallback = LiveDecoration::MotionTarget;
    if (replayKeyframe || (sampleNativePose && keyframe)) {

        usesScale = true;
        usesPivotScale = true;
        usesReflectivePivotScale = true;
        rotates = true;
    }
    enterFadeUsesGroupScale = usesEnter && usesScale &&
        ctx.graph.enterFade[enterChannel] && !obj->m_ignoreFade;
    scaledEnterGeometry = journalScaledEnter || (usesEnter && usesScale && !replaysClassicGeometry &&
        ctx.graph.enterGeometry[enterChannel] && (!ctx.graph.enterRotate[enterChannel] || potatoDecoration) &&
        !keepNativeObject && !usesArea && !nativeMotion && (!rotates || potatoDecoration));

    const bool followEnter = sharedMotion && !keyframe && usesScale && usesEnterAffine &&
        !areaGeometry && !nativeArea && !nativeScale && !keepNativeObject &&
        !ctx.graph.enterRotate[enterChannel] && !ctx.graph.enterScale[enterChannel] &&
        !ctx.graph.mixedEnterOppositeStacks[enterChannel];
    if (renderer.shaderLevel_ && usesScale && usesEnterAffine && (replaysClassicGeometry || ctx.graph.enterGeometry[enterChannel]) &&
        !scaledEnterGeometry && !keyframeEnterReplay && !followEnter && (replaysClassicGeometry || ctx.graph.enterRotate[enterChannel] ||
            (usesArea && !ctx.graph.enterScale[enterChannel])) &&
        (usesPivotScale || usesArea || obj->m_useObjectRect || detailSprite || glowSprite || !childSprites.empty())) {

        if constexpr (Observe) audit->row().blockers |= family("Enter") | family("Scale");
        useLiveLayout("scaled Enter geometry");
        return false;
    }
    toggledShaderPivot = renderer.shaderLevel_ && usesScale && usesPivotScale && !replaysBasicEnter &&
        hasGroup(Toggles);
    const bool compatiblePivotAffine = !nativeMotion && !areaGeometry && !isDynBlend && !detailDynamicBlend &&
        !rootSkewed && !detailSkewed && !glowSkewed &&
        (!usesEnter || (!replaysClassicGeometry && !ctx.graph.enterGeometry[enterChannel]));

    rebuildPivotAffine = toggledShaderPivot && !obj->m_isUIObject && !detailSprite && !glowSprite && childSprites.empty() &&
        (compatiblePivotAffine || relaxedRounding);
    if (toggledShaderPivot && keepNativeObject) {
        ctx.stats.liveScaleReasons["toggled pivot native anchor"] += keepNativeObject;
        ctx.stats.liveScaleReasons["toggled pivot dynamic blend"] += isDynBlend;
        if constexpr (Observe) audit->row().blockers |= family("Scale") | family("Toggle");
        useLiveLayout("toggled shader pivot Scale");
        return false;
    }
    const bool ordinaryFade = !obj->m_isUIObject && !obj->m_isDontFade && (!obj->m_intrinsicDontFade || additiveBlockEdge);
    const bool needsAreaEdgeFade = usesArea && ordinaryFade && !usesEnter;

    const bool plainSolidGlow = type == GameObjectType::Solid && key.count == 0 && glowSprite &&
        !nestedGlow && !detailSprite && childSprites.empty();
    const bool expandsShaderFade = (renderer.shaderLevel_ || staticLayout || (gameplay && !plainSolidGlow)) &&
        !rotatingDecoration &&
        (!syncedDecoration || (!isDynBlend && !detailDynamicBlend && !independentBlend && !glowSprite &&
            !usesArea && !usesScale && !rotates));
    const bool staticFadeAxes = !gameplay && !nativeMotion && !rootSkewed &&
        ((key.count == 0 && !canBlend && !glowSprite) ||
         (expandsShaderFade && !usesArea && !usesScale && !rotates));
    const bool simpleAreaFadeLayout = !nestedGlow && childSprites.empty() &&
        (!detailSprite || (!gameplay && !canBlend && !detailHasTree));
    const bool visualAreaFade = needsAreaEdgeFade && !affectedEnter && !areaGeometry &&
        !nativeMotion && !gameplay && !obj->m_hasAreaParent && !hasEnterTriggers;
    const bool originalAreaEdgeFade = (simpleAreaFadeLayout || visualAreaFade) && !rotates;

    directAreaEdgeFade = !nativeMotion && !rotatingDecoration &&
        !syncedDecoration && !originalAreaEdgeFade;

    pivotScaleFade = usesPivotScale && !obj->m_useObjectRect && !obj->m_skipVisibilityCulling &&
        !glowSprite && !detailSprite && childSprites.empty() && !rootSkewed;
    exactAreaEdgeFade = needsAreaEdgeFade && !affectedEnter &&
        (originalAreaEdgeFade || directAreaEdgeFade) && !obj->m_ignoreFade && (!usesScale || pivotScaleFade);

    if (linkedArea && (!linkedTargets || groups.repeatedGroups)) {
        ++ctx.stats.liveAreaReasons["unresolved linked route"];
        if constexpr (Observe) audit->row().check(true, gate("unresolved linked route"), family("Area") | family("LinkedArea"));
        nativeArea = true;
    }
    const bool relaxArea = relaxedRounding && !gameplay && !nativeMotion && !linkedArea &&
        !detailSprite && !glowSprite && childSprites.empty();
    bool incompatibleBasicEnter = replaysBasicEnter && areaGeometry && !linkedArea;
    geometryModes = objectAreaModes & kAreaGeometry;
    const bool areaScaleOnly = geometryModes == areaModeBit(GJAreaActionType::Scale);
    noFadeOnly = replaysBasicEnter && ctx.graph.noFadeEnterChannels[enterChannel] &&
        !ctx.graph.defaultFadeEnterChannels[enterChannel] && !ctx.graph.enterNonTint[enterChannel] &&
        !ctx.graph.enterTint[enterChannel] && !ctx.graph.enterFade[enterChannel];

    const bool pivotScaleAreaRotate = usesPivotScale && areaRotate && !areaScale;

    const bool basicAreaRotate = replaysBasicEnter && usesEnter;
    const bool groupAndAreaRotate = areaRotate && !areaScale && !usesScale && !gameplay &&
        ((rotates && obj->m_canRotateFree) || basicAreaRotate);
    journalAreaRotate = (pivotScaleAreaRotate || groupAndAreaRotate) &&
        !nativeScale && !nativeArea && !linkedArea &&
        !nativeMotion && !rootSkewed && !glowSkewed && !detailSkewed &&
        !obj->m_isScaleStick && obj->m_startRotationX == rotationX && obj->m_startRotationY == rotationY &&
        obj->m_rotationXOffset == 0.0f && obj->m_rotationYOffset == 0.0f &&
        obj->m_unk2A8 == 0.0f && obj->m_unk2B0 == 0.0f;
    if (journalAreaRotate) incompatibleBasicEnter = false;

    const bool journalAreaBeforeEnter = (!rotates && (!usesScale || !replaysClassicGeometry)) ||
        (!usesScale && !replaysBasicEnter);

    const bool directPivotScale = usesPivotScale && !rotates && !areaRotate &&
        (!usesEnter || !replaysClassicGeometry);

    const bool fixedAnimationAxes = !rotates && !usesScale && !areaRotate && !obj->m_useObjectRect &&
        (rotationX == rotationY || (!ctx.graph.hasMirrorPortals &&
            (!usesEnter || !ctx.graph.enterRotate[enterChannel])));
    const bool canJournalAreaScale = areaScale && (!areaRotate || !usesScale) &&
        !linkedArea && !nativeArea &&
        !nativeMotion && (directPivotScale || (!usesReflectivePivotScale && (!rotates || !usesScale)) ||
            (obj->m_isUIObject && !areaRotate && usesPivotScale)) &&
        ((!rotatingDecoration && !syncedDecoration) || fixedAnimationAxes ||

            (rotatingDecoration && (directPivotScale || !usesScale) && !audioScale)) &&
        !rootSkewed && !glowSkewed && !detailSkewed && !obj->m_isScaleStick &&
        obj->m_scaleXOffset == 0.0f && obj->m_scaleYOffset == 0.0f &&
        obj->m_unk2A8 == 0.0f && obj->m_unk2B0 == 0.0f &&
        (!usesEnter || noFadeOnly || journalAreaBeforeEnter || (!replaysClassicGeometry && !ctx.graph.enterGeometry[enterChannel]));
    const bool relaxedPivotArea = relaxArea && usesPivotScale && !usesReflectivePivotScale &&
        (areaScaleOnly || geometryModes == areaModeBit(GJAreaActionType::Rotate));
    const bool canCombineBasicEnter = incompatibleBasicEnter && !ctx.graph.defaultFadeEnterChannels[enterChannel] &&
        !ctx.graph.enterNonTint[enterChannel] && !ctx.graph.enterTint[enterChannel] && !linkedArea &&
        (!usesScale || relaxedPivotArea) && !rotates;

    if (relaxArea && canCombineBasicEnter && areaScaleOnly && ctx.graph.noFadeEnterChannels[enterChannel]) {
        incompatibleBasicEnter = false;
    }
    areaMoveRotate = geometryModes ==
        (areaModeBit(GJAreaActionType::Move) | areaModeBit(GJAreaActionType::Rotate));
    if (relaxArea && canCombineBasicEnter && areaMoveRotate && ctx.graph.noFadeEnterChannels[enterChannel]) {
        incompatibleBasicEnter = false;
    }
    if (canCombineBasicEnter &&
        (geometryModes == areaModeBit(GJAreaActionType::Rotate) || (areaMoveRotate && !gameplay && !usesScale)) &&
        obj->m_rotationXOffset == obj->m_unk2A8 && obj->m_rotationYOffset == obj->m_unk2B0) {
        unsigned rotateTargets = 0;
        bool allStepped = true;
        bool singleRotation = false;
        for (uint8_t g = 0; g < key.count; ++g) {
            const auto it = ctx.graph.exactSteppedAreaRotate.find(key.ids[g]);
            if (it == ctx.graph.exactSteppedAreaRotate.end()) continue;
            ++rotateTargets;
            allStepped &= it->second;
            singleRotation = ctx.graph.singleAreaRotate.contains(it->first);
        }

        const bool zeroAccumulator = !usesScale && !nativeMotion &&
            obj->m_rotationXOffset == 0.0f && obj->m_rotationYOffset == 0.0f;
        incompatibleBasicEnter = !relaxArea && !allStepped &&
            !(zeroAccumulator && rotateTargets == 1 && singleRotation);
    }

    if (geometryModes == areaModeBit(GJAreaActionType::Move) && (!nativeMotion || keyframeEnterReplay))
        incompatibleBasicEnter = false;
    areaWithInstantMove = usesArea && hasGroup(MovesInstantly);
    bool instantMoveScaleCompatible = linkedArea || !areaScale;
    journalAreaScale = false;
    if (areaScale && !linkedArea) {
        const EnterEffectObject* singleScale = nullptr;
        unsigned scaleTargets = 0;
        bool hasSteppedScale = false;
        for (uint8_t g = 0; g < key.count; ++g) {
            const auto it = ctx.graph.areaScaleTriggers.find(key.ids[g]);
            if (it == ctx.graph.areaScaleTriggers.end()) continue;
            ++scaleTargets;
            hasSteppedScale |= it->second.hasStepped;
            singleScale = it->second.single;
        }
        const bool relaxedInstantScale = relaxedRounding && !gameplay && !nativeMotion &&
            areaScaleOnly && !usesScale && !rotates && areaWithInstantMove && scaleTargets == 1 &&
            singleScale && singleScale->m_areaScaleX > 0.0f && singleScale->m_areaScaleY > 0.0f &&
            obj->m_scaleXOffset == 0.0f && obj->m_scaleYOffset == 0.0f;

        const auto exactLinearAxis = [](float base, float factor) {
            int exponent;
            return std::frexp(std::abs(base), &exponent) == 0.5f &&
                exponent > -124 && exponent < 127 && factor >= 0.5f && factor <= 2.0f;
        };
        const bool exactContinuousScale = !gameplay && !nativeMotion && !usesScale && !rotates &&
            areaScaleOnly && !hasSteppedScale && scaleTargets == 1 && singleScale &&
            singleScale->m_easingInType == EasingType::None &&
            obj->m_scaleXOffset == 0.0f && obj->m_scaleYOffset == 0.0f &&
            exactLinearAxis(obj->m_scaleX, singleScale->m_areaScaleX) &&
            exactLinearAxis(obj->m_scaleY, singleScale->m_areaScaleY);
        if (hasSteppedScale || relaxedInstantScale) {

            const auto reversible = [](float base, float factor, bool relax) {
                const float delta = (factor - 1.0f) * base;
                const float scaled = base + delta;
                if (base == 0.0f || factor <= 0.0f || scaled == 0.0f) return false;
                const float restored = scaled - delta;
                return restored == base || (relax && restored == std::nextafter(base, restored));
            };
            const bool scaleOverlap = !usesScale || (relaxArea && usesPivotScale && !usesReflectivePivotScale);
            const bool supportedScaleDelta = scaleTargets == 1 && singleScale &&
                scaleOverlap && !rotates && areaScaleOnly &&
                obj->m_scaleXOffset == 0.0f && obj->m_scaleYOffset == 0.0f &&
                reversible(obj->m_scaleX, singleScale->m_areaScaleX, relaxArea || relaxedInstantScale) &&
                reversible(obj->m_scaleY, singleScale->m_areaScaleY, relaxArea || relaxedInstantScale);
            const bool residual = hasSteppedScale && !supportedScaleDelta;
            journalAreaScale = residual && canJournalAreaScale;
            if constexpr (Observe) audit->row().check(residual && !journalAreaScale, gate("stepped residual"),
                                family("Residual") | family("Area"));
            nativeArea |= residual && !journalAreaScale;
            instantMoveScaleCompatible = !usesScale && (hasSteppedScale ? supportedScaleDelta : relaxedInstantScale);
            if (canCombineBasicEnter && supportedScaleDelta) incompatibleBasicEnter = false;
        }
        if (exactContinuousScale) {
            instantMoveScaleCompatible = true;
            if (canCombineBasicEnter) incompatibleBasicEnter = false;
        }

        journalAreaScale |= canJournalAreaScale &&

            (hasGroup(HasAreaSideHistory) || (audioScale && !exactContinuousScale) ||
             (incompatibleBasicEnter && (noFadeOnly || journalAreaBeforeEnter)) ||
             (areaWithInstantMove && !instantMoveScaleCompatible) ||

             (!exactContinuousScale && (!hasSteppedScale || areaRotate || exactAreaEdgeFade || !usesEnter)));
        if (journalAreaScale) {
            incompatibleBasicEnter = false;
            instantMoveScaleCompatible = true;
        }
    }

    if (linkedArea && !nativeArea && !rootSkewed && !detailSkewed && !glowSkewed &&
        !rotatingDecoration && !syncedDecoration &&
        obj->m_startRotationX == rotationX && obj->m_startRotationY == rotationY &&
        obj->m_rotationXOffset == 0.0f && obj->m_rotationYOffset == 0.0f &&
        obj->m_unk2A8 == 0.0f && obj->m_unk2B0 == 0.0f) {
        journalAreaScale = areaScale && (!areaRotate || !usesScale) && (!usesScale ||
            (!obj->m_useObjectRect && (ctx.cls.allowSpriteTrees ||
                (!detailSprite && !glowSprite && childSprites.empty()))));
        journalAreaRotate = areaRotate && !areaScale && (rotates || usesScale || area.move || linkedLists.size() > 1);
    }
    if (replayKeyframe && areaScale && !journalAreaScale) {
        if constexpr (Observe) audit->row().block("linked Scale needs independent axes", family("NativeMotion") | family("AreaScale"));
        useLiveMotion();
        return false;
    }
    simpleAreaTintGlow = !gameplay && !usesEnter &&
        !nestedGlow && !detailSprite && childSprites.empty() && !isDynBlend &&
        (!blending || renderer.shaderLevel_) && obj->m_colorGroupCount == 0;
    compositeAreaTintGlow = !gameplay && !usesEnter && !areaGeometry &&
        !nestedGlow && !detailHasTree && childSprites.empty() && !isDynBlend && !detailDynamicBlend;

    exactMovingScaledTint = areaTint && usesPivotScale && hasGroup(Moves);
    const bool fixedAreaTintGlow = !isDynBlend && !detailDynamicBlend;
    const bool linkedGlow = linkedArea && fixedAreaTintGlow;
    const bool unsupportedShaderTint = renderer.shaderLevel_ && areaTint && glowSprite && !obj->m_hasNoGlow &&
        !simpleAreaTintGlow && !compositeAreaTintGlow && !fixedAreaTintGlow;
    ctx.stats.areaEnterRejections += incompatibleBasicEnter;
    ctx.stats.areaTintRejections += unsupportedShaderTint;
    ctx.stats.areaEdgeRejections += needsAreaEdgeFade && !exactAreaEdgeFade;
    ctx.stats.areaInstantScaleRejections += areaWithInstantMove && !instantMoveScaleCompatible;
    const bool incompatibleAreaBounds = areaScale && (obj->m_shouldUseOuterOb || obj->m_orientedBox ||
        obj->m_customBoxOffset.x != 0.0f || obj->m_customBoxOffset.y != 0.0f);
    const bool areaChildHsv = std::ranges::any_of(childSprites, [](CCSprite* child) { return child->getTag() == 2; });
    const bool areaPositionOffset = obj->m_positionXOffset != 0.0f || obj->m_positionYOffset != 0.0f;

    const bool directMoveTint = requireAreaDetachment && routedDirectTarget && area.move && areaTint;
    const bool routedMoveTint = directMoveTint && (nativeMotion || gameplay);
    detachArea = (journalAreaScale && syncedDecoration) ||
        settledToggleFrame || (directMoveTint && !routedMoveTint) ||
        (linkedArea && (areaRotate || linkedLists.size() > 1 || (areaTint && linkedGlow && glowSprite) ||
            (area.move && !linkedLists.empty() && !linkedLists.front().centered)));
    if ((requireAreaDetachment && keepNativeObject) || routedMoveTint) nativeArea = true;
    if (usesArea && (obj->m_groupCount > key.ids.size() || (obj->m_hasAreaParent && !linkedArea) ||
        obj->m_hasGroupParent || obj->m_hasGroupParentsString || obj->m_isObjectBlack ||

        (areaWithInstantMove && (gameplay || !instantMoveScaleCompatible)) || incompatibleBasicEnter ||
        unsupportedShaderTint ||
        (needsAreaEdgeFade && !exactAreaEdgeFade) ||
        areaPositionOffset ||
        (areaGeometry && (obj->isIgnoreAnchorPointForPosition() ||
            obj->m_isScaleStick)) ||
        incompatibleAreaBounds ||

        areaChildHsv)) {
        nativeArea = true;
    }
    if (usesAreaVariance && (obj->m_varianceIndex < 0 ||
        static_cast<size_t>(obj->m_varianceIndex) + kLastEffectVarianceOffset >= ctx.layer->m_varianceValues.size())) {
        if constexpr (Observe) audit->row().check(true, gate("Area variance"), family("Area"));
        nativeArea = true;
    }
    if constexpr (Observe) {
        auto& r = audit->row();
        r.check(nativeArea, gate("native Area"), family("Area"));
        if (usesArea) {
            r.check(obj->m_groupCount > key.ids.size(), gate("Area group limit"));
            r.check(obj->m_hasAreaParent && !linkedArea, gate("Area parent"));
            r.check(obj->m_hasGroupParent || obj->m_hasGroupParentsString, gate("Area group parent"), family("GroupParent"));
            r.check(obj->m_isObjectBlack, gate("Area black"));
            r.check(areaWithInstantMove && (gameplay || !instantMoveScaleCompatible),
                    gate("instant Move overlap"), family("Move"));
            r.check(incompatibleBasicEnter && areaRotate, gate("Basic+Area Rotate"), family("Enter") | family("AreaRotate"));
            r.check(incompatibleBasicEnter && areaScale, gate("Basic+Area Scale"), family("Enter") | family("AreaScale"));
            r.check(incompatibleBasicEnter && area.move, gate("Basic+Area Move"), family("Enter") | family("AreaMove"));
            r.check(unsupportedShaderTint, gate("shader Tint"), family("AreaTint"));
            r.check(needsAreaEdgeFade && !exactAreaEdgeFade, gate("Area edge fade"), family("EdgeFade"));
            r.check(areaPositionOffset, gate("Area offset"));
            r.check(areaGeometry && (obj->isIgnoreAnchorPointForPosition() || obj->m_isScaleStick),
                    gate("Area geometry anchor"));
            r.check(incompatibleAreaBounds, gate("Area bounds"), family("Bounds"));
            r.check(routedMoveTint, gate("Area target route"), family("AreaMove") | family("AreaTint"));
            r.check(areaChildHsv, gate("Area HSV child"));
        }
    }
    if (nativeArea) {
        ++ctx.stats.rejectedArea;
        if (!unsupportedEffect) ++ctx.stats.rejectedOnlyArea;
    }
    scaleEnterChild = usesEnter && usesScale && obj->m_useObjectRect && !childSprites.empty();
    const bool opacityOnlyEnter = usesEnter && !replaysClassicGeometry &&
        !ctx.graph.enterGeometry[enterChannel] && !ctx.graph.enterTint[enterChannel];
    if (scaleEnterChild && (gameplay || (!opacityOnlyEnter && !scaledEnterGeometry && !keyframeEnterReplay && !followEnter))) {

        if constexpr (Observe) {
            audit->row().block("Enter child custom bounds", family("Enter") | family("Scale") | family("Bounds"));
            audit->row().gates |= gate("Scale+Enter child");
        }
        useLiveEffect(false, true, true);
        ++ctx.stats.liveScaleReasons["Enter child custom bounds"];
        return false;
    }
    if (replaysClassicGeometry && ctx.graph.classicEnterScale[enterChannel] && usesScale &&
        !keyframeEnterReplay && !followEnter && !journalScaledEnter) {
        if constexpr (Observe) {
            audit->row().block("classic Enter Scale", family("Enter") | family("Scale"));
            audit->row().gates |= gate("Classic Scale+Enter");
        }
        useLiveEffect(false, true, true);
        ++ctx.stats.liveScaleReasons["classic Enter Scale"];
        return false;
    }
    const auto blackAdditiveChannel = [&](int id, const GJSpriteColor* objectColor) {
        if (!renderer.initBlending_[id] || !ctx.layer->m_effectManager) return false;
        const auto channelColor = activeChannelColor(*ctx.layer->m_effectManager, id);
        const auto color = objectColor && objectColor->m_usesHSV ?
            GameToolbox::transformColor(channelColor, objectColor->m_hsv) : channelColor;
        return color == ccc3(0, 0, 0);
    };
    const bool relaxedBlackAdditive = relaxedRounding && !renderer.shaderLevel_ &&
        !gameplay && !isDynBlend && !detailSprite && !glowSprite && childSprites.empty();
    const bool blackBasicEnter = replaysBasicEnter && (blackAdditiveChannel(colorID, obj->m_baseColor) ||
        (detailSprite && blackAdditiveChannel(detailColorID, detailColor)));
    const bool emitsGlow = glowSprite && !obj->m_hasNoGlow;

    const bool fixedGlowDetail = replaysBasicEnter && emitsGlow && staticLayout && detailSprite &&
        !isDynBlend && !detailDynamicBlend && !nestedGlow && !customGlow && !objectRoute->effects &&
        !detailSkewed && !rootSkewed && !glowSkewed && childSprites.empty();
    attachedBasicGlowDetail = detailSprite && !independentBlend && !detailSkewed &&
        (fixedGlowDetail || (!detailHasTree && (!splitDetailBatch || splitNormalDetail)));
    if (fixedGlowDetail && (detailHasTree || (splitDetailBatch && !splitNormalDetail))) detachedLayout = true;

    const bool backgroundGlow = emitsGlow && obj->m_customGlowColor && !obj->m_cantColorGlow && !canBlend &&
        !detailSprite && !nestedGlow && !nativeMotion && !usesArea &&
        obj->m_opacityMod >= 0.f && obj->m_opacityMod <= 1.f &&
        glowSprite->getOpacity() == static_cast<uint8_t>(obj->getOpacity() * obj->m_opacityMod);
    replayBasicGlow = replaysBasicEnter && emitsGlow && usesEnter &&
        (!detailSprite || attachedBasicGlowDetail) &&
        (!customGlow || backgroundGlow) && (!areaTint || !unsupportedShaderTint);

    replayBlackBasicEnter = blackBasicEnter && (renderer.shaderLevel_ || staticLayout || gameplay) &&
        ((!independentBlend && !detailDynamicBlend) || detachedDetail) &&
        (!emitsGlow || replayBasicGlow) && !nativeMotion &&
        (!usesArea || (!nativeArea && !linkedTintTarget));
    if (!relaxedBlackAdditive && !replayBlackBasicEnter && blackBasicEnter) {

        ++ctx.stats.enterBasicBlackRejections;
        if constexpr (Observe) {
            audit->row().block("Basic additive black", family("Enter") | family("Color"));
            audit->row().gates |= gate("Basic black");
        }
        useLiveEffect(false, false, true);
        return false;
    }
    if (replaysBasicEnter && emitsGlow && !replayBasicGlow) {

        ++ctx.stats.enterBasicGlowRejections;
        if constexpr (Observe) {
            audit->row().block("Basic glow", family("Enter") | family("Glow"));
            audit->row().gates |= gate("Basic glow");
            audit->row().test(customGlow, condition("custom glow"));
            audit->row().test(areaTint, condition("Area tint"), family("Area") | family("AreaTint"));
            audit->row().test(detailSprite && !attachedBasicGlowDetail, condition("unattached detail"), family("Detail"));
            audit->row().test(!usesEnter, condition("no Enter replay"));
        }
        useLiveEffect(false, false, true);
        return false;
    }
    if (enterFadeUsesGroupScale && gameplay) {
        if constexpr (Observe) {
            audit->row().block("gameplay Enter Fade", family("Enter") | family("Scale") | family("Gameplay"));
            audit->row().gates |= gate("gameplay Enter Fade");
        }
        useLiveEffect(false, true, true);
        ++ctx.stats.liveScaleReasons["gameplay Enter Fade"];
        return false;
    }
    if (nativeArea || unsupportedEffect) {
        if (nativeArea) {
            uint32_t gates = 0;
            for (uint8_t g = 0; g < key.count; ++g) {
                const auto found = ctx.graph.areaTriggerGates.find(key.ids[g]);
                if (found != ctx.graph.areaTriggerGates.end()) gates |= found->second;
            }
            ctx.stats.liveAreaReasons["trigger class or GPU capability"] += (gates & 1u) != 0u;
            ctx.stats.liveAreaReasons["trigger settings"] += (gates & 2u) != 0u;
            ctx.stats.liveAreaReasons["trigger target route"] += (gates & 4u) != 0u;
            ctx.stats.liveAreaReasons["Edit trigger group"] += (gates & 8u) != 0u;
            ctx.stats.liveAreaReasons["Edit effect ID"] += (gates & 16u) != 0u;
            ctx.stats.liveAreaReasons["Edit linked target route"] += (gates & 32u) != 0u;
            ctx.stats.liveAreaReasons["Basic Enter and Area Rotate"] += incompatibleBasicEnter && areaRotate;
            ctx.stats.liveAreaReasons["Basic Enter and Area Scale"] += incompatibleBasicEnter && areaScale;
            ctx.stats.liveAreaReasons["Basic Enter and Area Move"] += incompatibleBasicEnter &&
                (geometryModes & areaModeBit(GJAreaActionType::Move)) != 0u;
            ctx.stats.liveAreaReasons["shader Tint and Group Scale"] += unsupportedShaderTint && usesScale;
            ctx.stats.liveAreaReasons["shader Tint and glow"] += unsupportedShaderTint && glowSprite && !obj->m_hasNoGlow;
            ctx.stats.liveAreaReasons["Tint and nested glow"] += unsupportedShaderTint && nestedGlow;
            ctx.stats.liveAreaReasons["Tint and dynamic glow route"] += unsupportedShaderTint && isDynBlend;
            ctx.stats.liveAreaReasons["Tint and glow with details"] += unsupportedShaderTint && detailSprite;
            ctx.stats.liveAreaReasons["Tint and glow with root children"] += unsupportedShaderTint && !childSprites.empty();
            ctx.stats.liveAreaReasons["Tint and glow with geometry"] += unsupportedShaderTint && areaGeometry;
            ctx.stats.liveAreaReasons["Tint and glow with Pulse"] += unsupportedShaderTint && obj->m_colorGroupCount != 0;
            ctx.stats.liveAreaReasons["Tint gameplay glow"] += unsupportedShaderTint && gameplay;
            ctx.stats.liveAreaReasons["Tint glow with Enter"] += unsupportedShaderTint && usesEnter;
            ctx.stats.liveAreaReasons["edge fade and Group Scale"] += needsAreaEdgeFade && !exactAreaEdgeFade && usesScale;
            ctx.stats.liveAreaReasons["edge fade and Rotate"] += needsAreaEdgeFade && !exactAreaEdgeFade && rotates;
            ctx.stats.liveAreaReasons["edge fade and geometry"] += needsAreaEdgeFade && !exactAreaEdgeFade && areaGeometry;
            ctx.stats.liveAreaReasons["edge fade and glow"] += needsAreaEdgeFade && !exactAreaEdgeFade && glowSprite;
            ctx.stats.liveAreaReasons["edge fade and unequal angles"] += needsAreaEdgeFade && !exactAreaEdgeFade &&
                rotationX != rotationY;
            ctx.stats.liveAreaReasons["Area Scale custom bounds"] += incompatibleAreaBounds;
            ctx.stats.liveAreaReasons["HSV child"] += areaChildHsv;
            ctx.stats.liveAreaReasons["position offset"] += areaPositionOffset;
            ctx.stats.liveAreaReasons["Area parent"] += obj->m_hasAreaParent && !linkedArea;
        }
        if (nativeScale) {
            uint32_t gates = 0;
            for (uint8_t g = 0; g < key.count; ++g) {
                const auto found = ctx.graph.scaleTriggerGates.find(key.ids[g]);
                if (found != ctx.graph.scaleTriggerGates.end()) gates |= found->second;
            }
            ctx.stats.liveScaleReasons["trigger class or GPU capability"] += (gates & 1u) != 0u;
            ctx.stats.liveScaleReasons["only Move"] += (gates & 2u) != 0u;
            ctx.stats.liveScaleReasons["relative Scale"] += (gates & 4u) != 0u;
            ctx.stats.liveScaleReasons["relative rotation"] += (gates & 8u) != 0u;
            ctx.stats.liveScaleReasons["easing"] += (gates & 16u) != 0u;
            ctx.stats.liveScaleReasons["routing options"] += (gates & 32u) != 0u;
            ctx.stats.liveScaleReasons["scale factors"] += (gates & 64u) != 0u;
        }
        if constexpr (Observe) {
            auto& r = audit->row();
            if (nativeScale) r.block("native Scale", family("Scale"));
            else if (groupStage.unsupportedEffect) r.block("unsupported group", family("UnsupportedGroup"));
            else if (unsupportedEnter) r.block("unsupported Enter", family("Enter"));
            else r.block("native Area", family("Area"));
        }
        useLiveEffect(nativeArea, nativeScale, unsupportedEnter);
        return false;
    }
    hasOpacityOverride = hasEnterTriggers && (enterChannel >= kEnterChannelCount ||
        ctx.graph.basicEnterChannels[enterChannel] || ctx.graph.enterFade[enterChannel] ||
        nativeEnter);

    const bool shaderFadeDetail = renderer.shaderLevel_ && detailSprite && !detailHasTree && !independentBlend &&
        ((detailColorID == colorID && !splitDetailBatch) || (!isDynBlend && !detailDynamicBlend && detailBlending));
    const bool legacyAdditiveShaderFade = renderer.shaderLevel_ && (canBlend || (shaderFadeDetail && detailBlending)) &&
        !glowSprite && (!detailSprite || shaderFadeDetail) && childSprites.empty() && !hasOpacityOverride &&
        !gameplay && !nativeMotion && !usesArea;
    const bool trackedAdditiveShaderFade = renderer.shaderLevel_ && expandsShaderFade && canBlend && !glowSprite &&
        !hasOpacityOverride && !nativeMotion && !usesArea;
    additiveShaderFade = legacyAdditiveShaderFade || trackedAdditiveShaderFade;
    const bool simpleGroupedGlow = key.count > 0 && !nestedGlow && !detailSprite && childSprites.empty();
    compositeShaderGlowFade = expandsShaderFade && glowSprite && !simpleGroupedGlow &&
        !hasOpacityOverride && !nativeMotion && !customGlow;
    const bool transformedOrdinaryFade = expandsShaderFade && !gameplay &&
        !nativeMotion && !usesArea && (!usesPivotScale || pivotScaleFade);
    const bool ordinaryLayout = glowSprite
        ? simpleGroupedGlow || compositeShaderGlowFade
        : !hasOpacityOverride && (!renderer.shaderLevel_ || !canBlend || additiveShaderFade);
    exactOrdinaryFade = ordinaryFade && renderer.ordinaryEdgeFade_ && !affectedEnter && ordinaryLayout &&
        obj->m_groupCount <= key.ids.size() && !obj->m_ignoreFade &&
        ((!usesScale && !rotates) || transformedOrdinaryFade) &&
        !obj->m_hasGroupParent && !obj->m_hasGroupParentsString && !obj->m_hasAreaParent &&
        obj->m_positionXOffset == 0.0f && obj->m_positionYOffset == 0.0f &&
        (rotationX == rotationY || staticFadeAxes);
    extendedGlowOpacity = (exactOrdinaryFade && compositeShaderGlowFade) ||
        (exactAreaEdgeFade && directAreaEdgeFade) ||
        (renderer.shaderLevel_ && areaTint && fixedAreaTintGlow && !simpleAreaTintGlow && !compositeAreaTintGlow);

    const float edgeAngleX = rotationX;
    const float edgeAngleY = rotationY;
    const bool simpleEdgeGlow = !nestedGlow && !detailSprite && childSprites.empty();
    const bool relaxedShaderFade = !renderer.shaderLevel_ || (!usesScale && !rotates &&
        std::abs(edgeAngleX - edgeAngleY) <= 0.0001f &&
        ((!canBlend && (!glowSprite || simpleEdgeGlow)) || additiveShaderFade));
    const bool smoothOrdinaryFade = relaxedRounding && ordinaryFade && renderer.ordinaryEdgeFade_ && !affectedEnter &&
        relaxedShaderFade && !gameplay && !nativeMotion && !usesArea && !obj->m_ignoreFade &&
        !obj->m_hasGroupParent && !obj->m_hasGroupParentsString && !obj->m_hasAreaParent &&
        obj->m_groupCount <= key.ids.size() &&
        obj->m_positionXOffset == 0.0f && obj->m_positionYOffset == 0.0f;

    intrinsicChannelFade = !usesEnter && !obj->m_isUIObject && obj->m_intrinsicDontFade &&
        !obj->m_ignoreFade && !obj->m_isDontFade && !additiveBlockEdge &&
        (obj->m_isDontEnter || obj->m_ignoreEnter) && enterChannel < kEnterChannelCount &&
        ctx.graph.classicEnterGeometry[enterChannel] && !nativeEnter;
    exactEdgeFade = intrinsicChannelFade || (!usesEnter && (exactOrdinaryFade || exactAreaEdgeFade || smoothOrdinaryFade));
    areaMoves = {};
    if ((geometryModes & areaModeBit(GJAreaActionType::Move)) && !nativeArea &&
        !nativeMotion && !hasGroup(Follows) && obj->m_positionXOffset == 0.0f && obj->m_positionYOffset == 0.0f) {
        for (const auto group : std::span(key.ids).first(key.count)) {
            const auto authored = ctx.graph.areaMoveRoutes.find(group);
            if (authored == ctx.graph.areaMoveRoutes.end()) continue;
            const auto& route = authored->second;
            if (areaMoves.count == 0) areaMoves.center = route.center;
            areaMoves.mixedCenters |= route.mixedCenters || areaMoves.center != route.center;
            areaMoves.hasXYVariance |= route.hasXYVariance;
            areaMoves.count += route.count;
        }
    }

    const bool unsupportedEdgeFade = ordinaryFade && !usesEnter && !exactEdgeFade;
    if (unsupportedEdgeFade) {
        ctx.stats.edgeBlendRejections += renderer.shaderLevel_ && canBlend && !additiveShaderFade;
        ctx.stats.edgeEnterRejections += hasOpacityOverride;
        ctx.stats.edgeAxisRejections += edgeAngleX != edgeAngleY;
        ctx.stats.edgeTransformRejections += usesScale || rotates;
        ctx.stats.edgeGlowRejections += glowSprite && (!simpleEdgeGlow || key.count == 0);
        ctx.stats.edgeIgnoreRejections += obj->m_ignoreFade;
        if constexpr (Observe) {
            auto& r = audit->row();
            r.test(renderer.shaderLevel_ && canBlend && !additiveShaderFade, condition("edge blend"));
            r.test(hasOpacityOverride, condition("edge Enter"), family("Enter"));
            r.test(edgeAngleX != edgeAngleY, condition("edge angles"));
            r.test(usesScale || rotates, condition("edge transform"));
            r.test(glowSprite && (!simpleEdgeGlow || key.count == 0), condition("edge glow"), family("Glow"));
            r.test(obj->m_ignoreFade, condition("edge ignore"));
        }
        if constexpr (Observe) audit->row().block("edge fade", family("EdgeFade"));
        useLiveEffect(false, false, false, true);
        return false;
    }

    const bool heldAreaFrame = pendingHeldFrame && !settledToggleFrame && !renderer.skipGuards_ &&
        !randomAreaToggles.empty() && hasGroup(Toggles) &&
        std::ranges::any_of(std::span(key.ids).first(key.count),
            [&](int group) { return randomAreaToggles.contains(group); });
    if (nativeMotion && (compositeMotion || audioScale) &&
        ((heldAreaFrame && hasGroup(Moves)) || requiresNativeOrder())) {
        if constexpr (Observe) audit->row().block("motion requires native order", family("NativeMotion"));
        useLiveMotion();
        return false;
    }
    if (heldAreaFrame) {
        if constexpr (Observe) {
            audit->row().blockers |= family("Area") | family("RandomArea");
            audit->row().test(heldAreaFrame, condition("held frame"), family("HeldFrame"));
        }
        useLiveLayout("random Area activation");
        return false;
    }

    if ((skipGrouped && key.count > 0) || (skipUngrouped && key.count == 0)) {
        if constexpr (Observe) audit->row().skip("debug group filter", family("Diagnostic"));
        ++ctx.stats.diagnosticFlags;
        ++ctx.stats.rejFlags;
        return false;
    }
    selfPivotMoveRotate = hasGroup(RotatesAboutSelf);
    enterChangesGeometry = usesEnterAffine && (replaysClassicGeometry || ctx.graph.enterGeometry[enterChannel]);
    const bool zeroInitialRotation = rotationX == 0.0f && rotationY == 0.0f &&
        obj->m_startRotationX == 0.0f && obj->m_startRotationY == 0.0f;

    const bool groupRotateEnter = rotates && !sampleNativePose && !replaysBasicEnter &&
        (!areaGeometry || geometryModes == areaModeBit(GJAreaActionType::Move)) &&
        (!usesScale || (!linkedArea && !ctx.graph.enterRotate[enterChannel]));
    const bool stableEnterAxes = usesEnter && !zeroInitialRotation &&
        (groupRotateEnter || (!areaGeometry && !ctx.graph.enterRotate[enterChannel] &&
            (selfPivotMoveRotate || rotates || (audioScale && usesScale)))) &&
        rotationX == obj->m_startRotationX && rotationY == obj->m_startRotationY &&
        obj->m_rotationXOffset == 0.0f && obj->m_rotationYOffset == 0.0f &&
        obj->m_unk2A8 == 0.0f && obj->m_unk2B0 == 0.0f;

    const bool visualPivot = selfPivotMoveRotate && usesEnter && !enterChangesGeometry && !areaGeometry &&
        !keepNativeObject && obj->m_classType == GameObjectClassType::Game && !audioScale &&
        !obj->m_isUIObject && !obj->m_hasAnimatedChild &&
        (!nativeMotion || (keyframeEnterReplay && !usesArea));
    const bool classicPivotReplay = stableEnterAxes && replaysBasicEnter &&
        ((!usesScale && !nativeMotion) || visualPivot) && !nativeScale && !ctx.graph.enterScale[enterChannel];
    enterResetsAngle = stableEnterAxes &&
        (!replaysBasicEnter || (classicPivotReplay && ctx.graph.mixedEnterChannels[enterChannel]));
    const bool exactSelfPivot = (!areaGeometry || (linkedArea && replayKeyframe && !affectedEnter)) &&
        (journalScaledEnter || classicPivotReplay || enterResetsAngle ||
         (!enterChangesGeometry && (zeroInitialRotation || !affectedEnter))) &&
        obj->m_rotationXOffset == 0.0f && obj->m_rotationYOffset == 0.0f;

    const bool keyframePivotReplay = replayKeyframe && (!affectedEnter || potatoDecoration || visualPivot);
    const bool unsupportedPivotMotion = nativeMotion && !sharedMotion && !keyframePivotReplay &&
        !(sampleFollowY && !usesScale && !affectedEnter && !areaGeometry);
    if (selfPivotMoveRotate && (gameplay || unsupportedPivotMotion || (!relaxedRounding && !exactSelfPivot))) {
        if constexpr (Observe) audit->row().blockers |= family("Move") | family("Rotate");
        useLiveLayout(gameplay ? "self-pivot Move/Rotate gameplay" :
            replayKeyframe ? "self-pivot Move/Rotate with Keyframe" :
            dynamicRotate ? "self-pivot Move/Rotate with Dynamic Rotate" :
            unsupportedPivotMotion ? "self-pivot Move/Rotate with native motion" :
            areaGeometry ? "self-pivot Move/Rotate with Area geometry" :
            "self-pivot Move/Rotate with unsupported angle reset");
        return false;
    }
    if (visualPivot && ((classicPivotReplay && (usesScale || nativeMotion)) ||
        (replayKeyframe && affectedEnter && !potatoDecoration))) detachedLayout = true;
    return true;
}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::selectCombo() {
    const auto& key = groups.key;

    const bool movingGlow = glowSprite && !obj->m_hasNoGlow && hasGroup(MovesInstantAndEased) &&
        !(exactOrdinaryFade && compositeShaderGlowFade);
    const bool orientedLeaf = obliqueAxes && obj->m_shouldUseOuterOb &&
        (!glowSprite || obj->m_hasNoGlow) && !detailSprite && childSprites.empty() &&
        !rootSkewed && rotationX == rotationY && !obj->isIgnoreAnchorPointForPosition() && !rootVertexMod;

    const bool collisionAffine = gameplay && obj->m_objectType == GameObjectType::Hazard &&
        obj->m_boxOffsetCalculated && (obj->m_customBoxOffset.x != 0.f || obj->m_customBoxOffset.y != 0.f) &&
        !detachedLayout && !rootSkewed && !rootVertexMod &&
        (!glowSprite || obj->m_hasNoGlow) && !detailSprite && childSprites.empty() &&
        !obj->isIgnoreAnchorPointForPosition() && hasGroup(MovesEased) && !usesEnter;
    movingObliqueLeaf = !exactEdgeFade && (collisionAffine ||
        (orientedLeaf && (hasGroup(MovesEased) || (orientedClassicMotion && keepNativeObject))));
    individualMovePosition = !obj->m_isUIObject && (movingGlow || movingObliqueLeaf) && renderer.replayTransforms_ && key.count > 0 &&
        (!usesEnter || (movingObliqueLeaf && orientedClassicMotion && keepNativeObject)) &&
        !usesArea && !usesScale && !rotates && !audioScale && !nativeMotion && !motionArray &&
        !rotatingDecoration && !syncedDecoration;
    const bool animationLayout = syncedDecoration || rotatingDecoration || disabledRotation || prepareHeldFrame;
    if ((detachedLayout || animationLayout) && (sampleAreaAffine || individualMovePosition)) {
        useLiveLayout("native sprite order");
        return false;
    }
    const bool precisePivotRotation = renderer.fixRenderBugs_ && rotates && !gameplay && !nativeMotion &&
        !usesScale && !areaGeometry && !enterChangesGeometry;

    const bool ownPoseReplay = !groups.repeatedGroups && !sampleNativePose && !sampleFollowY &&
        !replayKeyframe && !individualMovePosition && !sampleAreaAffine;
    const auto motionKey = [&](const GameObject* member, GroupComboKey ids) {
        if (!linkedTargets && (!sharedMotion || groups.repeatedGroups) && !ownPoseReplay) return ids;
        const auto end = ids.ids.begin() + ids.count;
        const auto kept = std::remove_if(ids.ids.begin(), end, [&](int16_t group) {
            const auto slot = static_cast<uint16_t>(group);
            if (groupEffects[slot] || groupMembership[slot]) return false;
            if (!member->m_opacityGroups || member->m_opacityGroupCount <= 0) return true;
            const auto opacity = std::span(*member->m_opacityGroups).first(member->m_opacityGroupCount);
            return !std::ranges::contains(opacity, group);
        });
        if (kept != ids.ids.begin()) ids.count = static_cast<uint8_t>(kept - ids.ids.begin());
        return ids;
    };
    const int visibilityGroup = std::max(0, obj->m_linkVisibleIndex);
    const auto sharedKey = visibilityGroup ? key : motionKey(obj, key);
    const ReplayComboKey replayKey{sharedKey, linkedTargets, motionArray, nativeMotion,
        individualMovePosition || sampleAreaAffine ? obj : nullptr, precisePivotRotation, optimizedMove,
        groups.repeatedGroups, linkedLists.size() > 1 ? ctx.graph.linkedSets.at(obj) : nullptr, journalPosition,
        visibilityGroup};
    auto& cached = recentCombos[sharedKey.count ? static_cast<uint8_t>(sharedKey.ids[0]) : 0];
    bool inserted = false;
    if (!cached || cached->first != replayKey) {
        if (sharedComboOnly) {
            const auto found = ctx.cls.comboMap.find(replayKey);
            if (found == ctx.cls.comboMap.end()) {
                useLiveLayout("no shared sprite combination");
                return false;
            }
            cached = &*found;
        } else {
            auto result = ctx.cls.comboMap.try_emplace(replayKey, static_cast<uint32_t>(renderer.comboCpu_.size()));
            cached = &*result.first;
            inserted = result.second;
        }
    }
    comboIndex = cached->second;
    if constexpr (Observe) newCombo = inserted;
    const bool mobileFont = sampleFollowY && !renderer.fixRenderBugs_ &&
        (ctx.fontAtlasMayOverflow(targetBatch) || ctx.fontAtlasMayOverflow(normalBatch) ||
         ctx.fontAtlasMayOverflow(blendBatch));
    const auto sameHeight = [&](const GameObject* member) {
        return obj->m_positionY == member->m_positionY && obj->m_startPosition.y == member->m_startPosition.y;
    };
    const auto sameAxesAs = [&](GameObject* rep) {
        return obj->m_startRotationX == rep->m_startRotationX && obj->m_startRotationY == rep->m_startRotationY &&
            rotationX == rep->getRotationX() && rotationY == rep->getRotationY() &&
            obj->getScaleX() == rep->getScaleX() && obj->getScaleY() == rep->getScaleY() &&
            obj->m_scaleX == rep->m_scaleX && obj->m_scaleY == rep->m_scaleY &&
            obj->m_isFlipX == rep->m_isFlipX && obj->m_isFlipY == rep->m_isFlipY &&
            obj->m_canRotateFree == rep->m_canRotateFree;
    };
    ownKeyframeAxes = false;
    if ((sampleNativePose || sampleFollowY || replayKeyframe) && !inserted) {
        auto* rep = renderer.comboCpu_[comboIndex].rep;

        const bool sameAxes = sampleFollowY || sameAxesAs(rep);
        const bool sameX = !sampleNativePose ||
            (obj->m_positionX == rep->m_positionX && obj->m_startPosition.x == rep->m_startPosition.x);

        const bool sameY = replayKeyframe || journalFollowY || sameHeight(rep);
        if (mobileFont && !sameHeight(rep)) {
            if constexpr (Observe) audit->row().block("motion font index overflow", family("NativeMotion") | family("Bitmap"));
            useLiveMotion();
            return false;
        }
        ownKeyframeAxes = !sameAxes && replayKeyframe && stableInitialAngles;
        if ((!sameAxes && !ownKeyframeAxes) || !sameX || !sameY || obj->m_tempOffsetXRelated != rep->m_tempOffsetXRelated) {
            if constexpr (Observe) {
                auto& r = audit->row();
                r.test(!sameAxes && !ownKeyframeAxes, condition("mismatched axes"));
                r.test(!sameX, condition("mismatched X"));
                r.test(!sameY, condition("mismatched Y"));
                r.test(obj->m_tempOffsetXRelated != rep->m_tempOffsetXRelated, condition("mismatched offset"));
            }
            if constexpr (Observe) audit->row().block("motion representative mismatch", family("NativeMotion"));
            useLiveMotion();
            return false;
        }
    }
    if (inserted) {
        const uint32_t idx = comboIndex;
        GroupComboCpuState st;
        st.groups.assign(sharedKey.ids.begin(), sharedKey.ids.begin() + sharedKey.count);
        st.repeatedGroups = groups.repeatedGroups;
        if (key.count > 0) {
            st.rep = obj;
            st.linkedVisibility = visibilityGroup != 0;
            if (linkedTargets && !nativeMotion) {
                auto* pivot = linkedLists.front().pivot;
                const auto anchor = inspectGroups(pivot);
                if (motionKey(pivot, anchor.key) == sharedKey && !anchor.repeatedGroups && pivot->m_groupCount == anchor.key.count &&
                    pivot->m_tempOffsetXRelated == obj->m_tempOffsetXRelated &&
                    ctx.cls.mixedOptimizedObjects.contains(pivot) == optimizedMove) st.rep = pivot;
            }

            if ((layoutFallback == LiveDecoration::MotionTarget || journalFollowY || obj->m_isUIObject || audioScale || detachedDetail || detachedLayout ||
                 detachArea || (usesArea && !nativeMotion && !sampleAreaAffine && !gameplay &&
                     !pendingHeldFrame && !pendingBounds && !keepNativeObject && !requiresNativeOrder())) &&
                !groups.repeatedGroups && !mobileFont) {
                const auto matches = [&](GameObject* candidate) {
                    if (!candidate || candidate->m_classType != GameObjectClassType::Game ||
                        candidate->m_isUIObject != obj->m_isUIObject ||
                        candidate->m_tempOffsetXRelated != obj->m_tempOffsetXRelated ||
                        candidate->m_groupCount != key.count || inspectGroups(candidate).key != key ||
                        ctx.cls.mixedOptimizedObjects.contains(candidate) != optimizedMove) return false;
                    const auto route = ctx.cls.motionTargets.find(candidate);
                    if ((route == ctx.cls.motionTargets.end() ? nullptr : route->second.array) != motionArray)
                        return false;
                    if (candidate->m_positionXOffset != 0.f || candidate->m_positionYOffset != 0.f ||
                        candidate->m_hasGroupParentsString || (candidate->m_usesAudioScale && !audioScale)) return false;
                    if (linkedTargets && candidate != linkedLists.front().pivot) return false;
                    if (sampleNativePose || (replayKeyframe && !areaScale && !areaRotate))
                        return sameAxesAs(candidate) && sameHeight(candidate) &&
                            obj->m_positionX == candidate->m_positionX && obj->m_startPosition.x == candidate->m_startPosition.x;
                    return !sampleFollowY || journalFollowY || sameHeight(candidate);
                };
                if (linkedTargets && matches(linkedLists.front().pivot)) {
                    st.rep = linkedLists.front().pivot;
                } else {
                    for (int group : st.groups) {
                        if (static_cast<size_t>(group) >= ctx.layer->m_groups.size()) continue;
                        auto* list = ctx.layer->m_groups[group];
                        if (!list || !list->count()) continue;
                        auto* first = static_cast<GameObject*>(list->objectAtIndex(0));
                        if (ctx.cls.groupRepresentatives.contains(first) && matches(first)) {
                            st.rep = first;
                            break;
                        }
                    }
                }
            }
            st.repStartX = st.rep->m_positionX;
            st.repStartY = st.rep->m_positionY;
            st.scales = usesScale;
            if (sampleAreaAffine) {
                st.anchorPose = AnchorPose::Affine;
                st.absoluteAnchorPollAlways = true;
            } else if (individualMovePosition) {
                st.anchorPose = movingObliqueLeaf ? AnchorPose::Affine : AnchorPose::Position;

                st.absoluteAnchorPollAlways = hasGroup(Follows) || usesEnter ||
                    obj->m_hasGroupParent || obj->m_hasGroupParentsString || obj->m_hasAreaParent ||
                    obj->m_tempOffsetXRelated || groups.repeatedGroups || !hasGroup(Moves);
            } else if (sampleNativePose) st.anchorPose = AnchorPose::Full;

            else if (replayKeyframe && !areaScale && !areaRotate) st.anchorPose = AnchorPose::Axes;
            if (journalFollowY) {
                for (int group : st.groups)
                    if (ctx.graph.followYGroups.contains(group)) renderer.followYCombos_[group].push_back(idx);
            }
            if (sharedMotion) renderer.linkedMotionCombos_[motionArray].push_back(idx);
            st.hasRotated = false;
            st.optimizedMove = optimizedMove;
            st.precisePivotRotation = precisePivotRotation;
            st.areaModes = sampleAreaAffine ? 0u : objectAreaModes;
            st.sampleActivation = sampleAreaAffine;
            st.linkedArea = linkedTargets && areaGeometry;

            const auto link = [idx](auto& combos) {
                if (combos.empty() || combos.back() != idx) combos.push_back(idx);
            };
            for (const auto& list : linkedLists) {
                ctx.cls.linkedGroupsByCombo[idx].push_back(list.group);
                if (list.modes & kAreaGeometry) link(renderer.linkedAreaCombos_[list.targets]);
                if (list.modes & ~kAreaGeometry) link(renderer.linkedVisualCombos_[list.targets]);
            }

            if (!sampleNativePose && !individualMovePosition && !sampleAreaAffine &&
                (!renderer.shaderLevel_ || keepNativeObject || nativeMotion || (objectAreaModes & kAreaGeometry) ||
                 usesScale || rotates || hasGroup(Moves) || hasGroup(Follows))) {

                const bool journaledTranslation = hasGroup(MovesEased) && !hasGroup(MovesInstantly) &&
                    !hasGroup(Follows) && !gameplay &&
                    !rotates && !usesScale && !nativeMotion && !areaGeometry && !linkedArea &&
                    !obj->m_hasAreaParent && !obj->m_hasGroupParent && !obj->m_hasGroupParentsString &&
                    !obj->m_tempOffsetXRelated && !groups.repeatedGroups;

                const bool pollAlways = hasGroup(Follows) || nativeMotion || linkedArea ||
                    obj->m_hasAreaParent || obj->m_hasGroupParent || obj->m_hasGroupParentsString ||
                    obj->m_tempOffsetXRelated || groups.repeatedGroups;
                ctx.cls.positionAnchorCandidates.push_back({idx, journaledTranslation, pollAlways});
            }
        }
        renderer.comboCpu_.push_back(std::move(st));
        auto& combo = renderer.comboCpu_.back();
        for (uint8_t g = 0; g < sharedKey.count; ++g) {
            const int16_t gid = sharedKey.ids[g];
            if (const auto move = ctx.graph.authoredAreaMoves.find(gid); move != ctx.graph.authoredAreaMoves.end()) {
                const auto repeats = groupVisitCount(combo, gid);
                combo.areaMoveLimit[0] += move->second[0] * repeats;
                combo.areaMoveLimit[1] += move->second[1] * repeats;
            }
            renderer.groupToCombos_[gid].push_back(idx);
        }

        if (renderer.replayTransforms_ && !combo.scales && !combo.linkedArea && !combo.repeatedGroups &&
            (combo.areaModes & kAreaGeometry) == areaModeBit(GJAreaActionType::Move) &&
            (combo.areaMoveLimit[0] * ctx.layer->m_sectionXFactor >= 1.0 ||
             combo.areaMoveLimit[1] * ctx.layer->m_sectionYFactor >= 1.0)) {
            unsigned moves = 0;
            for (const auto group : combo.groups) {
                if (auto it = ctx.graph.singleAreaMove.find(group); it != ctx.graph.singleAreaMove.end())
                    moves += it->second ? 1u : 2u;
            }
            combo.tracksAreaMove = moves == 1;
            if (combo.tracksAreaMove) renderer.areaJournalModes_ |= areaModeBit(GJAreaActionType::Move);
        }
        if (key.count > 0 && combo.rep == obj) keepNativeObject = true;
    }
    if (obj->m_isUIObject && (keepNativeObject || pendingBounds)) {

        if constexpr (Observe) audit->row().block("UI group anchor", family("Anchor") | family("UI"));
        registerLiveFallback(obj, LiveDecoration::Anchor);
        return false;
    }
    if (pendingHeldFrame && keepNativeObject) {

        if constexpr (Observe) audit->row().block("held frame representative", family("Animation") | family("HeldFrame") | family("Anchor"));
        if (!registerLiveAtlasObject(obj, LiveDecoration::Animation))
            registerLiveFallback(obj, LiveDecoration::Animation);
        return false;
    }
    const bool anchoredBlock = !gameplay && additiveIntrinsicNoFade && (replayAdditiveBlock || additiveBlockEdge);
    if (keepNativeObject && (pulseNeedsDetachment || toggledShaderPivot || independentBlend || splitNormalDetail || detachedDetail ||
        (detailSprite && !detailHasTree && !childSprites.empty()) ||
        anchoredBlock)) {

        if constexpr (Observe) audit->row().blockers |= family("Anchor");
        if constexpr (Observe) {
            auto& r = audit->row();
            r.test(pulseNeedsDetachment, condition("anchor Toggle/Move"), family("Toggle") | family("Move"));
            r.test(toggledShaderPivot, condition("anchor pivot"), family("Scale"));
            r.test(independentBlend, condition("anchor independent blend"), family("DetailBlend"));
            r.test(splitNormalDetail, condition("anchor split detail"), family("DetailBlend"));
            r.test(detailSprite && !detailHasTree && !childSprites.empty(), condition("anchor detail children"), family("Detail"));
            r.test(anchoredBlock, condition("anchor no-fade"));
        }
        if (sharedMotion || (nativeMotion && obj->m_usesAudioScale)) {
            if constexpr (Observe) audit->row().block("native group representative", family("NativeMotion"));
            useLiveMotion();
        } else useLiveLayout("native group representative");
        return false;
    }
    if (rootVertexMod && (keepNativeObject || pendingBounds)) {
        if constexpr (Observe) audit->row().blockers |= family("Anchor");
        useLiveLayout("root vertex modification on native anchor");
        return false;
    }
    const bool classicGroupScale = journalScaledEnter && replaysClassicGeometry && ctx.graph.classicEnterScale[enterChannel];
    if (keepNativeObject && (requiresEnterDetachment || enterFadeUsesGroupScale || classicGroupScale)) {
        if constexpr (Observe) {
            audit->row().block("native Enter detachment", family("Enter") | family("Anchor"));
            audit->row().gates |= gate("native Enter detachment");
            audit->row().test(requiresEnterDetachment, condition("retained Enter"));
            audit->row().test(enterFadeUsesGroupScale, condition("retained Fade Scale"), family("Scale"));
            audit->row().test(classicGroupScale, condition("retained Classic Scale"), family("Scale"));
        }
        useLiveEffect(false, false, true);
        return false;
    }
    if (keepNativeObject && shadedDetailNeedsDetachment) {
        if constexpr (Observe) audit->row().blockers |= family("Detail") | family("Color");
        useLiveLayout("shaded detail effects");
        return false;
    }
    if (keepNativeObject && scaledEnterGeometry && (renderer.shaderLevel_ || scaleEnterChild)) {
        if constexpr (Observe) audit->row().blockers |= family("Enter") | family("Scale");
        useLiveLayout("scaled Enter geometry");
        return false;
    }
    if (keepNativeObject && !gameplay && (nativeMotion || pendingBounds || (usesArea && !sampleAreaAffine) || audioScale ||
        (exactOrdinaryFade && compositeShaderGlowFade) ||
        selfPivotMoveRotate || (exactEdgeFade && hasEnterTriggers && !hasOpacityOverride) ||
        !renderer.replayTransforms_ || (additiveShaderFade && exactEdgeFade))) {
        if constexpr (Observe) {
            auto& r = audit->row();
            r.block("native transform anchor", family("Anchor"));
            if (nativeMotion) r.blockers |= family("NativeMotion");
            if (pendingBounds) r.blockers |= family("Bounds");
            if (usesArea && !sampleAreaAffine) r.blockers |= family("Area");
            if (audioScale) r.blockers |= family("Audio");
            if (selfPivotMoveRotate) r.blockers |= family("Move") | family("Rotate");
            if (exactEdgeFade || (exactOrdinaryFade && compositeShaderGlowFade)) r.blockers |= family("EdgeFade");
        }
        if (!registerLiveAtlasObject(obj, LiveDecoration::Anchor)) {
            if constexpr (Observe) audit->row().skip("anchor atlas unavailable", family("Atlas"));
        }
        ++ctx.stats.rejProt;
        return false;
    }
    return true;
}

template bool GpuStaticRenderer::ClassificationPass<false>::effects();
template bool GpuStaticRenderer::ClassificationPass<true>::effects();
template bool GpuStaticRenderer::ClassificationPass<false>::selectCombo();
template bool GpuStaticRenderer::ClassificationPass<true>::selectCombo();

}
#endif
