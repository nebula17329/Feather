#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRendererInternal.hpp"
#include <Geode/Geode.hpp>
#include "TriggerGraph.hpp"
#include <Geode/binding/TransformTriggerGameObject.hpp>
using namespace geode::prelude;
namespace gdopti::gpu {

bool setup::TriggerGraph::usesEnter(const GameObject& obj, unsigned side) const {
    return !obj.m_isDontEnter && !obj.m_ignoreEnter && size_t(obj.m_enterChannel) < kEnterChannelCount &&
           enterSides[side][obj.m_enterChannel];
}

static bool directEffect(const EnterEffectObject& e, int kind) {
    if (!(e.m_deadzone >= 0.f && e.m_deadzone < 1.f) ||
        e.m_length <= std::abs(int64_t(e.m_lengthVariance)) ||
        (e.m_easeOutEnabled && (e.m_easingInType != e.m_easingOutType || e.m_easingInRate != e.m_easingOutRate)))
        return false;
    if (kind == 0 && e.m_relative) return false;
    if (kind == 4) return !e.m_hsvEnabled || (std::abs(e.m_hsvValue.h) <= 360.f &&
        std::isfinite(e.m_hsvValue.s) && std::isfinite(e.m_hsvValue.v));
    return e.m_easingInBuffer >= 0 || e.m_easingInBuffer == -1 ||
           (e.m_easingInBuffer == -2 && int(e.m_easingInType) == 3 && e.m_easingInRate == 2.f);
}

void GpuStaticRenderer::buildTriggerGraph(setup::TriggerGraph& graph) {

    std::unordered_map<int, std::vector<int>> edges;
    for (const auto& remap : layer_->m_spawnRemapTriggers) {
        for (auto [source, target] : remap) {
            ++graph.remapCount;
            if (source > 0 && target > 0 && source != target) edges[source].push_back(target);
        }
    }
    std::unordered_map<int, std::vector<int>> destinations;
    const auto visit = [&](int source, auto apply) {
        if (source <= 0) return;
        apply(source, false);
        if (!edges.contains(source)) return;
        auto [it, fresh] = destinations.try_emplace(source);
        auto& targets = it->second;
        if (fresh) {
            std::unordered_set<int> seen{source};
            const auto expand = [&](int group) {
                if (auto e = edges.find(group); e != edges.end())
                    for (int target : e->second)
                        if (seen.insert(target).second) targets.push_back(target);
            };
            expand(source);
            for (size_t i = 0; i < targets.size(); ++i) expand(targets[i]);
        }
        for (int target : targets) apply(target, true);
    };
    for (auto* entry : CCArrayExt<CCObject*>(layer_->m_objects)) {
        auto* obj = entry ? typeinfo_cast<GameObject*>(entry) : nullptr;
        if (!obj) continue;
        graph.hasMirrorPortals |= obj->m_objectType == GameObjectType::InverseMirrorPortal ||
                                  obj->m_objectType == GameObjectType::NormalMirrorPortal;
        const int id = obj->m_objectID;
        auto z = obj->m_zLayer == ZLayer::Default ? obj->m_defaultZLayer : obj->m_zLayer;
        if (z == ZLayer::Default) z = ZLayer::B1;
        ++graph.depthCounts[{int(z), obj->m_zOrder ? obj->m_zOrder : obj->m_defaultZOrder}];
        auto* effect = typeinfo_cast<EffectGameObject*>(obj);
        const auto asEnter = [&]() -> EnterEffectObject* {
#ifdef GEODE_IS_MACOS

            if (!effect || std::string_view(geode::cast::getRuntimeTypeName(effect)) != "17EnterEffectObject")
                return nullptr;
            return static_cast<EnterEffectObject*>(effect);
#else
            return typeinfo_cast<EnterEffectObject*>(obj);
#endif
        };
        if (id == 899) {
            const int channel = obj->m_targetColor;
            if (channel > 0 && size_t(channel) < kColorChannelCount && !channelAlwaysBlends(channel)) {
                const auto* sprite = replayColorSprite(layer_->m_effectManager, channel);
                if (!effect || replayChannelBlends(channel, sprite) != effect->m_usesBlending)
                    graph.dynamicBlending[channel] = 1;
            }
            continue;
        }

        const bool custom = id >= 3017 && id <= 3021;
        const bool classic = (id >= 22 && id <= 28) || (id >= 55 && id <= 59);
        if (classic || id == 1915 || custom) {
            auto* enter = asEnter();
            const int channel = enter ? enter->m_enterChannel : obj->m_enterChannel;
            auto& ids = graph.enterIds;
            if (debug_ && id != 22 && std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
            if (enter && id == 55 && size_t(channel) < kEnterChannelCount) {
                if (!graph.randomEnterChannels[channel]) graph.firstRandom[channel] = obj->m_positionX;
                graph.lastRandom[channel] = std::max(graph.lastRandom[channel], float(obj->m_positionX));
                graph.randomEnterChannels.set(channel);
                graph.firstRandom[channel] = std::min(graph.firstRandom[channel], float(obj->m_positionX));
                if (enter->m_isSpawnTriggered || enter->m_isTouchTriggered || !std::isfinite(obj->m_positionX))
                    graph.nativeEnterChannels.insert(channel);
            }
            if (!enter || size_t(channel) >= kEnterChannelCount || enter->m_enterType < 0 ||
                enter->m_enterType > 2 || (custom && !directEffect(*enter, id - 3017))) {
                graph.nativeEnterChannels.insert(channel);
                continue;
            }
            if (id == 22 && !enter->m_enterType && !enter->m_isSpawnTriggered && !enter->m_isTouchTriggered)
                graph.resetAfterRandom[channel] = std::max(graph.resetAfterRandom[channel], float(obj->m_positionX));
            if (id != 22) {
                graph.affectedEnterChannels.insert(channel);
                if (custom) graph.enterGeometry.set(channel, graph.enterGeometry[channel] || id <= 3019);
                if (classic) graph.classicEnterGeometry.set(channel);
                if (id == 1915) graph.noFadeEnterChannels.set(channel);
                if (id == 3018) graph.enterRotate[channel] = true;
                if (id == 3018 || id == 3019) graph.enterScale[channel] = true;
                for (int side = 0; side < 2; ++side)
                    if (!enter->m_enterType || enter->m_enterType == side + 1)
                        graph.enterSides[side].set(channel);
            }
            continue;
        }

        if (id >= 3011 && id <= 3016) continue;

        switch (id) {
            case 1268: case 1616: case 1912: case 2068:
            case 3605: case 3607: case 3608: case 3614: case 3615:
                continue;
        }
        if (id == 3023 && debug_ && std::find(graph.enterIds.begin(), graph.enterIds.end(), id) == graph.enterIds.end())
            graph.enterIds.push_back(id);
        if (id >= 3022 && id <= 3024) continue;
        const bool toggle = id == 1049 || id == 1594 || id == 1595 || id == 1611 ||
                            id == 1811 || id == 1812 || id == 1815;
        const auto block = [&](int group, bool remapped, bool pivot = false, bool linked = false) {
            graph.unsupportedGroups.insert(group);
            if (debug_) {

                const bool pivotTarget = !pivot && (id == 1346 || id == 2067) && effect && effect->m_centerGroupID;
                const setup::TriggerGraph::Blocker cause{id, remapped, pivot, linked, pivotTarget};
                auto [it, fresh] = graph.blockers.try_emplace(group, cause);
                if (!fresh && it->second.remapped && !remapped) it->second = cause;
            }
        };
        if (!effect) {
            if (toggle || id == 1006 || id == 1007 || id == 901 || id == 1346 || id == 1347 || id == 1814 || id == 2067 ||
                (id >= 3006 && id <= 3010) || id == 3016 || id == 3032 || id == 3033)
                block(0, false);
            continue;
        }
        if (id == 1006 && !effect->m_pulseTargetType) continue;
        if (!toggle && id != 1006 && id != 1007) {
            const auto protect = [&](int group, bool remapped) {

                if (remapped || layer_->m_groupParents.contains(group)) block(group, remapped, true);
            };
            visit(effect->m_centerGroupID, protect);
            if (id == 901 && effect->m_useMoveTarget) visit(effect->m_targetModCenterID, protect);
            if (id == 1346) visit(effect->m_rotationTargetID, protect);
        }
        const int options = 100 + 10 * effect->m_ignoreGroupParent + effect->m_ignoreLinkedObjects;

        auto* scale = id == 2067 ? static_cast<TransformTriggerGameObject*>(effect) : nullptr;
        visit(effect->m_targetGroupID, [&](int group, bool remapped) {
            if (group > 32767) return;
            auto route = layer_->m_targetGroups.find(options * 1'000'000 + group);
            if (route != layer_->m_targetGroups.end() && route->second.first > 0)
                return block(group, remapped, false, true);
            if (id >= 3006 && id <= 3010) {
                auto* area = asEnter();
                if (!area || area->m_directionType < 0 || area->m_directionType > 2 ||
                    !directEffect(*area, id - 3006) || area->m_specialTarget < -3)
                    return block(group, remapped);
                if (id == 3006 && (area->m_specialTarget < 0 || area->m_centerGroupID < 0))
                    graph.playerAreaMove.insert(group);
                if (id == 3006 && (graph.areaModes[group] & areaModeBit(GJAreaActionType::Move)))
                    graph.repeatedMove.insert(group);
                graph.areaGroups.insert(group);
                graph.areaModes[group] |= 1u << (id - 3006);
                return;
            }

            if (id == 1347 || (id == 901 && !effect->m_isSilent))
                graph.moveGroups.insert(group);
            else if (toggle) graph.toggleGroups.insert(group);
            else if (id == 1007) graph.alphaGroups.insert(group);
            else if (id == 1006 && effect->m_pulseTargetType == 1 &&
                     (effect->m_pulseMode == 0 || effect->m_pulseMode == 1)) return;
            else if (id == 1346 && effect->m_centerGroupID >= 0 &&
                     !effect->m_useMoveTarget && !effect->m_rotationTargetID && !effect->m_isDynamicMode &&
                     !effect->m_isDirectionFollowSnap360 && !effect->m_isSilent)
                graph.rotatingGroups[group] = setup::EitherTurn;
            else if (scale && scale->m_centerGroupID >= 0 && !scale->m_isDynamicMode && !scale->m_useMoveTarget &&
                     !scale->m_onlyMove && !scale->m_divideX && !scale->m_divideY && !scale->m_relativeRotation &&
                     !scale->m_relativeScale && !scale->m_property450 && !scale->m_property451 &&
                     !scale->m_isSilent && scale->m_objectScaleX > 0 && scale->m_objectScaleY > 0 &&
                     std::isfinite(scale->m_objectScaleX) && std::isfinite(scale->m_objectScaleY))
                graph.scaleGroups.insert(group);
            else block(group, remapped);
        });
    }
    for (size_t c = 0; c < kEnterChannelCount; ++c)
        if (graph.resetAfterRandom[c] <= graph.lastRandom[c])
            graph.resetAfterRandom[c] = std::numeric_limits<float>::infinity();
    dynamicChannels_ = graph.dynamicBlending;
}

}
#else
#include "TriggerGraph.hpp"
#include "../AreaOptimization.hpp"
#include "GpuInitContext.hpp"

#include "../ScaleOptimization.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/EffectGameObject.hpp>
#include <Geode/binding/EnterEffectObject.hpp>
#include <Geode/binding/GJEffectManager.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/ParticleGameObject.hpp>
#include <Geode/binding/TransformTriggerGameObject.hpp>

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace geode::prelude;

namespace gdopti::gpu {
namespace setup {
namespace {

bool supportsEasing(EasingType easing) {
    return easing >= EasingType::None && easing <= EasingType::BackOut;
}

RotationDirection rotationDirection(const EffectGameObject& effect, int centerGroup) {

    const auto easing = effect.m_easingType;
    if (centerGroup || effect.m_isDynamicMode || effect.m_useMoveTarget || effect.m_isDirectionFollowSnap360 ||
        (easing != EasingType::None && (easing < EasingType::EaseInOut || easing > EasingType::EaseOut ||
         !std::isfinite(effect.m_easingRate) || effect.m_easingRate <= 0.f))) return EitherTurn;
    const float angle = static_cast<float>(effect.m_times360) * 360.f + effect.m_rotationDegrees;
    if (!std::isfinite(angle) || angle == 0.f) return EitherTurn;
    return angle > 0.f ? PositiveTurn : NegativeTurn;
}

bool supportsScaleFactor(float factor, bool divide) {
    if (!std::isfinite(factor) || factor == 0.0f) return false;
    return !divide || std::abs(1.0 / factor) <= std::numeric_limits<float>::max();
}

bool hasEnterVariance(const EnterEffectObject& effect) {
    return effect.m_lengthVariance || effect.m_offsetVariance ||
        effect.m_moveXVariance || effect.m_moveYVariance ||
        effect.m_moveDistanceVariance || effect.m_moveAngleVariance ||
        effect.m_areaRotationVariance || effect.m_areaScaleXVariance || effect.m_areaScaleYVariance;
}

bool supportsEnter(const EnterEffectObject& effect) {
    const bool zeroLength = effect.m_length == 0 && effect.m_lengthVariance == 0;
    if (effect.m_enterType < 0 || effect.m_enterType > 2 ||
        (!zeroLength && effect.m_length <= std::abs(static_cast<int64_t>(effect.m_lengthVariance))) ||
        !supportsEasing(effect.m_easingInType) || !std::isfinite(effect.m_easingInRate) ||
        !(effect.m_deadzone >= 0.0f && effect.m_deadzone < 1.0f)) return false;

    switch (effect.m_objectID) {
        case 3017:
        case 3020:
            return true;
        case 3018:
            return std::isfinite(effect.m_areaRotation) && std::isfinite(effect.m_areaRotationVariance);
        case 3019:
            return std::isfinite(effect.m_areaScaleX) && std::isfinite(effect.m_areaScaleY) &&
                std::isfinite(effect.m_areaScaleXVariance) && std::isfinite(effect.m_areaScaleYVariance);
        case 3021:
            return effect.m_hsvEnabled
                ? std::abs(effect.m_hsvValue.h) <= 360.0f &&
                    std::isfinite(effect.m_hsvValue.s) && std::isfinite(effect.m_hsvValue.v)
                : effect.m_areaTint >= 0.0f && effect.m_areaTint <= 1.0f;
        default:
            return false;
    }
}

bool supportsDirectAreaEdit(const EnterEffectObject& edit) {

    return (edit.m_length == -99 || edit.m_length >= 0) &&
        (edit.m_lengthVariance == -99 || edit.m_lengthVariance >= 0) &&
        (edit.m_deadzone == -99.0f || (edit.m_deadzone >= 0.0f && edit.m_deadzone < 1.0f)) &&
        std::isfinite(edit.m_modFront) && std::isfinite(edit.m_modBack);
}

}

bool linkedAreaReplayCompatible() {
    return gdopti::linkedAreaTransformsCompatible();
}

}

using namespace setup;

void GpuStaticRenderer::snapshotChannelBlending(InitContext& ctx) {
    auto& layer = ctx.layer;
    auto& blackCapableChannels = ctx.graph.blackCapableChannels;
    auto& authoredBlackAdditiveChannels = ctx.graph.authoredBlackAdditiveChannels;

    initBlending_.assign(kColorChannelCount, 0);
    if (auto* effects = layer->m_effectManager) {
        for (size_t id = 1; id < kColorChannelCount; ++id) {
            initBlending_[id] = channelBlends(*effects, static_cast<int>(id));
            if (shaderLevel_ && activeChannelColor(*effects, static_cast<int>(id)) == ccc3(0, 0, 0)) {
                blackCapableChannels.set(id);
                if (initBlending_[id]) authoredBlackAdditiveChannels.set(id);
            }
        }
    }
}

void GpuStaticRenderer::buildTriggerGraph(InitContext& ctx) {
    auto& layer = ctx.layer;
    auto& profileLoad = ctx.profileLoad;
    auto& count = ctx.count;
    auto& arr = ctx.arr;
    auto& approximateTransforms = ctx.approximateTransforms;
    auto& allowScale = ctx.allowScale;
    auto& allowArea = ctx.allowArea;
    auto& allowEnter = ctx.allowEnter;
    auto& allowRandomEnter = ctx.allowRandomEnter;
    auto& blackCapableChannels = ctx.graph.blackCapableChannels;
    auto& dynamicBlending = ctx.graph.dynamicBlending;
    auto& unsupportedGroups = ctx.graph.unsupportedGroups;
    auto& particleGroupMembers = ctx.graph.particleGroupMembers;
    auto& spawnedInstantMoves = ctx.graph.spawnedInstantMoves;
    auto& affectedEnterChannels = ctx.graph.affectedEnterChannels;
    auto& enterNonTint = ctx.graph.enterNonTint;
    auto& enterTint = ctx.graph.enterTint;
    auto& enterVariance = ctx.graph.enterVariance;
    auto& enterScale = ctx.graph.enterScale;
    auto& enterFade = ctx.graph.enterFade;
    auto& enterRotate = ctx.graph.enterRotate;
    auto& zeroLengthEnterChannels = ctx.graph.zeroLengthEnterChannels;
    auto& enterGeometry = ctx.graph.enterGeometry;
    auto& nativeEnterChannels = ctx.graph.nativeEnterChannels;
    auto& randomEnterChannels = ctx.graph.randomEnterChannels;
    auto& basicEnterChannels = ctx.graph.basicEnterChannels;
    auto& defaultFadeEnterChannels = ctx.graph.defaultFadeEnterChannels;
    auto& noFadeEnterChannels = ctx.graph.noFadeEnterChannels;
    auto& classicEnterGeometry = ctx.graph.classicEnterGeometry;
    auto& classicEnterScale = ctx.graph.classicEnterScale;
    auto& mixedEnterChannels = ctx.graph.mixedEnterChannels;
    auto& mixedEnterOppositeStacks = ctx.graph.mixedEnterOppositeStacks;
    auto& scaleGroups = ctx.graph.scaleGroups;
    std::unordered_set<int> axisScaleGroups;
    auto& pivotScaleGroups = ctx.graph.pivotScaleGroups;
    auto& reflectivePivotScaleGroups = ctx.graph.reflectivePivotScaleGroups;
    auto& selfPivotDivideScaleGroups = ctx.graph.selfPivotDivideScaleGroups;
    auto& externalPivotDivideScaleGroups = ctx.graph.externalPivotDivideScaleGroups;
    auto& nativeScaleGroups = ctx.graph.nativeScaleGroups;
    auto& rotatingGroups = ctx.graph.rotatingGroups;
    auto& selfPivotRotateGroups = ctx.graph.selfPivotRotateGroups;
    auto& scaleRelativeRotationGroups = ctx.graph.scaleRelativeRotationGroups;
    auto& scaleJournal = ctx.graph.scaleJournal;
    auto& areaGroups = ctx.graph.areaGroups;
    auto& nativeAreaGroups = ctx.graph.nativeAreaGroups;
    auto& areaModes = ctx.graph.areaModes;
    auto& linkedAreaRoutes = ctx.graph.linkedAreaRoutes;
    auto& routedDirectArea = ctx.graph.routedDirectArea;
    auto& areaVarianceGroups = ctx.graph.areaVarianceGroups;
    auto& expandedAreaGroups = ctx.graph.expandedAreaGroups;
    auto& editedAreaMoveTargets = ctx.graph.editedAreaMoveTargets;
    auto& authoredAreaMoves = ctx.graph.authoredAreaMoves;
    auto& areaMoveRoutes = ctx.graph.areaMoveRoutes;
    auto& areaTriggerGates = ctx.graph.areaTriggerGates;
    auto& scaleTriggerGates = ctx.graph.scaleTriggerGates;
    auto& singleAreaMove = ctx.graph.singleAreaMove;
    auto& exactSteppedAreaRotate = ctx.graph.exactSteppedAreaRotate;
    auto& singleAreaRotate = ctx.graph.singleAreaRotate;
    auto& areaScaleTriggers = ctx.graph.areaScaleTriggers;
    auto& linkedAreaTargets = ctx.graph.linkedAreaTargets;
    auto& linkedAreaOrigins = ctx.graph.linkedAreaOrigins;
    auto& nativeLinkedAreaTargets = ctx.graph.nativeLinkedAreaTargets;
    auto& groupFollowGroups = ctx.graph.groupFollowGroups;
    auto& moveGroups = ctx.graph.moveGroups;
    auto& easedMoveGroups = ctx.graph.easedMoveGroups;
    auto& instantMoveGroups = ctx.graph.instantMoveGroups;
    auto& instantAndEasedMoveGroups = ctx.graph.instantAndEasedMoveGroups;
    auto& toggleGroups = ctx.graph.toggleGroups;
    auto& startupMoveGroups = ctx.graph.startupMoveGroups;
    auto& nativeMotionGroups = ctx.graph.nativeMotionGroups;
    auto& keyframeGroups = ctx.graph.keyframeGroups;
    auto& advancedFollowGroups = ctx.graph.advancedFollowGroups;
    auto& followYGroups = ctx.graph.followYGroups;
    auto& dynamicRotateGroups = ctx.graph.dynamicRotateGroups;
    auto& enhancedAnimationGroups = ctx.graph.enhancedAnimationGroups;
    auto& sharedMotionRoutes = ctx.graph.sharedMotionRoutes;
    auto& incompatibleMotionRoutes = ctx.graph.incompatibleMotionRoutes;
    auto& remappedPivots = ctx.graph.remappedPivots;
    auto& hasMirrorPortals = ctx.graph.hasMirrorPortals;

    std::array<uint8_t, kEnterChannelCount> basicEnterSides{};
    std::array<uint8_t, kEnterChannelCount> customEnterGeometrySides{};
    struct LinkedGroup {
        int group;
        uint32_t modes = 0;
        bool compatible = true;
    };
    std::unordered_map<int, LinkedGroup> linkedGroups;
    std::unordered_map<int, int> routesByGroup;
    std::unordered_set<int> directAreaGroups;

    std::unordered_map<int, std::vector<int>> spawnRemapEdges;
    for (const auto& remap : layer->m_spawnRemapTriggers) {
        for (const auto& [source, target] : remap) {
            if (source != target) spawnRemapEdges[source].push_back(target);
        }
    }

    std::bitset<65536> remapSources;
    for (const auto& [source, targets] : spawnRemapEdges) {
        if (static_cast<size_t>(source) < remapSources.size()) remapSources[source] = true;
    }
    std::unordered_map<int, std::vector<int>> spawnRemapClosure;
    const auto remapDestinations = [&](int source) -> const std::vector<int>& {
        const auto [entry, inserted] = spawnRemapClosure.try_emplace(source);
        auto& closure = entry->second;
        if (inserted) {
            std::unordered_set<int> seen{source};
            const auto append = [&](int group) {
                if (const auto next = spawnRemapEdges.find(group); next != spawnRemapEdges.end()) {
                    for (int target : next->second) {
                        if (seen.insert(target).second) closure.push_back(target);
                    }
                }
            };
            append(source);
            for (size_t i = 0; i < closure.size(); ++i) append(closure[i]);
        }
        return closure;
    };
    std::unordered_set<int> unpropagatedRemapTargets;
    std::map<int, size_t> spawnRemapTriggerCounts;

    std::vector<std::pair<int, int>> remapRoutes;
    size_t remappedTriggerRoutes = 0;
    const auto canToggle = [](int id) {
        return id == 1049 || id == 1594 || id == 1595 || id == 1611 || id == 1811 || id == 1812 || id == 1815;
    };
    InitCast<EffectGameObject> asEffect;
    InitCast<ParticleGameObject> asParticle;
    const auto recordSpawnRemap = [&](GameObject* obj) {
        if (spawnRemapEdges.empty()) return;
        auto* effect = asEffect(obj);
        if (!effect) return;
        const int id = obj->m_objectID;
        const int group = effect->m_targetGroupID;
        const auto canRemap = [&](int source) {
            return source > 0 && (static_cast<size_t>(source) < remapSources.size()
                ? remapSources[source] : spawnRemapEdges.contains(source));
        };
        const bool targetRemaps = canRemap(group);
        const bool centerRemaps = canRemap(effect->m_centerGroupID);
        const bool extraPivotRemaps = (id == 901 && canRemap(effect->m_targetModCenterID)) ||
            (id == 1346 && canRemap(effect->m_rotationTargetID));
        if (!(targetRemaps || centerRemaps || extraPivotRemaps)) return;
        ++spawnRemapTriggerCounts[id];

        if (id == 1007 || id == 1006 || id == 899 || id == 1268 ||
            id == 1912 || id == 2068 || id == 1616 || GameObject::isBasicEnterEffect(id) ||
            (id >= 3017 && id <= 3024)) return;

        if (canToggle(id)) {
            if (targetRemaps) {
                const auto& destinations = remapDestinations(group);
                toggleGroups.insert(destinations.begin(), destinations.end());
            }
            return;
        }

        if ((id == 901 || id == 1347 || id == 1585) && !centerRemaps && !extraPivotRemaps) return;

        if (id >= 3011 && id <= 3015) return;

        const bool scannedByGroup = id == 901 || id == 1347 || id == 1585 || id == 1346 || id == 2067 ||
            id == 1814 || id == 3016 || id == 3032 || id == 3033 || (id >= 3006 && id <= 3010);
        if (group > 0 && !scannedByGroup) {
            if (centerRemaps || extraPivotRemaps) unpropagatedRemapTargets.insert(group);
            if (targetRemaps) {
                const auto& destinations = remapDestinations(group);
                unpropagatedRemapTargets.insert(destinations.begin(), destinations.end());
            }
        } else if (group > 0 && (targetRemaps || centerRemaps)) {
            const int center = effect->m_centerGroupID;
            const auto routesFrom = [&](int source, bool remaps) {
                std::vector<int> routes{source};
                if (remaps) {
                    const auto& destinations = remapDestinations(source);
                    routes.insert(routes.end(), destinations.begin(), destinations.end());
                }
                return routes;
            };

            const bool usesCenter = id == 1346 || id == 2067 || (id >= 3006 && id <= 3010);
            const auto targets = routesFrom(group, targetRemaps);
            const auto centers = routesFrom(center, centerRemaps && usesCenter);
            for (int target : targets) {
                for (int pivot : centers) {
                    if (target != group || pivot != center) remapRoutes.emplace_back(target, pivot);
                }
            }
            remappedTriggerRoutes += remapRoutes.size();
        }
        if (id == 901 || id == 1346 || id == 1347 || id == 2067 || id == 3016 ||
            (id >= 3006 && id <= 3010)) {
            const auto protectPivot = [&](int pivot) {
                if (!canRemap(pivot)) return;
                remappedPivots.insert(pivot);
                const auto& destinations = remapDestinations(pivot);
                remappedPivots.insert(destinations.begin(), destinations.end());
            };
            protectPivot(effect->m_centerGroupID);
            if (id == 901) protectPivot(effect->m_targetModCenterID);
            if (id == 1346) protectPivot(effect->m_rotationTargetID);
        }
    };
    std::set<int> areaEditTriggerGroups;
    std::unordered_set<int> areaEditEffectIds;
    std::set<int> directEditTriggerGroups;
    std::unordered_set<int> directEditEffectIds;
    struct AreaTriggerRoute {
        const EnterEffectObject* area;
        int group;
        int center;
        bool remapped;
    };
    std::vector<AreaTriggerRoute> areaTriggers;

    const auto scanTrigger = [&](GameObject* obj, int targetGroup, int centerGroup, bool remapped) {
        const int id = obj->m_objectID;
        if (id >= 3011 && id <= 3015) {
            if (auto* edit = typeinfo_cast<EnterEffectObject*>(obj)) {
                const bool directEdit = supportsDirectAreaEdit(*edit);
                if (edit->m_useEffectID) {
                    auto& effectIds = directEdit ? directEditEffectIds : areaEditEffectIds;
                    effectIds.insert(targetGroup);
                    const auto& destinations = remapDestinations(targetGroup);
                    effectIds.insert(destinations.begin(), destinations.end());
                } else {
                    (directEdit ? directEditTriggerGroups : areaEditTriggerGroups).insert(targetGroup);
                }
            }
        } else if (id == 899) {
            if (auto* eobj = asEffect(obj)) {
                const auto cid = static_cast<size_t>(obj->m_targetColor);
                if (cid == 0 || cid >= kColorChannelCount) return;
                if (shaderLevel_ &&
                    (eobj->m_copyColorID > 0 || eobj->m_triggerTargetColor == ccc3(0, 0, 0))) {
                    blackCapableChannels.set(cid);
                }
                if (!channelAlwaysBlends(static_cast<int>(cid))) {
                    const uint8_t trigBlend = eobj->m_usesBlending ? 1 : 0;
                    if (trigBlend != initBlending_[cid]) dynamicBlending[cid] = 1;
                }
            }
        } else if (id == 901 || canToggle(id)) {
            if (auto* effect = asEffect(obj); effect && targetGroup > 0) {
                (id == 901 ? moveGroups : toggleGroups).insert(targetGroup);
                if (id == 901 && effect->m_duration == 0.0f) {
                    instantMoveGroups.insert(targetGroup);
                    if (shaderLevel_ && effect->m_isSpawnTriggered) {
                        const auto d = effect->m_moveOffset;
                        auto& track = spawnedInstantMoves[targetGroup];
                        const std::array directions{d.x, -d.x, d.y, -d.y};
                        for (size_t axis = 0; axis < directions.size(); ++axis) {
                            if (directions[axis] <= 0.0f) continue;
                            ++track.count[axis];
                            track.largest[axis] = std::max(track.largest[axis], directions[axis]);
                        }
                    }
                    if (effect->m_positionX < 0.0) startupMoveGroups.insert(targetGroup);
                } else if (id == 901 && effect->m_easingType != EasingType::None) {
                    easedMoveGroups.insert(targetGroup);
                }
            }
        } else if (id == 1585) {
            if (auto* animate = asEffect(obj); animate && targetGroup > 0)
                enhancedAnimationGroups.insert(targetGroup);
        } else if (id == 1347 || id == 1814 || id == 3016 || id == 3032 || id == 3033) {
            if (auto* effect = asEffect(obj); effect && targetGroup > 0) {
                const auto group = targetGroup;
                (id == 1347 ? groupFollowGroups : nativeMotionGroups).insert(group);
                if (id == 3033) keyframeGroups.insert(group);
                if (id == 1814) {
                    followYGroups.insert(group);

                    if (effect->m_duration <= 0.f || effect->m_targetPlayer2 || effect->m_followYDelay != 0.f ||
                        !(effect->m_followYSpeed > 0.f && effect->m_followYSpeed <= 1.f) ||
                        effect->m_followYOffset != 0 || effect->m_followYMaxSpeed != 0.f)
                        ctx.graph.constrainedFollowYGroups.insert(group);
                }
                if (id == 3016) {
                    advancedFollowGroups.insert(group);
                    const auto* follow = static_cast<const AdvancedFollowTriggerObject*>(effect);
                    const int route = effectTargetIndex(layer, *effect, targetGroup);
                    const auto [entry, inserted] = sharedMotionRoutes.try_emplace(group, route);
                    if (route <= 0 || follow->m_rotateDirection || (!inserted && entry->second != route))
                        incompatibleMotionRoutes.insert(group);
                } else if (id != 1347 && id != 3032 && id != 3033) {
                    incompatibleMotionRoutes.insert(group);
                }
            }
        } else if (id == 1346) {
            if (auto* effect = asEffect(obj); effect && targetGroup > 0) {
                if (allowScale) rotatingGroups[targetGroup] |= rotationDirection(*effect, centerGroup);
                if (shaderLevel_ && centerGroup == targetGroup) {
                    selfPivotRotateGroups.insert(targetGroup);
                }

                if (effect->m_isDynamicMode) {
                    nativeMotionGroups.insert(targetGroup);
                    dynamicRotateGroups.insert(targetGroup);
                    incompatibleMotionRoutes.insert(targetGroup);
                }
            }
        } else if (id == 2067) {
            if (auto* effect = asEffect(obj); effect && targetGroup > 0) {
                auto* trigger = allowScale ? typeinfo_cast<TransformTriggerGameObject*>(obj) : nullptr;
                if (allowScale && trigger && (!trigger->m_onlyMove || centerGroup > 0) &&
                    supportsEasing(trigger->m_easingType) &&
                    std::isfinite(trigger->m_easingRate) &&
                    trigger->m_property450 == 0 && trigger->m_property451 == 0 &&
                    supportsScaleFactor(trigger->m_objectScaleX, trigger->m_divideX) &&
                    supportsScaleFactor(trigger->m_objectScaleY, trigger->m_divideY)) {
                    scaleGroups.insert(targetGroup);
                    if (trigger->m_onlyMove) ctx.graph.positionOnlyScaleGroups.insert(targetGroup);
                    else axisScaleGroups.insert(targetGroup);
                    if (trigger->m_relativeRotation) scaleRelativeRotationGroups.insert(targetGroup);
                    if (centerGroup > 0) {
                        pivotScaleGroups.insert(targetGroup);
                        if (centerGroup == targetGroup &&
                            (trigger->m_divideX || trigger->m_divideY)) {
                            selfPivotDivideScaleGroups.insert(targetGroup);
                        } else if (trigger->m_divideX && trigger->m_divideY &&
                            trigger->m_easingType >= EasingType::ElasticInOut &&
                            trigger->m_easingType <= EasingType::ElasticOut) {
                            externalPivotDivideScaleGroups.insert(targetGroup);
                        }

                        const auto easing = trigger->m_easingType;
                        if (trigger->m_relativeRotation || trigger->m_relativeScale ||
                            trigger->m_objectScaleX < 0.0f || trigger->m_objectScaleY < 0.0f ||
                            (easing >= EasingType::ElasticInOut && easing <= EasingType::ElasticOut) ||
                            easing == EasingType::ExponentialIn || easing >= EasingType::BackInOut) {
                            reflectivePivotScaleGroups.insert(targetGroup);
                        }
                    }
                } else {
                    nativeScaleGroups.insert(targetGroup);
                    unsupportedGroups.insert(targetGroup);
                    scaleTriggerGates[targetGroup] |= !trigger ? 1u :
                        (static_cast<uint32_t>(trigger->m_onlyMove) << 1u) |
                        (static_cast<uint32_t>(trigger->m_relativeScale) << 2u) |
                        (static_cast<uint32_t>(trigger->m_relativeRotation) << 3u) |
                        (static_cast<uint32_t>(!supportsEasing(trigger->m_easingType) ||
                            !std::isfinite(trigger->m_easingRate)) << 4u) |
                        (static_cast<uint32_t>(trigger->m_property450 != 0 || trigger->m_property451 != 0) << 5u) |
                        (static_cast<uint32_t>(!supportsScaleFactor(trigger->m_objectScaleX, trigger->m_divideX) ||
                            !supportsScaleFactor(trigger->m_objectScaleY, trigger->m_divideY)) << 6u);
                }
            }
        } else if (allowScale && GameObject::isBasicEnterEffect(id)) {
            if (auto* enter = typeinfo_cast<EnterEffectObject*>(obj);
                enter && enter->m_enterType >= 0 && enter->m_enterType <= 2) {
                const int channel = enter->m_enterChannel;
                affectedEnterChannels.insert(channel);
                if (id == kRandomEnterTrigger && static_cast<size_t>(channel) < kEnterChannelCount)
                    randomEnterChannels.set(channel);
                if ((id != kRandomEnterTrigger || allowRandomEnter) && allowEnter &&
                    static_cast<size_t>(channel) < kEnterChannelCount) {
                    basicEnterChannels.set(channel);
                    basicEnterSides[channel] |= enter->m_enterType == 0 ? 3u : static_cast<uint8_t>(enter->m_enterType);
                    if (id == 22) defaultFadeEnterChannels.set(channel);
                    else if (id == 1915) noFadeEnterChannels.set(channel);
                    else {
                        classicEnterGeometry.set(channel);
                        enterNonTint[channel] = true;
                        if (id == 27 || id == 28) classicEnterScale.set(channel);
                    }
                } else {
                    nativeEnterChannels.insert(channel);
                    if (static_cast<size_t>(channel) < kEnterChannelCount)
                        ctx.graph.nativeEnterReasons[channel] |= NativeEnterBasicMode;
                }
            }
        } else if ((id >= 3006 && id <= 3010) ||
                   (id >= 3017 && id <= 3023)) {

            if (id >= 3017) {
                if (auto* enterObj = typeinfo_cast<EnterEffectObject*>(obj)) {
                    const int channel = enterObj->m_enterChannel;

                    if (id != 3023 || !allowScale) affectedEnterChannels.insert(channel);
                    if (id != 3023) {
                        if (!allowEnter || channel < 0 || channel >= static_cast<int>(kEnterChannelCount) ||
                            !supportsEnter(*enterObj)) {
                            nativeEnterChannels.insert(channel);
                            if (channel >= 0 && channel < static_cast<int>(kEnterChannelCount))
                                ctx.graph.nativeEnterReasons[channel] |= NativeEnterCustomSettings;
                        } else {
                            enterNonTint[channel] |= id < 3021;
                            enterTint[channel] |= id == 3021;
                            enterVariance[channel] |= hasEnterVariance(*enterObj);
                            enterScale[channel] |= id == 3019;
                            enterRotate[channel] |= id == 3018;
                            enterFade[channel] |= id == 3020;
                            if (enterObj->m_length == 0) zeroLengthEnterChannels.set(channel);
                            if (id < 3020) {
                                enterGeometry.set(channel);
                                customEnterGeometrySides[channel] |= enterObj->m_enterType == 0
                                    ? 3u : static_cast<uint8_t>(enterObj->m_enterType);
                            }
                        }
                    }
                }
            }
            if (auto* eobj = asEffect(obj); eobj && targetGroup > 0) {
                auto* area = allowArea && id >= 3006 && id <= 3010 ? typeinfo_cast<EnterEffectObject*>(obj) : nullptr;
                if (area) areaTriggers.push_back({area, targetGroup, centerGroup, remapped});
                const int group = targetGroup;
                const int route = area ? effectTargetIndex(layer, *area, targetGroup) : 0;
                const bool supportedArea = area && supportsArea(*area);
                if (area) {
                    if (route > 0) {
                        auto [it, inserted] = routesByGroup.try_emplace(group, route);
                        if (!inserted && it->second != route) it->second = -1;
                        auto& linked = linkedGroups.try_emplace(route, LinkedGroup{group}).first->second;

                        linked.compatible &= linked.group == group && (id <= 3008 || supportedArea);
                        linked.modes |= areaModeBit(static_cast<GJAreaActionType>(id - 3006));
                    }
                }
                bool supportedRoute = route <= 0;

                bool routedDirect = false;
                if (supportedArea && route > 0 &&
                    !area->m_ignoreGroupParent && !area->m_ignoreLinkedObjects) {
                    auto* direct = typeinfo_cast<CCArray*>(layer->m_targetGroupsArray->objectAtIndex(route - 1));
                    if (direct && direct->count()) {
                        const auto [entry, inserted] = routedDirectArea.try_emplace(group, RoutedDirectArea{route, direct, {}});
                        if (inserted) {
                            entry->second.members.reserve(direct->count());
                            for (auto* target : CCArrayExt<GameObject*>(direct)) entry->second.members.insert(target);
                        }
                        supportedRoute = routedDirect = entry->second.direct == direct;
                    }
                }
                if (supportedArea && route > 0 && (id == 3007 || id == 3008)) {
                    const auto* direct = typeinfo_cast<CCArray*>(layer->m_targetGroupsArray->objectAtIndex(route - 1));
                    if (direct && !direct->count()) {
                        const auto [entry, inserted] = linkedAreaRoutes.try_emplace(group, route);
                        supportedRoute = (inserted || entry->second == route) && linkedAreaReplayCompatible();
                    }
                }
                if (supportedArea && supportedRoute) {
                    if (route <= 0) ctx.graph.directAreaModes[group] |= areaModeBit(static_cast<GJAreaActionType>(id - 3006));
                    if (id == 3010 && area->m_hsvEnabled && area->m_hsvValue.h < -360.0f) wideAreaHue_ = true;
                    if (route <= 0 || routedDirect) directAreaGroups.insert(group);
                    if ((routedDirect && id != 3010) ||
                        (id == 3009 && std::abs(int64_t(area->m_length)) <= std::abs(int64_t(area->m_lengthVariance))))
                        ctx.graph.directAreaOnly.insert(group);
                    areaGroups.insert(group);
                    if (id <= 3008 && (route <= 0 || routedDirect) && separateAreaEasing(*area)) {
                        auto& sides = ctx.graph.areaSideTriggers[group];
                        if (!std::ranges::contains(sides, area)) sides.push_back(area);
                    }
                    if (area->m_length < 0 || area->m_deadzone == 1.0f ||
                        (id == 3006 && !area->m_xyMode && !area->m_relative && area->m_moveAngleVariance != 0)) {
                        expandedAreaGroups.insert(group);
                    }
                    areaModes[targetGroup] |= areaModeBit(static_cast<GJAreaActionType>(id - 3006));
                    if (area->m_lengthVariance || area->m_offsetVariance || area->m_offsetYVariance ||
                        area->m_moveXVariance || area->m_moveYVariance || area->m_moveDistanceVariance ||
                        area->m_moveAngleVariance || area->m_areaScaleXVariance ||
                        area->m_areaScaleYVariance || area->m_areaRotationVariance) {
                        areaVarianceGroups.insert(targetGroup);
                    }
                } else if (id >= 3006 && id <= 3010) {
                    nativeAreaGroups.insert(targetGroup);
                    areaTriggerGates[group] |= !area ? 1u : (!supportedArea ? 2u : 4u);
                } else {
                    unsupportedGroups.insert(targetGroup);
                }
            }
        }
    };
    {

        std::array<int8_t, 4096> basicEnter{};
        const auto isBasic = [&](int id) -> bool {
            if (static_cast<size_t>(id) >= basicEnter.size()) return GameObject::isBasicEnterEffect(id);
            auto& value = basicEnter[id];
            if (!value) value = GameObject::isBasicEnterEffect(id) ? 1 : -1;
            return value > 0;
        };
        for (auto* obj : std::span(arr, count)) {
            if (!obj) continue;
            hasMirrorPortals |= obj->m_objectType == GameObjectType::InverseMirrorPortal ||
                obj->m_objectType == GameObjectType::NormalMirrorPortal;
            const int id = obj->m_objectID;
            if (shaderLevel_ && obj->m_groups && asParticle(obj)) {
                for (unsigned i = 0; i < obj->m_groupCount; ++i) {
                    const auto group = (*obj->m_groups)[i];
                    particleGroupMembers[group].push_back(obj);
                }
            }
            remapRoutes.clear();
            recordSpawnRemap(obj);
            const bool scanned = (id >= 3006 && id <= 3023) || id == 3032 || id == 3033 || id == 899 ||
                id == 901 || canToggle(id) || id == 1585 || id == 1347 || id == 1814 || id == 1346 || id == 2067 ||
                isBasic(id);
            if (!scanned) continue;
            auto* effect = asEffect(obj);
            scanTrigger(obj, effect ? effect->m_targetGroupID : 0, effect ? effect->m_centerGroupID : 0, false);
            for (const auto& [targetGroup, centerGroup] : remapRoutes) scanTrigger(obj, targetGroup, centerGroup, true);
        }
    }
    for (size_t channel = 0; channel < kEnterChannelCount; ++channel) {

        const bool sharedGeometrySide = (basicEnterSides[channel] & customEnterGeometrySides[channel]) != 0u;

        const bool mixedGeometry = enterGeometry[channel] &&
            (sharedGeometrySide || classicEnterGeometry[channel] || noFadeEnterChannels[channel]);

        const bool moveOnly = !enterScale[channel] && !enterRotate[channel] &&
            !enterTint[channel] && !enterFade[channel];

        const bool customVisualOverride = classicEnterGeometry[channel] &&
            (enterFade[channel] || enterTint[channel]);

        ctx.graph.classicScaleHandoff[channel] = !mixedGeometry && classicEnterScale[channel] &&
            (noFadeEnterChannels[channel] || customVisualOverride);

        if (hasMirrorPortals && (enterGeometry[channel] || enterTint[channel] || enterFade[channel]))
            ctx.graph.enterRotationState.set(channel);
        if (mixedGeometry || customVisualOverride) {
            mixedEnterChannels.set(channel);
            if (!moveOnly) mixedEnterOppositeStacks.set(channel);
            if (enterRotate[channel]) ctx.graph.enterRotationState.set(channel);
            classicEnterGeometry.set(channel);
        }
    }
    unsupportedGroups.insert(unpropagatedRemapTargets.begin(), unpropagatedRemapTargets.end());
    if (profileLoad && !spawnRemapEdges.empty()) {
        log::info("GPU Spawn remap audit: {} source groups, {} native fallback targets, {} pivot groups, "
                  "{} remapped trigger routes",
                  spawnRemapEdges.size(), unpropagatedRemapTargets.size(), remappedPivots.size(),
                  remappedTriggerRoutes);
        for (const auto& [id, matches] : spawnRemapTriggerCounts)
            log::info("GPU Spawn remap audit: trigger {} references {} remappable routes", id, matches);
    }
    if (!groupFollowGroups.empty()) layer->addRemapTargets(groupFollowGroups);
    if (!moveGroups.empty()) layer->addRemapTargets(moveGroups);

    std::erase_if(selfPivotRotateGroups, [&](int group) { return !moveGroups.contains(group); });
    if (!easedMoveGroups.empty()) layer->addRemapTargets(easedMoveGroups);
    if (!instantMoveGroups.empty()) layer->addRemapTargets(instantMoveGroups);
    if (!startupMoveGroups.empty()) layer->addRemapTargets(startupMoveGroups);
    std::ranges::set_intersection(easedMoveGroups, instantMoveGroups,
                                  std::inserter(instantAndEasedMoveGroups, instantAndEasedMoveGroups.end()));
    if (!toggleGroups.empty()) layer->addRemapTargets(toggleGroups);
    if (!nativeMotionGroups.empty()) {
        layer->addRemapTargets(nativeMotionGroups);

        layer->addRemapTargets(keyframeGroups);
        layer->addRemapTargets(advancedFollowGroups);
        layer->addRemapTargets(followYGroups);
        if (!ctx.graph.constrainedFollowYGroups.empty())
            layer->addRemapTargets(ctx.graph.constrainedFollowYGroups);
        layer->addRemapTargets(dynamicRotateGroups);
    }
    if (!enhancedAnimationGroups.empty()) layer->addRemapTargets(enhancedAnimationGroups);
    if (!areaEditTriggerGroups.empty()) layer->addRemapTargets(areaEditTriggerGroups);
    if (!directEditTriggerGroups.empty()) layer->addRemapTargets(directEditTriggerGroups);

    for (const auto& [area, group, centerGroup, remapped] : areaTriggers) {
        const auto editedByGroup = [area](const std::set<int>& groups) {
            const auto* memberships = area->m_groups;
            return memberships && area->m_groupCount > 0 && std::any_of(
                memberships->begin(), memberships->begin() + std::min<size_t>(area->m_groupCount, memberships->size()),
                [&](int id) { return groups.contains(id); });
        };

        const auto editedById = [&](const std::unordered_set<int>& ids) {
            if (ids.contains(area->m_effectID)) return true;
            if (!remapped || area->m_effectID <= 0 || !spawnRemapEdges.contains(area->m_effectID)) return false;
            const auto& destinations = remapDestinations(area->m_effectID);
            return std::ranges::any_of(destinations, [&](int id) { return ids.contains(id); });
        };
        const bool directEdit = editedByGroup(directEditTriggerGroups) || editedById(directEditEffectIds);
        const bool replayedEdit = directEdit && directAreaGroups.contains(group) &&
            (effectTargetIndex(layer, *area, group) <= 0 ||
             (area->m_objectID == 3010 && routedDirectArea.contains(group)));
        const bool groupEdit = editedByGroup(areaEditTriggerGroups);
        const bool idEdit = editedById(areaEditEffectIds);
        if (groupEdit || idEdit || (directEdit && !replayedEdit)) {
            nativeAreaGroups.insert(group);
            areaTriggerGates[group] |= (static_cast<uint32_t>(groupEdit) << 3u) |
                (static_cast<uint32_t>(idEdit) << 4u) | (static_cast<uint32_t>(directEdit && !replayedEdit) << 5u);
        }
        if (replayedEdit) {
            if (area->m_objectID == 3006) editedAreaMoveTargets.insert(group);
            else expandedAreaGroups.insert(group);
            areaVarianceGroups.insert(group);
        }
        if (area->m_objectID == 3006) {
            auto& moveRoute = areaMoveRoutes[group];
            const int center = area->m_specialTarget != 0 ? area->m_specialTarget : centerGroup;
            if (moveRoute.count == 0) moveRoute.center = center;
            else moveRoute.mixedCenters |= moveRoute.center != center;
            moveRoute.hasXYVariance |= area->m_xyMode &&
                (area->m_moveXVariance != 0.0f || area->m_moveYVariance != 0.0f);
            ++moveRoute.count;
            auto& bounds = authoredAreaMoves[group];
            if (area->m_xyMode) {
                bounds[0] += 2.0 * (std::abs(double(area->m_moveX)) + std::abs(double(area->m_moveXVariance)));
                bounds[1] += 2.0 * (std::abs(double(area->m_moveY)) + std::abs(double(area->m_moveYVariance)));
            } else {
                const auto direction = area->m_relative ? CCPoint{2.0f, 2.0f} :
                    (area->m_moveAngleVariance ? CCPoint{1.0f, 1.0f} :
                     CCPoint::forAngle((area->m_moveAngle - 90.0f) * 0.01745329238474369f));
                const auto distance = 2.0 *
                    (std::abs(double(area->m_moveDistance)) + std::abs(double(area->m_moveDistanceVariance)));
                bounds[0] += distance * std::abs(direction.x);
                bounds[1] += distance * std::abs(direction.y);
            }
        }
        if (area->m_objectID <= 3008) {
            const bool move = area->m_objectID == 3006 && !area->m_isMultiTriggered && !area->m_easeOutEnabled;
            const auto [it, inserted] = singleAreaMove.try_emplace(group, move ? area : nullptr);
            if (!inserted) it->second = nullptr;
        }
        if (area->m_objectID == 3007) {
            const bool stepped = !directEdit && steppedAreaGeometry(*area) && !area->m_isMultiTriggered &&
                area->m_areaRotationVariance == 0.0f &&
                !area->m_easeOutEnabled && std::abs(area->m_areaRotation) <= 360.0f &&
                std::fmod(area->m_areaRotation, 90.0f) == 0.0f;
            const auto [it, inserted] = exactSteppedAreaRotate.try_emplace(group, stepped);
            if (!inserted) it->second &= stepped;
            if (inserted && !area->m_isMultiTriggered) singleAreaRotate.insert(group);
            else singleAreaRotate.erase(group);
        }
        if (area->m_objectID == 3008) {
            const bool stepped = steppedAreaGeometry(*area);
            const bool isolated = !directEdit && area->m_areaScaleXVariance == 0.0f && area->m_areaScaleYVariance == 0.0f &&
                !area->m_easeOutEnabled && !area->m_isMultiTriggered;
            const auto [it, inserted] = areaScaleTriggers.try_emplace(group, AreaScaleTrigger{isolated ? area : nullptr, stepped});
            if (!inserted) {
                it->second.single = nullptr;
                it->second.hasStepped |= stepped;
            }
        }
    }
    replayTransforms_ = !approximateTransforms;
    if (!replayTransforms_) {
        nativeAreaGroups.insert(areaGroups.begin(), areaGroups.end());
    }
    for (int group : nativeAreaGroups) {
        areaGroups.erase(group);
        areaModes.erase(group);
    }

    for (int group : ctx.graph.positionOnlyScaleGroups) {
        if (!axisScaleGroups.contains(group) && !ctx.graph.keyframeGroups.contains(group)) continue;
        nativeScaleGroups.insert(group);
        unsupportedGroups.insert(group);
        ctx.graph.scaleTriggerGates[group] |= 2u;
    }
    scaleJournal = replayTransforms_ && (!scaleGroups.empty() || !keyframeGroups.empty()) &&
        gdopti::scaleReplayHooksCompatible();
    if (!scaleGroups.empty() && !scaleJournal) {
        nativeScaleGroups.insert(scaleGroups.begin(), scaleGroups.end());
        unsupportedGroups.insert(scaleGroups.begin(), scaleGroups.end());
        scaleGroups.clear();
    }
    for (const auto& [route, linked] : linkedGroups) {
        const auto group = linked.group;
        const auto gate = areaTriggerGates.find(group);
        const bool unsupportedEdit = gate != areaTriggerGates.end() && (gate->second & (8u | 16u));
        const auto geometry = linked.modes & kAreaGeometry;

        const bool independent = !ctx.graph.directAreaModes.contains(group) ||
            gate == areaTriggerGates.end() || !(gate->second & ~(4u | 32u));
        const bool compatible = replayTransforms_ && linked.compatible && independent &&
            (!unsupportedEdit || !(linked.modes & ~kAreaGeometry)) &&
            routesByGroup.at(group) == route && (!geometry || linkedAreaReplayCompatible());
        auto* pivots = typeinfo_cast<CCArray*>(layer->m_targetGroupsArray->objectAtIndex(route));
        if (!pivots) continue;
        for (auto* pivot : CCArrayExt<GameObject*>(pivots)) {
            linkedAreaOrigins.insert(pivot);
            auto* origin = reinterpret_cast<GameObject*>(layer->getTargetGroupOrigin(route, pivot->m_uniqueID));
            linkedAreaOrigins.insert(origin);
            auto* targets = layer->getTargetGroup(route, pivot->m_uniqueID);
            if (!targets) continue;

            unsigned nextTarget = 0;
            for (auto* target : CCArrayExt<GameObject*>(targets)) {
                const unsigned index = nextTarget++;
                if (!compatible) {
                    nativeLinkedAreaTargets.insert(target);
                    continue;
                }
                auto& lists = linkedAreaTargets[target];
                if (std::ranges::any_of(lists, [group](const auto& list) { return list.group == group; })) {
                    nativeLinkedAreaTargets.insert(target);
                    continue;
                }
                lists.push_back({pivot, targets, group, route, linked.modes, origin == pivot, index});
            }
        }
    }
    std::map<std::vector<CCArray*>, GameObject*> sets;
    for (const auto& [target, lists] : linkedAreaTargets) {

        if (lists.size() > 1) {
            std::vector<CCArray*> arrays;
            for (const auto& list : lists) arrays.push_back(list.targets);
            ctx.graph.linkedSets[target] = sets.try_emplace(std::move(arrays), target).first->second;
        }
    }
    ordinaryEdgeFade_ = replayTransforms_;
}

}
#endif
