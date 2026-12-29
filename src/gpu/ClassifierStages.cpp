#include "ClassifierStages.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/GJSpriteColor.hpp>

#include <algorithm>

using namespace geode::prelude;

namespace gdopti::gpu::setup {

using namespace group_flags;

GroupStage resolveGroupStage(uint32_t effects, bool nativeMotion) {
    GroupStage stage;
    stage.unsupportedEffect = (effects & Unsupported) != 0;

    stage.usesScale = (effects & Scale) != 0;
    stage.usesPivotScale = (effects & PivotScale) != 0;
    stage.usesReflectivePivotScale = (effects & ReflectivePivotScale) != 0;
    stage.usesSelfPivotDivideScale = (effects & SelfPivotDivideRotate) != 0;
    stage.nativeScale = (effects & NativeScale) != 0;

    stage.rotates = (effects & Rotate) != 0;

    stage.keyframe = nativeMotion && (effects & Keyframe) != 0;
    stage.advancedFollow = nativeMotion && (effects & AdvancedFollow) != 0;
    stage.followY = nativeMotion && (effects & FollowY) != 0;
    stage.dynamicRotate = nativeMotion && (effects & DynamicRotate) != 0;
    return stage;
}

AreaModes resolveAreaModes(uint32_t effects) {
    AreaModes area;
    area.modes = effects >> kAreaModeShift;
    area.geometry = area.modes & kAreaGeometry;
    area.usesArea = (effects & Area) != 0;
    area.nativeAreaGroup = (effects & NativeArea) != 0;
    area.linkedAreaGroup = (effects & LinkedArea) != 0;
    area.variance = (effects & AreaVariance) != 0;
    area.geometric = area.geometry != 0u;
    area.scale = (area.modes & areaModeBit(GJAreaActionType::Scale)) != 0u;
    area.rotate = (area.modes & areaModeBit(GJAreaActionType::Rotate)) != 0u;
    area.move = (area.modes & areaModeBit(GJAreaActionType::Move)) != 0u;
    area.fade = (area.modes & areaModeBit(GJAreaActionType::Fade)) != 0u;
    area.tint = (area.modes & areaModeBit(GJAreaActionType::Tint)) != 0u;
    return area;
}

std::string_view enterRejectionName(EnterRejection rejection) {
    switch (rejection) {
        case EnterRejection::None: return "none";
        case EnterRejection::Disabled: return "disabled";
        case EnterRejection::ChannelRange: return "channel range";
        case EnterRejection::NativeChannel: return "native channel";
        case EnterRejection::GameplayDetachment: return "gameplay detachment";
        case EnterRejection::ClassicScaleOffset: return "Classic scale offset";
        case EnterRejection::AffineGroupOverflow: return "affine group overflow";
        case EnterRejection::AffineAreaParent: return "affine Area parent";
        case EnterRejection::AffinePositionOffset: return "affine Y offset";
        case EnterRejection::AffineSkew: return "affine skew";
        case EnterRejection::AffineIgnoreAnchor: return "affine ignored anchor";
        case EnterRejection::TintHsvChild: return "Tint HSV child";
        case EnterRejection::VarianceIndex: return "variance index";
        case EnterRejection::BlackObject: return "black object";
        case EnterRejection::PositionOffset: return "X offset";
        case EnterRejection::GroupParent: return "group parent";
        case EnterRejection::Count: break;
    }
    return "unknown";
}

EnterStage resolveEnterStage(const EnterStageInput& in) {
    auto* obj = in.obj;
    const auto& graph = *in.graph;
    EnterStage stage;
    const size_t enterChannel = static_cast<size_t>(obj->m_enterChannel);
    stage.channel = enterChannel;
    stage.indexed = enterChannel < kEnterChannelCount;
    const bool indexed = stage.indexed;
    stage.affectedEnter = !obj->m_isDontEnter && !obj->m_ignoreEnter && in.authoredEnter;
    const bool affectedEnter = stage.affectedEnter;
    stage.needsEnterAffine = indexed && (graph.enterNonTint[enterChannel] || !obj->m_isDontFade);
    stage.stackedEnterScaleFade = indexed &&
        graph.enterScale[enterChannel] && graph.enterFade[enterChannel] && !obj->m_ignoreFade;

    const bool competingPose = in.nativeMotion || in.animatedAxes ||
        (in.effects & (Scale | NativeScale | Rotate | Keyframe | NativeArea | DynamicRotate)) ||
        ((in.effects >> kAreaModeShift) & kAreaGeometry);
    const bool stackedOrZero = stage.stackedEnterScaleFade || (indexed && graph.zeroLengthEnterChannels[enterChannel]);
    stage.requiresEnterDetachment = affectedEnter && indexed &&
        ((stackedOrZero && (!in.gameplay || competingPose)) || (in.easedClassicEnter && competingPose));
    stage.usesEnterVariance = affectedEnter && indexed && graph.enterVariance[enterChannel];

    const uint32_t effects = in.effects;
    stage.classicKeyframeScale = in.replaysClassicGeometry && graph.classicEnterScale[enterChannel] &&
        (effects & (Scale | Keyframe)) == (Scale | Keyframe) &&
        !(effects & (Unsupported | NativeScale | NativeArea | Area |
                     AdvancedFollow | FollowY | DynamicRotate)) &&
        graph.scaleJournal && !in.keepNativeObject &&
        !graph.enterScale[enterChannel] && !graph.enterRotate[enterChannel] &&
        !graph.mixedEnterOppositeStacks[enterChannel];

    const auto reject = [&](EnterRejection reason) {
        stage.rejection = reason;
        return false;
    };
    const auto composes = [&] {
        if (!affectedEnter) return false;
        if (!in.allowEnter) return reject(EnterRejection::Disabled);
        if (!indexed) return reject(EnterRejection::ChannelRange);
        if (in.nativeEnter) return reject(EnterRejection::NativeChannel);
        if (stage.requiresEnterDetachment && in.gameplay) return reject(EnterRejection::GameplayDetachment);

        if (in.replaysClassicGeometry && (obj->m_scaleXOffset != 0.0f || obj->m_scaleYOffset != 0.0f))
            return reject(EnterRejection::ClassicScaleOffset);
        if (stage.needsEnterAffine) {
            if (!(obj->m_groupCount <= in.keyCapacity)) return reject(EnterRejection::AffineGroupOverflow);

            if (obj->m_hasAreaParent && (!(effects & LinkedArea) || !resolveAreaModes(effects).geometric))
                return reject(EnterRejection::AffineAreaParent);
            if (obj->m_positionYOffset != 0.0f) return reject(EnterRejection::AffinePositionOffset);
            if (obj->getSkewX() != 0.0f || obj->getSkewY() != 0.0f) return reject(EnterRejection::AffineSkew);
            if (obj->isIgnoreAnchorPointForPosition()) return reject(EnterRejection::AffineIgnoreAnchor);
        }
        if (graph.enterTint[enterChannel] && std::ranges::any_of(in.childSprites, [](CCSprite* child) {
                return child->getTag() == 2;
            })) return reject(EnterRejection::TintHsvChild);
        if (stage.usesEnterVariance && (obj->m_varianceIndex < 0 ||
                static_cast<size_t>(obj->m_varianceIndex) + kLastEffectVarianceOffset >= in.varianceValues))
            return reject(EnterRejection::VarianceIndex);

        const bool blackMask = in.blackChildren && !in.keepNativeObject && !graph.enterTint[enterChannel];
        if (obj->m_isObjectBlack && !blackMask && !(in.shadedDetail && !in.keepNativeObject) &&
            (in.canBlend || obj->m_colorSprite || graph.enterTint[enterChannel] || !in.childSprites.empty()))
            return reject(EnterRejection::BlackObject);
        if (obj->m_positionXOffset != 0.0f) return reject(EnterRejection::PositionOffset);
        if (obj->m_hasGroupParent || obj->m_hasGroupParentsString) return reject(EnterRejection::GroupParent);
        return true;
    };
    stage.usesEnter = composes();
    stage.usesEnterAffine = stage.usesEnter && stage.needsEnterAffine;
    stage.unsupportedEnter = affectedEnter && !stage.usesEnter;

    const auto geometry = (effects >> kAreaModeShift) & kAreaGeometry;
    stage.scaledGeometry = stage.usesEnterAffine && (effects & Scale) && graph.scaleJournal &&
        (in.replaysClassicGeometry || graph.enterGeometry[enterChannel]) &&
        !(effects & (NativeScale | NativeArea | LinkedArea | Unsupported)) &&
        (!geometry || ((effects & PivotScale) && geometry == areaModeBit(GJAreaActionType::Rotate))) &&
        !in.keepNativeObject && !in.nativeMotion && !in.gameplay;
    return stage;
}

std::string_view detailRouteRejectionName(DetailRouteRejection rejection) {
    switch (rejection) {
        case DetailRouteRejection::None: return "none";
        case DetailRouteRejection::MissingChannel: return "missing detail channel";
        case DetailRouteRejection::NativeAnchor: return "native anchor";
        case DetailRouteRejection::BothDynamic: return "both channels dynamic";
        case DetailRouteRejection::AdditiveMainDynamicDetail: return "additive main over dynamic detail";
        case DetailRouteRejection::Count: break;
    }
    return "unknown";
}

ColorRoute resolveColorRoute(const ColorRouteInput& in) {
    auto* obj = in.obj;
    ColorRoute route;
    if (obj->m_baseColor) {
        route.colorID = obj->m_baseColor->m_colorID != 0 ? obj->m_baseColor->m_colorID : obj->m_baseColor->m_defaultColorID;
    }
    if (route.colorID < 0 || route.colorID >= static_cast<int>(kColorChannelCount)) return route;
    route.validChannel = true;
    const auto colorID = static_cast<size_t>(route.colorID);
    route.blending = in.initBlending[colorID] != 0;
    route.isDynBlend = in.dynamicBlending[colorID] != 0;
    const auto* detailColor = obj->m_detailColor;
    if (in.detailSprite && detailColor) {
        route.detailColorID = detailColor->m_colorID != 0 ? detailColor->m_colorID : detailColor->m_defaultColorID;
    }

    route.shadedDetail = in.detailSprite && route.detailColorID == kShadedDetailChannel;
    if (route.shadedDetail) route.detailColorID = route.colorID;
    if (in.detailSprite && (!detailColor || route.detailColorID < 0 ||
                            route.detailColorID >= static_cast<int>(kColorChannelCount))) {
        route.rejection = DetailRouteRejection::MissingChannel;
        return route;
    }
    const auto detailColorID = static_cast<size_t>(route.detailColorID);
    route.detailDynamicBlend = in.detailSprite && in.dynamicBlending[detailColorID];
    route.detailBlending = in.detailSprite && in.initBlending[detailColorID];
    route.independentBlend = in.detailSprite && route.detailColorID != route.colorID &&
        (route.isDynBlend || route.detailDynamicBlend);

    route.independentNormalDetail = route.independentBlend &&
        (route.isDynBlend || route.blending) && (route.detailDynamicBlend || !route.detailBlending);
    if (route.independentBlend) {
        if (in.keepNativeObject) route.rejection = DetailRouteRejection::NativeAnchor;
        else if (route.isDynBlend && route.detailDynamicBlend) route.rejection = DetailRouteRejection::BothDynamic;
        else if (!route.isDynBlend && route.blending && !obj->m_colorZLayerRelated)
            route.rejection = DetailRouteRejection::AdditiveMainDynamicDetail;
    }

    route.canBlend = route.blending || route.isDynBlend ||
        (in.detailSprite && (in.initBlending[detailColorID] || in.dynamicBlending[detailColorID]));
    return route;
}

}
