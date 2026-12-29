#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRendererInternal.hpp"
#include <Geode/Geode.hpp>
#include "AutoTuning.hpp"
#include "TriggerGraph.hpp"
#include "../MiniStatsHud.hpp"
#include <fmt/ranges.h>
#include <Geode/binding/GJSpriteColor.hpp>
using namespace geode::prelude;
namespace gdopti::gpu {

bool GpuStaticRenderer::classifySprites(bool force) {
    setup::TriggerGraph graph;
    buildTriggerGraph(graph);
    hasMirror_ = graph.hasMirrorPortals || layer_->m_gameState.m_isFlipped || layer_->m_gameState.m_isFlipping;
    enterRight_ = layer_->m_gameState.m_cameraLastPosition.x + layer_->m_cameraWidth;
    flipCameraX_ = layer_->m_gameState.m_cameraPosition.x;
    flipZoom_ = layer_->m_gameState.m_cameraZoom;
    std::bitset<kLastShaderTrigger - kFirstShaderTrigger + 1> shaders;

    const auto displaces = [&](const ComboKey& route) {
        for (unsigned i = 0; i < route.area.count; ++i)
            if (graph.areaModes.at(route.area.ids[i]) & areaModeBit(GJAreaActionType::Move)) return true;
        return false;
    };
    Tree tree;
    std::vector<GameObject*> gameplay;
    std::unordered_map<int, GameObject*> representatives;
    for (auto* entry : CCArrayExt<CCObject*>(layer_->m_objects)) {
        auto* obj = entry ? typeinfo_cast<GameObject*>(entry) : nullptr;
        if (!obj) continue;
        const int id = obj->m_objectID;
        if (id >= kFirstShaderTrigger && id <= kLastShaderTrigger) shaders.set(id - kFirstShaderTrigger);
        if (!obj->m_isTrigger) {
            ++classified_;
            decorations_ += obj->m_objectType == GameObjectType::Decoration;
        }
        if (!obj->m_isTrigger && obj->m_classType == GameObjectClassType::Game &&
            (obj->m_objectType == GameObjectType::Solid || obj->m_objectType == GameObjectType::Slope ||
             obj->m_objectType == GameObjectType::Hazard))
            gameplay.push_back(obj);
        ComboKey route;
        auto& key = route.motion;
        if (obj->m_objectType != GameObjectType::Decoration ||
            (obj->m_classType != GameObjectClassType::Game && obj->m_classType != GameObjectClassType::Enhanced) ||
            obj->m_isTrigger || !obj->m_groupCount || !acceptsEffects(*obj, graph, route) || route.live || displaces(route) || key.count != 1 ||
            representatives.contains(key.ids[0]) || !acceptsGeometry(*obj, tree)) continue;
        auto* data = layer_->m_groups[key.ids[0]]->data;
        if (data && data->arr && std::find(data->arr, data->arr + data->num, obj) != data->arr + data->num)
            representatives.emplace(key.ids[0], obj);
    }

    size_t channels = 0, batches = 0, anchors = 0, capacity = 0;
    GeometryRejections geometry;
    EffectRejections effects;
    const auto report = [&](size_t filtered) {
        if (!debug_) return;
        std::vector<std::pair<int, size_t>> ranked(effects.ids.begin(), effects.ids.end());
        std::sort(ranked.begin(), ranked.end(), [](auto a, auto b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
        });
        std::vector<std::string> causes;
        size_t other = 0;
        for (const auto& [id, count] : ranked) {
            if (causes.size() < 10) causes.push_back(fmt::format("{}:{}", id, count));
            else other += count;
        }
        const auto live = size_t(std::count_if(members_.begin(), members_.end(), [](const Member& m) { return m.live; }));
        const auto summary = fmt::format(FEATHER_REPLAY_NAME " admission: promoted={} of {} (rejected: "
            "geom={}[flags={}[hide={}, inv={}, audio={}, parent={}, follower={}, particle={}, anim={}, linkVis={}, other={}], "
            "sec={}, child={}, sprite={}, part={}], "
            "eff={}[grp={}, colGrp={}, opaGrp={}, hsv={}, enter={}, unsup={}, dis={}], "
            "chan={}, batch={}, mirror={}, filtered={}, anchor={}, capacity={}) enterIds=[{}] "
            "unsupIds=[{}] otherIds={} parentGroups={} remapCount={} remapped={} pivot={} pivotTargets={} linked={} pose={} "
            "colReasons=[count={},missing={},id={},blocked={},parent={}] colAlphaOverlap={} alphaGroups={} slots={} detached={} livePose={} poseSlots={}",
            members_.size(), classified_, geometry.total(), geometry.flags(), geometry.hide, geometry.invisible,
            geometry.audio, geometry.parent, geometry.follower, geometry.particle, geometry.animated,
            geometry.linkVis, geometry.other, geometry.section, geometry.child,
            geometry.sprite, geometry.part, effects.total(), effects.group, effects.colorGroup,
            effects.opacityGroup, effects.hsv, effects.enter, effects.unsupported, effects.disabled,
            channels, batches, effects.mirror, filtered, anchors, capacity, fmt::join(graph.enterIds, ","),
            fmt::join(causes, ","), other, effects.parent, graph.remapCount, effects.remapped,
            effects.pivot, effects.pivotTarget, effects.linked, effects.pose, effects.colorCount, effects.colorMissing,
            effects.colorId, effects.colorBlocked, effects.colorParent, effects.colorAlphaOverlap,
            graph.alphaGroups.size(), slots_, members_.size() - live, live, liveParts_.size());
        trace_.line("classify: " + summary);
        log::info("{}", summary);
    };
    for (unsigned channel = 0; channel < kEnterChannelCount; ++channel)
        if (graph.affectedEnterChannels.contains(channel) && !graph.nativeEnterChannels.contains(channel))
            enterChannels_.push_back(channel);

    auto eligible = [&] {
        GroupTransformTracker tracker;
        tracker.buildFromLayer(layer_);
        return tracker.eligible();
    }();

    std::unordered_set<CCObject*> secondMembers;
    for (auto* group : layer_->m_groups)
        if (group && group->data && group->data->num > 1) secondMembers.insert(group->data->arr[1]);
    std::vector<unsigned> windows(layer_->m_sections.size());
    std::unordered_map<ComboKey, uint32_t, ComboHash> indices;
    std::unordered_map<GroupComboKey, GameObject*, GroupComboKeyHash> exact;
    std::unordered_map<GameObject*, uint32_t> anchorIds;
    combos_.emplace_back();
    indices.emplace(ComboKey{}, 0);
    size_t peak = 0;
    eligible.insert(eligible.end(), gameplay.begin(), gameplay.end());
    decltype(gameplay){}.swap(gameplay);

    if (eligible.size() > slotCap_ / 2) {
        std::array<std::vector<GameObject*>, 6> buckets;
        for (auto* obj : eligible) {
            ComboKey route;
            const bool detached = acceptsEffects(*obj, graph, route) && !route.live;
            auto* color = obj->m_baseColor;
            const size_t id = color ? (color->m_colorID ? color->m_colorID : color->m_defaultColorID) : 0;
            const bool dual = id < graph.dynamicBlending.size() && graph.dynamicBlending[id];
            size_t cost = 1;
            if (obj->m_pChildren && obj->m_pChildren->data) cost += obj->m_pChildren->data->num;
            if (obj->m_colorSprite && obj->m_colorSprite->getParent() != obj) ++cost;
            if (obj->getDontDraw() && cost > 1) --cost;
            if (dual) cost *= 2;
            buckets[3 * !detached + std::min<size_t>(2, cost - 1)].push_back(obj);
        }
        eligible.clear();
        for (const auto& bucket : buckets) eligible.insert(eligible.end(), bucket.begin(), bucket.end());
    }
    for (size_t index = 0; index < eligible.size(); ++index) {
        if (slots_ == slotCap_) {
            capacity += eligible.size() - index;
            break;
        }
        auto* obj = eligible[index];
        ComboKey route;
        auto& key = route.motion;
        if (!acceptsGeometry(*obj, tree, debug_ ? &geometry : nullptr)) continue;
        if (!acceptsEffects(*obj, graph, route, debug_ ? &effects : nullptr)) continue;
        if (obj->m_classType == GameObjectClassType::Enhanced) {
            auto& fixed = static_cast<EnhancedGameObject&>(*obj);
            if (fixed.getHasSyncedAnimation() && fixed.m_maybeAnimationVariableXInt != fixed.m_singleFrame) {
                if (fixed.m_isActivated || fixed.m_maybeAnimationVariableXInt > 0 ||
                    (fixed.m_visible && fixed.m_animationStart > 0.f) ||
                    (fixed.m_animationShouldUseSpeed && fixed.m_animationSpeed < 0.f)) {
                    ++geometry.animated;
                    continue;
                }
                fixed.updateSyncedAnimation(0.f, 0);
                if (fixed.m_maybeAnimationVariableXInt != fixed.m_singleFrame) {
                    ++geometry.animated;
                    continue;
                }
                if (!acceptsGeometry(fixed, tree, debug_ ? &geometry : nullptr)) continue;
            }
        }
        if (!route.live && key.count == 1 && representatives.contains(key.ids[0]) && representatives.at(key.ids[0]) == obj) {
            ++anchors;
            continue;
        }
        if (!route.live && secondMembers.contains(obj)) {
            ++anchors;
            continue;
        }

        if (displaces(route) && !std::all_of(key.ids.begin(), key.ids.begin() + key.count,
                [&](int id) { return representatives.contains(id); }) && !exact.contains(key))
            route.live = true;
        auto it = indices.find(route.live ? ComboKey{} : route);
        if (it == indices.end()) {
            Combo combo;
            combo.opacity = route.opacity;
            const auto addAnchor = [&](GameObject* rep) {
                auto [a, fresh] = anchorIds.try_emplace(rep, uint32_t(anchors_.size()));
                if (fresh) anchors_.push_back({rep, rep->m_positionX, rep->m_positionY});
                combo.anchors.push_back(a->second);
            };
            const auto end = key.ids.begin() + key.count;
            if (std::all_of(key.ids.begin(), end, [&](int id) { return representatives.contains(id); })) {
                for (unsigned i = 0; i < key.count; ++i) addAnchor(representatives.at(key.ids[i]));
            } else if (auto found = exact.find(key); found != exact.end()) {
                addAnchor(found->second);
            } else {

                if (!std::all_of(key.ids.begin(), end, [&](int id) {
                    auto* data = layer_->m_groups[id]->data;
                    return data && data->arr &&
                           std::find(data->arr, data->arr + data->num, obj) != data->arr + data->num;
                })) { ++effects.group; continue; }

                if (displaces(route)) { ++anchors; continue; }
                exact.emplace(key, obj);
                addAnchor(obj);
            }
            it = indices.emplace(route, uint32_t(combos_.size())).first;
            for (unsigned i = 0; i < route.area.count; ++i) {
                areaTargets_[route.area.ids[i]].push_back(it->second);
                areaCombos_.insert(it->second);
            }
            combos_.push_back(std::move(combo));
            if (anchorIds.contains(obj)) { ++anchors; continue; }
        }
        switch (queueParts(*obj, it->second, route.live, graph, tree)) {
            case Admission::Geometry: ++geometry.part; continue;
            case Admission::Channel: ++channels; continue;
            case Admission::Batch: ++batches; continue;
            case Admission::Capacity: ++capacity; continue;
            case Admission::Promoted: break;
        }
        members_.push_back({obj, obj->m_positionX, obj->m_positionY, it->second,
                            obj->m_colorSprite, obj->m_hasNoGlow ? nullptr : obj->m_glowSprite, {}, route.live});
        auto& children = members_.back().children;
        if (tree.size() > 1u + unsigned(obj->m_colorSprite != nullptr)) {
            children.reserve(tree.size() - 1u - unsigned(obj->m_colorSprite != nullptr));
            for (auto part : tree)
                if (part.sprite != obj && part.sprite != obj->m_colorSprite) children.emplace_back(part.sprite);
        }
        const size_t end = size_t(obj->m_outerSectionIndex) + 1;
        for (size_t i = end > kReplayDensityWindowSections ? end - kReplayDensityWindowSections : 0; i < end; ++i)
            peak = std::max<size_t>(peak, ++windows[i]);
    }
    report(classified_ - eligible.size());
    if (members_.empty()) return false;
    std::erase_if(batches_, [](const auto& entry) { return entry.second.parts.empty(); });
    if (force) return true;
    const int family = ios::deviceProfile().appleGpuFamily;
#ifdef GEODE_IS_ANDROID
    const auto thresholds = androidAutoThresholds(shaders.count(), levelGraphics(*layer_).cullDeco,
                                                  ios::androidAdapter());
#else
    std::string adapter;
#ifdef GEODE_IS_MACOS
    if (!family) adapter = ios::macAdapter();
#endif
    const auto thresholds = appleAutoThresholds(shaders.count(), levelGraphics(*layer_).cullDeco,
                                                family, adapter);
#endif
    const double average = 1000.0 * members_.size() / std::max(1.f, layer_->m_levelLength);
    const auto coverage = effectiveMinimumCoverage(thresholds, members_.size(), average, peak, shaders.count());
    if (debug_) trace_.line(fmt::format("auto: family={} avg={:.1f}/{} peak={}/{} coverageMin={}",
        family, average, thresholds.minimumAverageDensity, peak,
        thresholds.minimumPeakDensity, coverage));
    return members_.size() * 100 >= classified_ * coverage &&
           (average >= thresholds.minimumAverageDensity || peak >= thresholds.minimumPeakDensity);
}

}
#else
#include "Prefetch.hpp"
#include "SpriteClassifierInternal.hpp"
#include "TextureAlphaAnalysis.hpp"

#include <ranges>

namespace gdopti::gpu {

using namespace setup;
using namespace classifier;
using namespace setup::group_flags;
using census::family;
using census::gate;
using census::keep;
using census::condition;

namespace {

bool nativeAnimationVisual(const GameObject& object) {
    if (object.m_classType != GameObjectClassType::Enhanced || object.m_linkVisibleIndex > 0 ||
        object.m_hasGroupParent || object.m_hasGroupParentsString) return false;
    const auto& animation = static_cast<const EnhancedGameObject&>(object);
    if (animation.m_animateOnTrigger || animation.m_usesSpecialAnimation || animation.m_hasAnimatedChild ||
        animation.m_hasParticles || animation.m_particle || animation.m_usesAudioScale) return false;
    if (animation.m_hasCustomRotation)
        return !animation.m_hasCustomAnimation && (animation.m_disableRotation || !animation.m_colorSprite);
    return animation.m_hasCustomAnimation && !animation.m_visible && animation.m_frames > 1 &&
        animation.m_singleFrame <= 0 && seedsSyncedCombo(object.m_objectID);
}

LiveGameplay liveGameplayCategory(GameObject& object) {
    using enum GameObjectType;
    switch (object.m_objectType) {
        case AnimatedHazard:
            return LiveGameplay::AnimatedHazard;
        case Hazard:

            return object.getHasRotateAction() ? LiveGameplay::AnimatedHazard : LiveGameplay::Count;
        case InverseGravityPortal: case NormalGravityPortal: case GravityTogglePortal:
        case ShipPortal: case CubePortal: case BallPortal: case UfoPortal: case WavePortal:
        case RobotPortal: case SpiderPortal: case SwingPortal:
        case InverseMirrorPortal: case NormalMirrorPortal:
        case RegularSizePortal: case MiniSizePortal: case DualPortal: case SoloPortal: case TeleportPortal:
            return LiveGameplay::Portal;
        case YellowJumpPad: case PinkJumpPad: case GravityPad: case RedJumpPad: case SpiderPad:
            return LiveGameplay::Pad;
        case YellowJumpRing: case PinkJumpRing: case GravityRing: case GreenRing: case DropRing:
        case RedJumpRing: case CustomRing: case DashRing: case GravityDashRing: case SpiderOrb: case TeleportOrb:
            return LiveGameplay::Orb;
        case Modifier:
            return object.isSpeedObject() ? LiveGameplay::Portal : LiveGameplay::Modifier;
        case Special:
            return object.isSpeedObject() ? LiveGameplay::Portal : LiveGameplay::Special;
        case SecretCoin:
            return LiveGameplay::SecretCoin;
        case UserCoin:
            return LiveGameplay::UserCoin;
        case Collectible:
            return LiveGameplay::Collectible;
        case Breakable:
            return LiveGameplay::Breakable;
        default:
            return LiveGameplay::Count;
    }
}

bool hasSpriteVisual(CCNode* node) {
    if (!node || typeinfo_cast<CCLabelBMFont*>(node) || typeinfo_cast<CCParticleSystemQuad*>(node)) return false;
    if (auto* sprite = typeinfo_cast<CCSprite*>(node); sprite && !sprite->getDontDraw() && sprite->getTexture()) return true;
    if (auto* children = node->getChildren()) {
        for (auto* child : CCArrayExt<CCNode*>(children)) {
            if (hasSpriteVisual(child)) return true;
        }
    }
    return false;
}

bool hasLiveObjectVisual(GameObject* object) {
    return hasSpriteVisual(object) || hasSpriteVisual(object->m_colorSprite) ||
        (!object->m_hasNoGlow && hasSpriteVisual(object->m_glowSprite));
}

}

void GpuStaticRenderer::prepareClassification(InitContext& ctx) {
    auto& layer = ctx.layer;
    auto& count = ctx.count;
    auto& firstObjectId = ctx.firstObjectId;
    auto& lastObjectId = ctx.lastObjectId;
    auto& particleGroupMembers = ctx.graph.particleGroupMembers;
    auto& spawnedInstantMoves = ctx.graph.spawnedInstantMoves;
    auto& selfPivotRotateGroups = ctx.graph.selfPivotRotateGroups;
    auto& linkedAreaOrigins = ctx.graph.linkedAreaOrigins;
    auto& nativeMotionGroups = ctx.graph.nativeMotionGroups;
    auto& sharedMotionRoutes = ctx.graph.sharedMotionRoutes;
    auto& incompatibleMotionRoutes = ctx.graph.incompatibleMotionRoutes;
    auto& remappedPivots = ctx.graph.remappedPivots;
    auto& protectedObjs = ctx.cls.protectedObjs;
    auto& motionTargets = ctx.cls.motionTargets;
    auto& groupRepresentatives = ctx.cls.groupRepresentatives;
    auto& mixedOptimizedObjects = ctx.cls.mixedOptimizedObjects;
    auto& comboMap = ctx.cls.comboMap;
    auto& entries = ctx.cls.entries;
    auto& quadInputs = ctx.cls.quadInputs;
    auto& promoted = ctx.cls.promoted;
    auto& nativeObjectsWithReplayedVisuals = ctx.cls.nativeObjectsWithReplayedVisuals;
    auto& deferredRepresentatives = ctx.cls.deferredRepresentatives;
    auto& liveRoots = ctx.cls.liveRoots;
    auto& particleColumns = ctx.cls.particleColumns;
    auto& wrapMotionGroups = ctx.cls.wrapMotionGroups;
    auto& potatoStripped = ctx.cls.potatoStripped;

    protectedObjs = std::move(linkedAreaOrigins);
    auto addMotionTargets = [&](CCArray* array, int group, bool sharedTranslation) {
        if (!array) return;
        for (auto* target : CCArrayExt<GameObject*>(array)) {
            const auto [entry, inserted] = motionTargets.try_emplace(target, MotionTarget{array, group, sharedTranslation});
            if (!inserted && (entry->second.array != array || entry->second.group != group))
                protectedObjs.insert(target);
        }
    };
    for (const auto& [key, indices] : layer->m_targetGroups) {
        const int group = key % 1'000'000;
        if (!nativeMotionGroups.contains(group)) continue;
        const int route = indices.first;
        if (route <= 0 || route + 2 >= layer->m_targetGroupsArray->count()) continue;
        auto* direct = typeinfo_cast<CCArray*>(layer->m_targetGroupsArray->objectAtIndex(route - 1));
        auto* pivots = typeinfo_cast<CCArray*>(layer->m_targetGroupsArray->objectAtIndex(route));
        addMotionTargets(direct, group, false);
        if (!pivots) continue;
        const auto shared = sharedMotionRoutes.find(group);
        const bool sharedTranslation = shared != sharedMotionRoutes.end() && shared->second == route &&
            !incompatibleMotionRoutes.contains(group);
        for (auto* pivot : CCArrayExt<GameObject*>(pivots)) {
            protectedObjs.insert(pivot);
            protectedObjs.insert(reinterpret_cast<GameObject*>(layer->getTargetGroupOrigin(route, pivot->m_uniqueID)));
            addMotionTargets(layer->getTargetGroup(route, pivot->m_uniqueID), group, sharedTranslation);
        }
    }
    const std::array<const std::vector<CCArray*>*, 3> groupVecs = {
        &layer->m_groups, &layer->m_staticGroups, &layer->m_optimizedGroups,
    };
    for (const auto* vec : groupVecs) {
        for (CCArray* arr : *vec) {
            if (arr && arr->data && arr->data->num > 0 && arr->data->arr[0]) {
                groupRepresentatives.insert(static_cast<GameObject*>(arr->data->arr[0]));
            }
        }
    }
    for (int group : remappedPivots) {
        if (static_cast<size_t>(group) >= layer->m_groups.size()) continue;
        auto* targets = layer->m_groups[group];
        if (!targets || !targets->data) continue;
        for (unsigned i = 0; i < std::min(2u, targets->data->num); ++i)
            groupRepresentatives.insert(static_cast<GameObject*>(targets->data->arr[i]));
    }

    for (const int group : selfPivotRotateGroups) {
        if (!std::in_range<size_t>(group) || static_cast<size_t>(group) >= layer->m_groups.size()) continue;
        auto* targets = layer->m_groups[group];
        if (targets && targets->data && targets->data->num > 1 && !layer->tryGetMainObject(group)) {
            auto* second = static_cast<GameObject*>(targets->data->arr[1]);
            if (!second->m_isUIObject) groupRepresentatives.insert(second);
        }
    }
    if (layer->m_parentGroupsDict) {
        for (auto [group, entry] : CCDictionaryExt<int, CCObject*>(layer->m_parentGroupsDict)) {
            if (auto* parent = typeinfo_cast<GameObject*>(entry)) {
                protectedObjs.insert(parent);
            } else if (auto* parents = typeinfo_cast<CCArray*>(entry)) {
                for (auto* parent : CCArrayExt<GameObject*>(parents)) protectedObjs.insert(parent);
            }
        }
    }

    const size_t sharedGroupCount = std::min(layer->m_staticGroups.size(), layer->m_optimizedGroups.size());
    for (size_t g = 0; g < sharedGroupCount; ++g) {
        CCArray* sArr = layer->m_staticGroups[g];
        CCArray* oArr = layer->m_optimizedGroups[g];
        if (!sArr || !sArr->data || sArr->data->num == 0 || !oArr || !oArr->data || oArr->data->num == 0) continue;
        for (int i = 0; i < oArr->data->num; ++i) {
            if (auto* o = static_cast<GameObject*>(oArr->data->arr[i])) mixedOptimizedObjects.insert(o);
        }
    }
    comboCpu_.push_back(GroupComboCpuState{});
    comboMap[ReplayComboKey{}] = 0;

    entries.reserve(static_cast<size_t>(count) * 2);
    quadInputs.reserve(static_cast<size_t>(count) * 2);
    promoted.emplace(firstObjectId, lastObjectId, count);
    if (!keepNativeDecorations_) ctx.cls.hiddenDetached.emplace(firstObjectId, lastObjectId, count / 16);
    if (stripGlow_) potatoStripped.emplace(firstObjectId, lastObjectId, count / 16);
    nativeObjectsWithReplayedVisuals.reserve(count / 32);
    deferredRepresentatives.reserve(groupRepresentatives.size());
    liveRoots.reserve(count);

    const bool preserveOrder = !skipGuards_ && !keepNativeDecorations_ && !potatoMode_;
    std::set<std::vector<GameObject*>> stacks;
    for (auto& [group, emitters] : particleGroupMembers) {
        if (emitters.size() < 2) continue;
        const auto depth = [](const GameObject* o) { return std::pair{o->m_zLayer, o->m_zOrder}; };
        std::ranges::sort(emitters, {}, [&](const GameObject* o) {
            return std::tuple{depth(o), o->m_positionX, o->m_positionY, o->m_uniqueID};
        });
        emitters.erase(std::unique(emitters.begin(), emitters.end()), emitters.end());
        for (size_t i = 0; i < emitters.size();) {
            const auto* first = emitters[i];
            size_t end = i + 1;
            while (end < emitters.size()) {
                const auto* next = emitters[end];
                if (depth(first) != depth(next) || first->m_positionX != next->m_positionX ||
                    first->m_positionY != next->m_positionY) break;
                particleColumns.push_back(first->m_positionX);
                ++end;
            }
            if (end > i + 1 && preserveOrder) {
                std::vector<GameObject*> stack(emitters.begin() + i, emitters.begin() + end);
                std::ranges::sort(stack, {}, &GameObject::m_uniqueID);
                stacks.insert(std::move(stack));
            }
            i = end;
        }
    }
    emitterStacks_.assign(stacks.begin(), stacks.end());
    std::ranges::sort(particleColumns);
    for (const auto& [group, track] : spawnedInstantMoves) {

        for (size_t side = 2; side < track.count.size(); ++side) {
            const auto opposite = side ^ 1u;
            if (track.count[side] >= 4 && track.largest[opposite] >= 4.0f * track.largest[side]) {
                wrapMotionGroups.insert(group);
                break;
            }
        }
    }
}

std::generator<float> GpuStaticRenderer::classifySprites(InitContext& ctx) {
    return classifySpritesImpl<false>(ctx, nullptr);
}

template <bool Observe>
classifier::ObjectGroups GpuStaticRenderer::ClassificationPass<Observe>::inspectGroups(const GameObject* object) const {
    ObjectGroups result;
    if (!object->m_groups || object->m_groupCount <= 0) return result;
    const auto& groups = *object->m_groups;
    const auto n = std::min<size_t>(object->m_groupCount, groups.size());
    for (const auto group : std::span(groups).first(n)) {
        result.membership |= groupMembership[static_cast<uint16_t>(group)];
    }
    const auto used = std::min(n, result.key.ids.size());
    std::copy_n(groups.begin(), used, result.key.ids.begin());
    const auto end = result.key.ids.begin() + used;
    if (used > 1) {
        std::sort(result.key.ids.begin(), end);

        size_t index = 0;
        for (auto group = result.key.ids.begin() + 1; group != end; ++group) {
            if (*group == *(group - 1)) result.repeatedGroups += uint64_t{1} << (4 * index);
            else ++index;
        }
    }
    result.key.count = static_cast<uint8_t>(std::unique(result.key.ids.begin(), end) - result.key.ids.begin());
    for (const auto group : std::span(result.key.ids).first(result.key.count)) {
        const auto flags = groupEffects[static_cast<uint16_t>(group)];
        result.effects |= flags;
        result.motionCount += (flags & NativeMotion) != 0;
        result.rotationCount += (flags & Rotate) != 0;
    }
    return result;
}

template <bool Observe>
uint32_t GpuStaticRenderer::ClassificationPass<Observe>::resolveHsvSlot(uint32_t colorSlot, const ccHSVValue& hsv, uint32_t opacitySlot) {
    const HsvColorKey key{colorSlot, std::bit_cast<uint32_t>(hsv.h), std::bit_cast<uint32_t>(hsv.s),
        std::bit_cast<uint32_t>(hsv.v), hsv.absoluteSaturation, hsv.absoluteBrightness, opacitySlot};
    const auto [it, inserted] = hsvColorMap.try_emplace(key, static_cast<uint32_t>(renderer.extraColorSlots_.size()));
    if (inserted) renderer.extraColorSlots_.push_back(ExtraColorSlot{false, colorSlot, hsv, {}, true, opacitySlot});
    return static_cast<uint32_t>(kColorChannelCount + it->second);
}

template <bool Observe>
void GpuStaticRenderer::ClassificationPass<Observe>::registerLiveSprites(GameObject* obj, bool standalone) {
    for (auto* sprite : {static_cast<CCSprite*>(obj), obj->m_colorSprite, obj->m_glowSprite}) {
        if (!sprite) continue;
        ctx.cls.liveRoots.push_back({sprite, {sprite->m_uID, standalone}});
    }
}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::registerLiveObject(GameObject* obj) {
    if (obj->m_isTrigger || hasHiddenObjectFlag(*obj) ||
        obj->m_hasParticles || obj->m_particle || obj->m_objectType == GameObjectType::CollisionObject ||
        !hasLiveObjectVisual(obj)) {
        if constexpr (Observe) {
            auto& r = audit->row();
            if (obj->m_isTrigger) r.skip("trigger", family("Trigger"));
            else if (hasHiddenObjectFlag(*obj)) r.skip("hidden flag", family("Hidden"));
            else if (obj->m_hasParticles || obj->m_particle) r.skip("particle system", family("Particle"));
            else if (obj->m_objectType == GameObjectType::CollisionObject) r.skip("collision only", family("Collision"));
            else r.skip("no live visual", family("NoVisual"));
        }
        return false;
    }

    registerLiveSprites(obj, true);
    return true;
}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::registerLiveAtlasObject(GameObject* obj, LiveDecoration category) {
    if (hasHiddenObjectFlag(*obj) || obj->m_addToNodeContainer) return false;
    if (obj->m_isUIObject) {

        if (category != LiveDecoration::Layout) return registerLiveFallback(obj, category);
        if (!registerLiveObject(obj)) return false;
        if constexpr (Observe) audit->row().disposition = "live_container";
        ++ctx.stats.liveContainerCounts[static_cast<size_t>(LiveContainer::UI)];
        return true;
    }
    auto z = obj->m_zLayer == ZLayer::Default ? obj->m_defaultZLayer : obj->m_zLayer;
    if (z == ZLayer::Default) z = ZLayer::B1;
    auto usesBatch = [&](CCSprite* sprite, CCSpriteBatchNode* batch) {
        auto* texture = sprite->getTexture();
        return texture && ctx.isLevelBatch(batch) &&
            batch->getTextureAtlas() && batch->getTexture() == texture && batch->getShaderProgram();
    };
    auto hasAtlas = [&](CCSprite* sprite, int zLayer, bool blend, int mode) {
        return usesBatch(sprite, ctx.asBatch(ctx.layer->parentForZLayer(zLayer, blend, mode, 0)));
    };
    const auto zLayer = static_cast<int>(z);
    const auto mode = obj->getParentMode();
    auto hasColorAtlas = [&](CCSprite* sprite, int zLayer) {
        return usesBatch(sprite, sprite->getBatchNode()) ||
            hasAtlas(sprite, zLayer, false, mode) || hasAtlas(sprite, zLayer, true, mode);
    };
    if (!hasColorAtlas(obj, zLayer) &&
        !(obj->m_colorSprite && hasColorAtlas(obj->m_colorSprite, zLayer + obj->m_colorZLayerRelated)) &&
        !(obj->m_glowSprite && !obj->m_hasNoGlow && (usesBatch(obj->m_glowSprite, obj->m_glowSprite->getBatchNode()) ||
            hasAtlas(obj->m_glowSprite, zLayer, true, kGlowParentMode)))) return false;

    registerLiveSprites(obj, false);
    if (renderer.stripGlow_ && canStripPotatoDecoration(*obj) && !ctx.cls.groupRepresentatives.contains(obj) &&
        !ctx.cls.protectedObjs.contains(obj)) {
        if (renderer.potatoMode_) renderer.potatoNativeDecorations_.insert(obj);
        if (auto* glow = obj->m_glowSprite; glow && !obj->m_hasNoGlow &&
            ((!obj->getDontDraw() && obj->getTexture()) || obj->m_colorSprite)) {
            auto* batch = ctx.asBatch(ctx.layer->parentForZLayer(zLayer, true, kGlowParentMode, 0));
            if (usesBatch(glow, batch) && (!glow->getParent() || glow->getParent() == batch) &&
                batch->getBlendFunc().dst == GL_ONE) {
                ctx.cls.potatoNativeGlows.push_back(glow);
                ctx.cls.potatoGlowBatches.insert(batch);
            }
        }
    }
    if constexpr (Observe) audit->row().decoration(category);
    ++ctx.stats.liveDecorationCounts[static_cast<size_t>(category)];
    if (renderer.potatoMode_) ctx.cls.potatoFallbackCategories.emplace(obj, category);
    return true;
}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::registerLiveFallback(GameObject* obj, LiveDecoration category) {
    if (!registerLiveObject(obj)) return false;
    if constexpr (Observe) audit->row().decoration(category);
    ++ctx.stats.liveDecorationCounts[static_cast<size_t>(category)];
    if (renderer.potatoMode_) ctx.cls.potatoFallbackCategories.emplace(obj, category);
    return true;
}

template <bool Observe>
void GpuStaticRenderer::ClassificationPass<Observe>::useLiveMotion() {
    if constexpr (Observe) audit->row().blockers |= audit->row().features & (family("AdvancedFollow") | family("Keyframe") |
                    family("FollowY") | family("DynamicRotate"));
    if (!registerLiveAtlasObject(obj, LiveDecoration::MotionTarget))
        registerLiveFallback(obj, LiveDecoration::MotionTarget);
    ++ctx.stats.rejUnsupported;
}

template <bool Observe>
void GpuStaticRenderer::ClassificationPass<Observe>::useLiveAudioScale() {
    if (!registerLiveAtlasObject(obj, LiveDecoration::AudioScale)) {
        if constexpr (Observe) audit->row().skip("audio atlas unavailable", family("Atlas"));
        ++ctx.stats.rejFlags;
    }
}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::useLiveLayout(std::string_view reason) {
    if constexpr (Observe) {
        audit->row().block(reason, family("Layout"));
        if (layoutFallback == LiveDecoration::Animation) audit->row().blockers |= family("Animation");
    }

    if (registerLiveAtlasObject(obj, layoutFallback)) {
        if (layoutFallback == LiveDecoration::Layout && !obj->m_isUIObject) ++ctx.stats.liveLayoutReasons[reason];
        return true;
    }
    if (layoutFallback == LiveDecoration::Animation && registerLiveFallback(obj, layoutFallback)) return true;
    if constexpr (Observe) audit->row().skip("layout atlas unavailable", family("Atlas"));
    ++ctx.stats.rejSubSprite;
    return false;
}

template <bool Observe>
void GpuStaticRenderer::ClassificationPass<Observe>::useLiveEffect(bool area, bool scale, bool enter, bool edgeFade) {
    if ((area || scale || enter || edgeFade) && registerLiveAtlasObject(obj, LiveDecoration::Effect)) {
        if constexpr (Observe) audit->row().effects = area | (scale << 1) | (enter << 2) | (edgeFade << 3);
        ctx.stats.liveAreaEffects += area;
        ctx.stats.liveScaleEffects += scale;
        ctx.stats.liveEnterEffects += enter;
        ctx.stats.liveEdgeFades += edgeFade;
    } else {
        if constexpr (Observe) audit->row().skip(area || scale || enter || edgeFade ? "effect atlas unavailable" :
                            "no live effect tag", area || scale || enter || edgeFade ? family("Atlas") : family("UnsupportedGroup"));
        ++ctx.stats.rejUnsupported;
    }
}

template <bool Observe>
void GpuStaticRenderer::ClassificationPass<Observe>::prepareGroups() {

    if (renderer.shaderLevel_ && ctx.graph.randomEnterChannels.any() && !ctx.graph.toggleGroups.empty() &&
        std::ranges::any_of(ctx.graph.areaMoveRoutes, [](const auto& route) { return route.second.hasXYVariance; })) {
        for (auto* obj : std::span(ctx.arr, ctx.count)) {
            if (!obj || !obj->m_groups || obj->m_isDontEnter || obj->m_ignoreEnter) continue;
            const auto channel = static_cast<size_t>(obj->m_enterChannel);
            if (channel >= kEnterChannelCount || !ctx.graph.randomEnterChannels[channel]) continue;
            const auto ids = std::span(*obj->m_groups).first(obj->m_groupCount);
            if (!std::ranges::any_of(ids, [&](int group) {
                    const auto at = ctx.graph.areaMoveRoutes.find(group);
                    return at != ctx.graph.areaMoveRoutes.end() && at->second.hasXYVariance;
                })) continue;
            for (const int group : ids)
                if (ctx.graph.toggleGroups.contains(group)) randomAreaToggles.insert(group);
        }
    }
    hsvColorMap.reserve(std::min<size_t>(ctx.count / 32, 4096));
    groupPulseMap.reserve(ctx.count / 32);
    renderer.extraColorSlots_.reserve(ctx.count / 32);
    ctx.cls.allowColorSprites = renderer.replayTransforms_;
    ctx.cls.allowGlow = renderer.replayTransforms_;
    ctx.cls.allowSpriteTrees = ctx.storageBindings > static_cast<GLint>(kSpriteTreeBinding) &&
        ctx.computeStorageBlocks > static_cast<GLint>(kSpriteTreeBinding);
    groupMembership.resize(size_t{1} << 16);
    const auto addMembership = [&](const auto& groups, GroupMembership flag) {
        for (int group : groups) {
            if (std::in_range<int16_t>(group)) groupMembership[static_cast<uint16_t>(group)] |= flag;
        }
    };
    addMembership(ctx.graph.moveGroups, Moves);
    addMembership(ctx.graph.groupFollowGroups, Follows);
    addMembership(ctx.graph.nativeMotionGroups, HasNativeMotion);
    addMembership(std::views::keys(ctx.graph.rotatingGroups), HasRotation);
    addMembership(ctx.graph.enhancedAnimationGroups, AnimatesEnhanced);
    addMembership(ctx.graph.startupMoveGroups, MovesAtStartup);
    addMembership(ctx.graph.toggleGroups, Toggles);
    addMembership(ctx.graph.instantAndEasedMoveGroups, MovesInstantAndEased);
    addMembership(ctx.graph.scaleRelativeRotationGroups, ScalesRelatively);
    addMembership(ctx.graph.expandedAreaGroups, HasExpandedArea);
    addMembership(ctx.graph.instantMoveGroups, MovesInstantly);
    addMembership(ctx.graph.selfPivotRotateGroups, RotatesAboutSelf);
    addMembership(ctx.graph.easedMoveGroups, MovesEased);
    addMembership(ctx.graph.editedAreaMoveTargets, HasEditedAreaMove);
    addMembership(ctx.graph.directAreaOnly, DirectAreaOnly);
    for (const auto& [group, triggers] : ctx.graph.areaSideTriggers) {
        if (std::in_range<int16_t>(group)) groupMembership[static_cast<uint16_t>(group)] |= HasAreaSideHistory;
    }

    for (int channel : ctx.graph.affectedEnterChannels) {
        if (static_cast<size_t>(channel) < enterMembership.size()) enterMembership[channel] |= kAuthoredEnter;
    }
    for (int channel : ctx.graph.nativeEnterChannels) {
        if (static_cast<size_t>(channel) < enterMembership.size()) enterMembership[channel] |= kNativeEnter;
    }

    constexpr unsigned areaModeShift = kAreaModeShift;
    groupEffects.resize(size_t{1} << 16);
    const auto addGroupEffect = [&](const auto& groups, GroupEffect effect) {
        for (int group : groups) {
            if (std::in_range<int16_t>(group)) groupEffects[static_cast<uint16_t>(group)] |= effect;
        }
    };
    addGroupEffect(ctx.graph.unsupportedGroups, Unsupported);
    addGroupEffect(ctx.graph.scaleGroups, Scale);
    addGroupEffect(ctx.graph.pivotScaleGroups, PivotScale);
    addGroupEffect(ctx.graph.reflectivePivotScaleGroups, ReflectivePivotScale);
    for (int group : ctx.graph.selfPivotDivideScaleGroups) {
        if (std::in_range<int16_t>(group) && ctx.graph.rotatingGroups.contains(group))
            groupEffects[static_cast<uint16_t>(group)] |= SelfPivotDivideRotate;
    }
    addGroupEffect(ctx.graph.nativeScaleGroups, NativeScale);
    addGroupEffect(std::views::keys(ctx.graph.rotatingGroups), Rotate);
    addGroupEffect(ctx.graph.nativeMotionGroups, NativeMotion);
    addGroupEffect(ctx.graph.keyframeGroups, Keyframe);
    addGroupEffect(ctx.graph.advancedFollowGroups, AdvancedFollow);
    addGroupEffect(ctx.graph.followYGroups, FollowY);
    addGroupEffect(ctx.graph.dynamicRotateGroups, DynamicRotate);
    addGroupEffect(ctx.graph.areaGroups, Area);
    addGroupEffect(ctx.graph.nativeAreaGroups, NativeArea);
    for (const auto& [group, route] : ctx.graph.linkedAreaRoutes) {
        if (std::in_range<int16_t>(group)) groupEffects[static_cast<uint16_t>(group)] |= LinkedArea;
    }
    for (const auto& [group, modes] : ctx.graph.areaModes) {
        if (std::in_range<int16_t>(group)) groupEffects[static_cast<uint16_t>(group)] |= modes << areaModeShift;
    }
    addGroupEffect(ctx.graph.areaVarianceGroups, AreaVariance);
}

template <bool Observe>
auto GpuStaticRenderer::ClassificationPass<Observe>::classifyRoute(GameObject* object) const -> ObjectRoute {
    ObjectRoute result;
    if (!object) return result;
    result.hidden = hasHiddenObjectFlag(*object);
    const auto type = object->m_objectType;
    result.gameplay = (object->m_classType == GameObjectClassType::Game &&
        (type == GameObjectType::Solid || type == GameObjectType::Slope || type == GameObjectType::Hazard)) ||
        ((type == GameObjectType::Hazard || type == GameObjectType::AnimatedHazard) && nativeAnimationVisual(*object));
    const bool candidate = !object->m_isTrigger && (result.gameplay || type == GameObjectType::Decoration);
    if (Observe || candidate) result.groups = inspectGroups(object);
    if (!candidate) return result;

    const auto& cls = ctx.cls;
    result.representative = cls.groupRepresentatives.contains(object);
    result.protectedTarget = cls.protectedObjs.contains(object);
    result.optimized = result.groups.key.count && cls.mixedOptimizedObjects.contains(object);
    if (const auto it = cls.motionTargets.find(object); it != cls.motionTargets.end()) result.motion = &it->second;
    if (const auto it = ctx.graph.linkedAreaTargets.find(object); it != ctx.graph.linkedAreaTargets.end())
        result.links = it->second;

    const auto& key = result.groups.key;
    auto& effects = result.effects;
    effects = result.groups.effects;
    auto& linkedModes = result.linkedModes;
    const auto linkedLists = result.links;
    const auto linkedGroup = [&](int group) {
        return std::ranges::any_of(linkedLists, [group](const auto& list) { return list.group == group; });
    };
    for (const auto& list : linkedLists) linkedModes |= list.modes;
    const bool linkedTintTarget = linkedModes == areaModeBit(GJAreaActionType::Tint);

    if (!linkedLists.empty() && linkedLists.front().targets && !linkedTintTarget) {

        effects &= ~(NativeArea | AreaVariance);
        for (int group : std::span(key.ids).first(key.count)) {
            const auto flags = groupEffects[static_cast<uint16_t>(group)];
            if (!linkedGroup(group)) effects |= flags & (NativeArea | AreaVariance);
            else if (auto direct = ctx.graph.directAreaModes.find(group); direct != ctx.graph.directAreaModes.end())
                effects |= (flags & AreaVariance) | (direct->second << kAreaModeShift);
        }
        effects |= Area | LinkedArea | (linkedModes << kAreaModeShift);
    }
    result.groupStage = resolveGroupStage(effects, !result.gameplay && (result.groups.membership & HasNativeMotion));
    result.area = resolveAreaModes(effects);
    result.nativeArea = result.area.nativeAreaGroup;
    result.nativeLinked = ctx.graph.nativeLinkedAreaTargets.contains(object);
    if (!result.nativeArea && !ctx.graph.routedDirectArea.empty()) {
        for (int group : std::span(key.ids).first(key.count)) {
            const auto routed = ctx.graph.routedDirectArea.find(group);
            if (routed == ctx.graph.routedDirectArea.end()) continue;
            if (!routed->second.members.contains(object)) {
                if (linkedGroup(group)) continue;
                result.nativeArea = true;
                break;
            }
            if (linkedGroup(group)) {

                result.nativeArea = true;
                break;
            }
            result.routedDirect = true;
        }
    }
    const int channel = object->m_enterChannel;
    const bool indexed = static_cast<size_t>(channel) < enterMembership.size();
    result.authoredEnter = indexed ? (enterMembership[channel] & kAuthoredEnter) != 0 :
        ctx.graph.affectedEnterChannels.contains(channel);
    result.nativeEnter = indexed ? (enterMembership[channel] & kNativeEnter) != 0 :
        ctx.graph.nativeEnterChannels.contains(channel);
    result.color = resolveColorRoute({object, cls.allowColorSprites ? activeColorSprite(object) : nullptr,
        renderer.initBlending_, ctx.graph.dynamicBlending, result.gameplay || result.representative});
    return result;
}

template <bool Observe>
std::generator<float> GpuStaticRenderer::ClassificationPass<Observe>::run(double* classifyTime) {
    prepareGroups();
    co_yield 86.65f;
    prepareRetention();
    co_yield 86.8f;
    if (renderer.stripGlow_) potatoFilter.emplace();
    if (renderer.fixRenderBugs_) {
        auto* frames = CCSpriteFrameCache::sharedSpriteFrameCache()->m_pSpriteFrames;
        auto& analysis = TextureAlphaAnalysis::shared();
        TextureAlphaAnalysis::Stats alphaStats;
        for (auto [name, frame] : CCDictionaryExt<std::string_view, CCSpriteFrame*>(frames)) {
            if (!frame) continue;
            if (name.starts_with("d_gradient_")) {
                gradientFrames.push_back(frame);
            } else if (name.ends_with("_glow_001.png")) {
                auto* tex = frame->getTexture();
                auto* analyzed = analysis.texture(tex, alphaStats);
                if (!analyzed) continue;
                const auto r = frame->getRectInPixels();
                const int rw = static_cast<int>(std::lround(frame->isRotated() ? r.size.height : r.size.width));
                const int rh = static_cast<int>(std::lround(frame->isRotated() ? r.size.width : r.size.height));
                const int x0 = static_cast<int>(std::lround(r.origin.x));
                const int y0 = static_cast<int>(std::lround(r.origin.y));
                const auto trim = analyzed->glowEdgeInsets({x0, y0, x0 + rw, y0 + rh}, alphaStats);
                if (trim.any()) {
                    glowSeamInsets.push_back({tex, frame->isRotated(), frame->getRect(), trim.uv, trim.geom});
                }
            } else {
                auto* tex = frame->getTexture();
                auto* analyzed = analysis.texture(tex, alphaStats);
                if (!analyzed) continue;
                const auto r = frame->getRectInPixels();
                const int rw = static_cast<int>(std::lround(frame->isRotated() ? r.size.height : r.size.width));
                const int rh = static_cast<int>(std::lround(frame->isRotated() ? r.size.width : r.size.height));
                const int x0 = static_cast<int>(std::lround(r.origin.x));
                const int y0 = static_cast<int>(std::lround(r.origin.y));
                const auto bleed = analyzed->atlasBleedInsets({x0, y0, x0 + rw, y0 + rh}, alphaStats);
                if (bleed[0] > 0.f || bleed[1] > 0.f || bleed[2] > 0.f || bleed[3] > 0.f) {
                    const auto rr = frame->getRect();
                    atlasBleedInsets.emplace(
                        BleedKey{tex, frame->isRotated(),
                                 static_cast<int>(std::lround(rr.origin.x * 4.f)),
                                 static_cast<int>(std::lround(rr.origin.y * 4.f)),
                                 static_cast<int>(std::lround(rr.size.width * 4.f)),
                                 static_cast<int>(std::lround(rr.size.height * 4.f))},
                        bleed);
                }
            }
        }
        analysis.releasePixels();
    }
    skipHsv = ctx.mod->getLaunchFlag("gpu-skip-hsv");
    skipGrouped = ctx.mod->getLaunchFlag("gpu-skip-grouped");
    skipUngrouped = ctx.mod->getLaunchFlag("gpu-skip-ungrouped");

    analyzeSectionOrder = !renderer.skipGuards_ && !renderer.keepNativeDecorations_ && !renderer.potatoMode_;
    ctx.phase.switchTo(classifyTime);
    const auto workers = initWorkerCount(ctx.count, 16384);
    const auto stride = std::max<size_t>(1, (ctx.count + workers - 1) / workers);
    std::array<std::vector<ObjectRoute>, kMaxInitWorkers> routes;
    runInitWorkers(workers, [&](size_t worker) {
        auto& local = routes[worker];
        const size_t first = stride * worker, end = std::min(first + stride, size_t(ctx.count));
        local.reserve(end - first);
        for (size_t index = first; index < end; ++index) local.push_back(classifyRoute(ctx.arr[index]));
    });

    co_yield 86.9f;

    struct KeySource {
        const ColorActionSprite* action = nullptr;
        int channel = 0;
        bool seen = false;
        bool conflict = false;
    };
    std::vector<KeySource> sources(ctx.layer->m_keyColors.size());
    const auto recordSource = [&](int key, int channel, const ColorActionSprite* action) {
        if (key <= 0 || static_cast<size_t>(key) >= sources.size()) return;
        auto& source = sources[key];
        if (!source.seen) source = {action, channel, true, false};
        else if (source.channel != channel || source.action != action) source.conflict = true;
    };
    const auto conflictingSource = [&](int key) {
        return key > 0 && static_cast<size_t>(key) < sources.size() && sources[key].conflict;
    };

    unsigned sceneArrival = 0;
    constexpr size_t scanLookahead = 8;
    for (size_t index = 0; index < ctx.count; ++index) {
        if (index + scanLookahead < ctx.count && ctx.arr[index + scanLookahead]) {
            const auto* pf = ctx.arr[index + scanLookahead];
            prefetchRead(&pf->m_mainColorKeyIndex);
            prefetchRead(&pf->m_colorSprite);
        }
        auto* root = ctx.arr[index];
        if (!root) continue;
        recordSource(root->m_mainColorKeyIndex, root->m_activeMainColorID, root->m_mainActionSprite);
        auto* colorSprite = activeColorSprite(root);
        if (!colorSprite) continue;
        recordSource(root->m_detailColorKeyIndex, root->m_activeDetailColorID, root->m_detailActionSprite);
        sceneArrival = std::max(sceneArrival, static_cast<unsigned>(colorSprite->m_uOrderOfArrival));
        const auto& route = routes[index / stride][index % stride];
        const auto& c = route.color;
        if (!(c.independentNormalDetail || (c.blending && !c.detailBlending))) continue;
        auto* texture = colorSprite->getTexture();
        auto& depth = splitDepths[{SpriteClassification::depth(*root), texture ? texture->getName() : 0u}];
        if (!depth.seen) depth.first = route.groups.key;
        depth.seen = true;
        depth.heterogeneous |= depth.first != route.groups.key;
        depth.columns.push_back(root->m_outerSectionIndex);
        if (route.gameplay || route.representative || route.protectedTarget ||
            route.groupStage.unsupportedEffect || route.groupStage.nativeScale ||
            route.nativeArea || route.nativeEnter ||
            root->m_hasGroupParent || root->m_hasGroupParentsString) {
            depth.lateColumns.push_back(root->m_outerSectionIndex);
        }
        if (movingGroups(route.groups)) {
            depth.mobileColumns.push_back(root->m_outerSectionIndex);
            for (size_t j = 0; j < route.groups.key.count; ++j) {
                const auto group = route.groups.key.ids[j];
                if (ctx.graph.toggleGroups.contains(group)) movingSplitToggles.insert(group);
            }
            const auto width = root->m_colorSprite->getContentSize().width * std::abs(root->getScaleX());
            depth.movingSpans.emplace_back(root->m_positionX - 0.5 * width, root->m_positionX + 0.5 * width);
        }
    }

    if (!splitDepths.empty()) {
        for (size_t index = 0; index < ctx.count; ++index) {
            if (index + scanLookahead < ctx.count && ctx.arr[index + scanLookahead]) {
                prefetchRead(&ctx.arr[index + scanLookahead]->m_uniqueID);
            }
            const auto* root = ctx.arr[index];
            if (!root || root->m_isTrigger || static_cast<unsigned>(root->m_uniqueID) < sceneArrival) continue;
            const auto& color = routes[index / stride][index % stride].color;
            if (color.blending && !color.isDynBlend) continue;

            const auto z = SpriteClassification::depth(*root);
            for (auto it = splitDepths.lower_bound({z, 0u}); it != splitDepths.end() && it->first.first == z; ++it)
                it->second.lateColumns.push_back(root->m_outerSectionIndex);
        }
    }
    for (auto& [_, depth] : splitDepths) {
        if (!depth.heterogeneous) {
            auto& spans = depth.movingSpans;
            std::ranges::sort(spans);
            for (size_t i = 1; i < spans.size(); ++i) depth.overlap |= spans[i].first < spans[i - 1].second;
        }
        std::ranges::sort(depth.columns);
        depth.columns.erase(std::unique(depth.columns.begin(), depth.columns.end()), depth.columns.end());
        std::ranges::sort(depth.mobileColumns);
        depth.mobileColumns.erase(std::unique(depth.mobileColumns.begin(), depth.mobileColumns.end()), depth.mobileColumns.end());
        std::ranges::sort(depth.lateColumns);
        depth.lateColumns.erase(std::unique(depth.lateColumns.begin(), depth.lateColumns.end()), depth.lateColumns.end());

        if (!depth.columns.empty() && (!depth.lateColumns.empty() || !depth.mobileColumns.empty())) {
            const auto width = static_cast<int>(kReplayDensityWindowSections);
            auto nearAny = [&](int col, const std::vector<int>& cols) {
                auto it = std::lower_bound(cols.begin(), cols.end(), col - width);
                return it != cols.end() && *it <= col + width;
            };
            std::vector<uint8_t> blocked(depth.columns.size(), 0);
            for (size_t k = 0; k < depth.columns.size(); ++k) {
                if (nearAny(depth.columns[k], depth.lateColumns) || nearAny(depth.columns[k], depth.mobileColumns))
                    blocked[k] = 1;
            }
            for (size_t k = 1; k < depth.columns.size(); ++k) {
                if (blocked[k - 1] && depth.columns[k] - depth.columns[k - 1] <= width) blocked[k] = 1;
            }
            for (size_t k = depth.columns.size(); k-- > 1;) {
                if (blocked[k] && depth.columns[k] - depth.columns[k - 1] <= width) blocked[k - 1] = 1;
            }
            for (size_t k = 0; k < depth.columns.size(); ++k) {
                if (blocked[k]) depth.lateColumns.push_back(depth.columns[k]);
            }
            std::ranges::sort(depth.lateColumns);
            depth.lateColumns.erase(std::unique(depth.lateColumns.begin(), depth.lateColumns.end()), depth.lateColumns.end());
        }
    }

    auto* actionManager = CCDirector::sharedDirector()->getActionManager();
    anyRunningActions = actionManager && actionManager->m_pTargets != nullptr;
    InitCast<LabelGameObject> asLabel;
    InitCast<EnhancedGameObject> asEnhanced;
    if (analyzeSectionOrder) sectionOrderCandidates.reserve(ctx.count);

    constexpr size_t interval = 8192;
    size_t next = interval;

    for (i = 0; ; ++i) {
        const auto orderedEnd = ctx.count + ctx.cls.deferredRepresentatives.size();
        if (i == orderedEnd) {
            co_yield 92.55f;
            finishRetention();
            co_yield 92.65f;
            analyzeSectionOrder = false;
        }
        if (i >= orderedEnd + delayedLayouts.size()) break;
        if (i == next && i < ctx.count) {
            next += interval;
            co_yield 87.f + 5.5f * static_cast<float>(i) / ctx.count;
        }
        if (i + scanLookahead < ctx.count && ctx.arr[i + scanLookahead]) {
            const auto* pf = ctx.arr[i + scanLookahead];
            prefetchRead(pf);
            prefetchRead(&pf->m_colorSprite);
            prefetchRead(&pf->m_positionX);
        }
        const size_t index = i < ctx.count ? i : i < orderedEnd ?
            ctx.cls.deferredRepresentatives[i - ctx.count] : delayedLayouts[i - orderedEnd].index;
        obj = ctx.arr[index];
        objRunningActions = anyRunningActions ? 2 : 0;
        objectRoute = &routes[index / stride][index % stride];
        auto* label = asLabel(obj);
        if constexpr (Observe) {
            audit->begin(index);
            if (!obj) audit->row().skip("null object", family("Null"));
            else if (i < ctx.count) {
                const auto& info = objectRoute->groups;
                const auto type = obj->m_objectType;
                const bool game = !obj->m_isTrigger && type != GameObjectType::Decoration &&
                    (type == GameObjectType::Solid || type == GameObjectType::Slope || type == GameObjectType::Hazard ||
                     liveGameplayCategory(*obj) != LiveGameplay::Count);
                audit->row().describe(*obj, ctx, info.effects, info.membership, game, objectRoute->hidden,
                                      label != nullptr);
            }
        }
        if (!obj) continue;
        if (label) {
            if (label->m_label && !objectRoute->hidden)
                ++ctx.stats.liveDecorationCounts[static_cast<size_t>(LiveDecoration::BitmapText)];
            if constexpr (Observe) {
                auto& r = audit->row();
                if (!label->m_label) r.skip("missing bitmap label", family("Bitmap"));
                else if (objectRoute->hidden) r.skip("hidden bitmap", family("Bitmap") | family("Hidden"));
                else {
                    r.block("bitmap text", family("Bitmap"));
                    r.decoration(LiveDecoration::BitmapText);
                }
            }
            continue;
        }
        type = obj->m_objectType;

        const bool screenSprite = obj->m_isUIObject && renderer.replayTransforms_ &&
            type == GameObjectType::Decoration && obj->m_classType == GameObjectClassType::Game &&
            !obj->m_hasParticles && !obj->m_particle && !objHasRunningActions();
        const bool customContainer = obj->m_addToNodeContainer || (obj->m_isUIObject && !screenSprite);
        if (customContainer && !obj->m_isTrigger && !objectRoute->hidden) {
            if constexpr (Observe) {
                audit->row().block(obj->m_isUIObject ? (obj->m_addToNodeContainer ? "UI and custom container" :
                    "UI container") : "custom container", audit->row().features & (family("UI") | family("Custom")));
            }
            ++ctx.stats.containerFlags;
            ctx.stats.nodeContainerFlags += obj->m_addToNodeContainer;
            ctx.stats.uiObjectFlags += obj->m_isUIObject;
            if (registerLiveObject(obj)) {

                const auto route = obj->m_isUIObject ? (obj->m_addToNodeContainer ? LiveContainer::Both : LiveContainer::UI)
                                                    : LiveContainer::Custom;
                if constexpr (Observe) audit->row().disposition = "live_container";
                ++ctx.stats.liveContainerCounts[static_cast<size_t>(route)];
            } else {
                ++ctx.stats.nativeContainers;
                ++ctx.stats.rejFlags;
            }
            continue;
        }

        if (type == GameObjectType::Decoration && (obj->m_objectID == kPortalBackObjectId ||
            obj->m_objectID == kTeleportExitObjectId || obj->m_objectID == kAlternateTeleportExitObjectId)) {
            if constexpr (Observe) audit->row().skip(obj->m_objectID == kPortalBackObjectId ? "portal back" : "teleport exit", family("PortalBack"));
            if (!obj->m_isTrigger) registerLiveSprites(obj, true);
            continue;
        }
        if (type == GameObjectType::Decoration && obj->m_objectID == kKeyholeObjectId && obj->m_colorSpriteLocked) {

            if constexpr (Observe) audit->row().skip("locked keyhole", family("Keyhole"));
            registerLiveObject(obj);
            continue;
        }
        if (type != GameObjectType::Decoration && !obj->m_isTrigger && !obj->m_isUIObject) {
            const auto category = liveGameplayCategory(*obj);
            const bool pickupOrBreakable = category >= LiveGameplay::SecretCoin && category <= LiveGameplay::Breakable;
            const bool hazardVisual = category == LiveGameplay::AnimatedHazard && objectRoute->gameplay &&
                !objectRoute->protectedTarget && !objectRoute->motion && objectRoute->links.empty() &&
                nativeAnimationVisual(*obj) && renderer.replayTransforms_ && !objHasRunningActions();
            if (category != LiveGameplay::Count && !hazardVisual &&
                (pickupOrBreakable ? hasLiveObjectVisual(obj) :
                    (obj->getTexture() || obj->m_colorSprite || obj->m_glowSprite || obj->getChildrenCount()))) {

                registerLiveSprites(obj, true);
                if constexpr (Observe) {
                    audit->row().block(census::gameplayNames[static_cast<size_t>(category)], family("Gameplay"));
                    audit->row().disposition = "live_gameplay";
                    if (category == LiveGameplay::AnimatedHazard) audit->row().blockers |= family("Animation");
                }
                ++ctx.stats.liveGameplayCounts[static_cast<size_t>(category)];
                continue;
            }
        }
        gameplay = objectRoute->gameplay;
        if (!gameplay && type != GameObjectType::Decoration) {
            registerLiveFallback(obj, LiveDecoration::Other);
            if constexpr (Observe) {
                if (audit->row().disposition != "skipped_early_exit")
                    audit->row().block("other native type", family("OtherType"));
            }
            continue;
        }
        if (obj->m_isTrigger) {
            if constexpr (Observe) audit->row().skip("trigger", family("Trigger"));
            continue;
        }
        potatoDecoration = renderer.potatoMode_ && !gameplay;
        representative = objectRoute->representative;
        const bool potatoCanDetach = renderer.stripGlow_ && !gameplay && canStripPotatoDecoration(*obj) &&
            !representative && !objectRoute->protectedTarget && !ctx.graph.linkedAreaTargets.contains(obj);
        if (potatoCanDetach) {
            if (!objectRoute->motion && potatoFilter->isOverlay(*obj, objectRoute->color.blending)) {
                ctx.cls.potatoStripped->insert(obj);
                ++ctx.cls.potatoOverlayIds[obj->m_objectID];
                continue;
            }
        }
        relaxedRounding = renderer.skipGuards_ || potatoDecoration;
        if (representative && i < ctx.count && renderer.replayTransforms_) {

            if constexpr (Observe) audit->deferred.push_back(i);
            ctx.cls.deferredRepresentatives.push_back(i);
            continue;
        }
        groups = objectRoute->groups;
        authoredEnter = !obj->m_isUIObject && objectRoute->authoredEnter;
        nativeEnter = objectRoute->nativeEnter;
        keepNativeObject = gameplay || representative;
        enhanced = obj->m_classType == GameObjectClassType::Enhanced;
        sharedComboOnly = false;
        disabledRotation = false;
        rotatingDecoration = nullptr;
        syncedDecoration = nullptr;
        pendingHeldFrame = nullptr;
        settledToggleFrame = false;
        prepareHeldFrame = nullptr;
        detachArea = false;
        if (!gameplay) {
            const bool spriteClass = obj->m_classType == GameObjectClassType::Game || enhanced ||
                obj->m_classType == GameObjectClassType::Animated;

            if (obj->m_linkVisibleIndex > 0 && renderer.replayTransforms_ &&
                obj->m_classType == GameObjectClassType::Game && groups.key.count &&
                obj->m_groupCount == groups.key.count && !hasGroup(HasNativeMotion) &&
                !objectRoute->hidden && !objectRoute->protectedTarget && !objectRoute->nativeLinked &&
                !objectRoute->area.usesArea && !objectRoute->nativeArea && !obj->m_hasAreaParent &&
                !obj->m_hasGroupParent && !obj->m_hasGroupParentsString && !obj->m_isUIObject &&
                !obj->m_addToNodeContainer && !obj->m_usesAudioScale && !obj->m_hasAnimatedChild &&
                !obj->m_colorSprite && !obj->m_glowSprite && !obj->getChildrenCount() &&
                !obj->m_useObjectRect && !obj->m_shouldUseOuterOb && !obj->isIgnoreAnchorPointForPosition() &&
                !obj->getSkewX() && !obj->getSkewY() && obj->getRotationX() == obj->getRotationY() &&
                !objHasRunningActions() && !obj->m_hasParticles && !obj->m_particle) {
                keepNativeObject = true;
            } else if (obj->m_linkVisibleIndex > 0) {
                if constexpr (Observe) audit->row().block("Link Visible", family("LinkVisible"));
                if (!spriteClass || !registerLiveAtlasObject(obj, LiveDecoration::Effect)) {
                    registerLiveFallback(obj, LiveDecoration::Effect);
                }
                ++ctx.stats.rejUnsupported;
                continue;
            }
            if (objectRoute->protectedTarget || obj->m_hasGroupParent || (representative &&
                (!renderer.replayTransforms_ || (obj->m_classType != GameObjectClassType::Game && !nativeAnimationVisual(*obj)) ||
                 hasGroup(HasNativeMotion)))) {
                if constexpr (Observe) {
                    auto& r = audit->row();
                    r.block(objectRoute->protectedTarget ? "protected target" : obj->m_hasGroupParent ?
                        "group parent" : "protected representative", family("Anchor"));
                    r.test(obj->m_hasGroupParent, condition("group parent"));
                    r.test(representative, condition("group representative"));
                    r.blockers |= r.features & (family("GroupParent") | family("GroupRepresentative") | family("NativeMotion"));
                }
                if (!spriteClass || !registerLiveAtlasObject(obj, LiveDecoration::Anchor)) {
                    registerLiveFallback(obj, LiveDecoration::Anchor);
                }
                ++ctx.stats.rejProt;
                continue;
            }
        }

        const bool audioDecoration = !gameplay && type == GameObjectType::Decoration &&
            obj->m_usesAudioScale && !obj->m_hasNoAudioScale;
        const bool audioEffect = audioDecoration && obj->m_classType == GameObjectClassType::Effect &&
            obj->m_isNoTouch && !obj->m_hasParticles && !obj->m_particle && !objHasRunningActions();
        nativeMotion = !gameplay && hasGroup(HasNativeMotion);
        if (nativeMotion && (!renderer.replayTransforms_ || (!audioEffect && obj->m_classType != GameObjectClassType::Game))) {
            if constexpr (Observe) audit->row().block("motion class", family("NativeMotion"));
            useLiveMotion();
            continue;
        }

        const bool animatedAudio = audioEffect && (obj->getHasRotateAction() || obj->getHasSyncedAnimation());
        if ((!audioEffect || animatedAudio) && obj->m_classType != GameObjectClassType::Game) {
            auto* fixed = (enhanced || animatedAudio) ? asEnhanced(obj) : nullptr;

            const bool animateTarget = hasGroup(AnimatesEnhanced);
            const bool canReplay = fixed && renderer.replayTransforms_ && (!keepNativeObject || nativeAnimationVisual(*obj));

            const bool enhancedRotation = canReplay && !animateTarget &&
                fixed->getHasRotateAction() && !fixed->getHasSyncedAnimation() && !fixed->m_hasAnimatedChild &&
                !objHasRunningActions() && !fixed->m_hasParticles && !fixed->m_particle;

            disabledRotation = enhancedRotation && fixed->m_disableRotation;
            if (canReplay && fixed->getHasSyncedAnimation() &&
                !fixed->getHasRotateAction() && !fixed->m_visible && !fixed->m_usesSpecialAnimation &&
                !fixed->m_animateOnTrigger && fixed->m_frames > 1 && !fixed->m_hasAnimatedChild &&
                !(animateTarget && authoredEnter && hasGroup(Moves)) &&
                (fixed->m_singleFrame <= 0 || (fixed->m_animationOffset && fixed->m_singleFrame <= fixed->m_frames)) &&
                (!fixed->m_glowSprite || !hasRunningActions(fixed->m_glowSprite)) &&
                !objHasRunningActions() && !fixed->m_hasParticles && !fixed->m_particle &&
                !fixed->m_usesAudioScale && std::isfinite(std::bit_cast<float>(fixed->m_animationRandomizedStartValue)) &&
                std::isfinite(fixed->m_frameTime) && fixed->m_frameTime > 0.0f &&
                ctx.storageBindings > static_cast<GLint>(kAnimationStateBinding) &&
                ctx.computeStorageBlocks > static_cast<GLint>(kAnimationStateBinding)) {
                syncedDecoration = fixed;

                sharedComboOnly = !seedsSyncedCombo(obj->m_objectID);
            }
            if (enhancedRotation && !disabledRotation && fixed->getChildrenCount() > 0 &&
                std::isfinite(fixed->m_rotationAnimationSpeed) && std::isfinite(fixed->m_rotationDelta) &&
                ctx.storageBindings > static_cast<GLint>(kAnimationStateBinding) &&
                ctx.computeStorageBlocks > static_cast<GLint>(kAnimationStateBinding)) {
                rotatingDecoration = fixed;
            }
            if (!disabledRotation && !rotatingDecoration && !syncedDecoration) {
                if (fixed && fixed->m_singleFrame > 0) ++ctx.stats.fixedFramesAuthored;
                if (!fixed || !supportsFixedFrameDecoration(*fixed, anyRunningActions) ||
                    obj->m_hasParticles || obj->m_particle) {
                    if constexpr (Observe) {
                        auto& r = audit->row();
                        r.test(!fixed, condition("missing Enhanced class"));
                        if (fixed) {
                            r.test(!fixed->getHasSyncedAnimation(), condition("no synced animation"));
                            r.test(fixed->getHasRotateAction(), condition("rotation action"), family("RotateAction"));
                            r.test(fixed->m_usesSpecialAnimation, condition("special animation"), family("SpecialAnimation"));
                            r.test(fixed->m_animateOnTrigger, condition("animate on trigger"));
                            r.test(fixed->m_animationOffset, condition("animation offset"));
                            r.test(fixed->m_singleFrame <= 0 || fixed->m_singleFrame > fixed->m_frames, condition("frame range"));
                            r.test(fixed->m_hasAnimatedChild, condition("animated child"), family("AnimatedChild"));
                            r.test(objHasRunningActions(), condition("running actions"));
                        }
                        r.test(animateTarget, condition("enhanced group"));
                        r.test(obj->m_hasParticles || obj->m_particle, condition("attached particles"), family("Particle"));
                        audit->row().block(!fixed ? "non-fixed animation class" :
                            animateTarget ? "triggered Enhanced animation" :
                            !supportsFixedFrameDecoration(*fixed, anyRunningActions) ? "unsupported Enhanced animation" :
                            "animation particles", family("Animation"));
                    }
                    if ((!fixed && obj->m_classType != GameObjectClassType::Animated) ||
                        !registerLiveAtlasObject(obj, LiveDecoration::Animation)) {
                        registerLiveFallback(obj, LiveDecoration::Animation);
                    }
                    continue;
                }
                if (obj->m_groupCount > 0 && (!obj->m_groups || obj->m_groupCount > obj->m_groups->size())) {
                    if constexpr (Observe) audit->row().skip("invalid groups", family("InvalidGroups"));
                    continue;
                }

                const auto ids = std::span(groups.key.ids).first(groups.key.count);
                const bool heldGeometry = objectRoute->area.move && objectRoute->area.rotate &&
                    std::ranges::any_of(ids, [&](int g) {
                        const auto it = ctx.graph.areaMoveRoutes.find(g);
                        return it != ctx.graph.areaMoveRoutes.end() && it->second.hasXYVariance;
                    });

                const bool sharedHsv = fixed->m_baseColor && fixed->m_detailColor &&
                    fixed->m_baseColor->m_usesHSV && fixed->m_detailColor->m_usesHSV &&
                    objectRoute->color.colorID == objectRoute->color.detailColorID;
                const bool inactive = !sharedHsv && !keepNativeObject && !fixed->m_isActivated;
                if (inactive && (fixed->m_isDontEnter || fixed->m_ignoreEnter || !authoredEnter) &&
                    (heldGeometry || std::ranges::any_of(ids, [&](int g) { return randomAreaToggles.contains(g); }))) {
                    if (fixed->m_maybeAnimationVariableXInt != fixed->m_singleFrame)
                        fixed->updateSyncedAnimation(0.0f, 0);
                    settledToggleFrame = fixed->m_maybeAnimationVariableXInt == fixed->m_singleFrame;
                }

                const bool simpleRoot = (!fixed->getDontDraw() && !fixed->getChildrenCount()) ||
                    (fixed->m_objectID == 1518 && fixed->getDontDraw() && fixed->getChildrenCount() == 1);
                if (inactive && simpleRoot && fixed->m_maybeAnimationVariableXInt <= 0 &&
                    (!fixed->m_visible || fixed->m_animationStart <= 0.f) &&
                    !(fixed->m_animationShouldUseSpeed && fixed->m_animationSpeed < 0.f) &&
                    !fixed->m_glowSprite && !fixed->m_useObjectRect && !fixed->m_unk28c &&
                    !fixed->m_hasAreaParent && !objectRoute->area.usesArea &&
                    objectRoute->links.empty() && !objectRoute->hidden) {
                    prepareHeldFrame = fixed;
                } else if (fixed->m_maybeAnimationVariableXInt != fixed->m_singleFrame) {
                    pendingHeldFrame = fixed;
                } else {
                    ++ctx.stats.fixedFramesReady;
                }
            }
        }
        if (obj->m_hasParticles || obj->m_particle) {
            if constexpr (Observe) audit->row().skip("particle system", family("Particle"));
            continue;
        }

        const bool hidden = objectRoute->hidden;
        audioScale = !potatoCanDetach && obj->m_usesAudioScale && !obj->m_hasNoAudioScale;
        if ((obj->m_usesAudioScale || obj->m_customAudioScale) && !hidden) {
            ++ctx.stats.audioFlags;
            ctx.stats.usesAudioScaleFlags += obj->m_usesAudioScale;
            ctx.stats.customAudioScaleFlags += obj->m_customAudioScale;
        }
        if (audioScale && !hidden && (gameplay || !renderer.replayTransforms_ ||
            obj->m_isScaleStick || obj->isIgnoreAnchorPointForPosition())) {
            if constexpr (Observe) audit->row().block("audio anchor", family("Audio"));
            useLiveAudioScale();
            continue;
        }
        if (hidden) {
            if constexpr (Observe) audit->row().skip("hidden flag", family("Hidden"));

            const bool preserveRotorOrder = rotatingDecoration && obj->m_colorSprite && !randomAreaToggles.empty();
            if (ctx.cls.hiddenDetached && !renderer.keepNativeDecorations_ && !preserveRotorOrder &&
                canStripPotatoDecoration(*obj) &&
                obj->m_classType != GameObjectClassType::Effect &&
                obj->m_isHide && obj->m_isInvisible && !obj->m_hasAreaParent &&
                !objectRoute->representative && !objectRoute->protectedTarget &&
                !ctx.cls.motionTargets.contains(obj) &&
                !ctx.graph.linkedAreaTargets.contains(obj) && !ctx.graph.nativeLinkedAreaTargets.contains(obj)) {
                const auto ids = std::span(groups.key.ids).first(groups.key.count);
                const bool orderSensitive = hasGroup(Moves) && !renderer.skipGuards_ && renderer.shaderLevel_ &&
                    std::ranges::any_of(ids, [&](int g) {
                        return randomAreaToggles.contains(g) || ctx.cls.wrapMotionGroups.contains(g);
                    });
                if (!orderSensitive) {
                    if (analyzeSectionOrder && obj->m_outerSectionIndex >= 0) {
                        hiddenSectionOrderCandidates.push_back(obj);
                    } else {
                        ctx.cls.hiddenDetached->insert(obj);
                    }
                }
            }
            ctx.stats.hideFlags += obj->m_isHide;
            ctx.stats.invisibleFlags += obj->m_isInvisible;
            ctx.stats.disabledFlags += obj->m_isDisabled;
            ctx.stats.disabled2Flags += obj->m_isDisabled2;
            ctx.stats.invisibleBlockFlags += obj->m_isInvisibleBlock;
            ctx.stats.usesAudioScaleFlags += obj->m_usesAudioScale;
            ctx.stats.customAudioScaleFlags += obj->m_customAudioScale;
            ctx.stats.nodeContainerFlags += obj->m_addToNodeContainer;
            ctx.stats.uiObjectFlags += obj->m_isUIObject;
            ++ctx.stats.hiddenFlags;
            ++ctx.stats.rejFlags;
            continue;
        }

        layoutFallback = syncedDecoration && sharedComboOnly ? LiveDecoration::Animation :
            audioScale ? LiveDecoration::AudioScale : LiveDecoration::Layout;
        if (conflictingSource(obj->m_mainColorKeyIndex) ||
            (obj->m_colorSprite && conflictingSource(obj->m_detailColorKeyIndex))) {
            if constexpr (Observe) audit->row().blockers |= family("Color");
            useLiveLayout("shared color key with different channels");
            continue;
        }
        if (!layout() || !effects() || !bounds() || !selectCombo()) continue;
        if (detachArea || detachedDetail || detachedLayout || audioEffect || ((sharedComboOnly || rotatingDecoration || syncedDecoration) && needsDetachment())) {
            if (rotatingDecoration || syncedDecoration) layoutFallback = LiveDecoration::Animation;
            if (keepNativeObject || pendingBounds || (detachedDetail && pendingHeldFrame) || requiresNativeOrder()) {
                useLiveLayout("native sprite order");
                continue;
            }
            if (analyzeSectionOrder && obj->m_outerSectionIndex >= 0 && !movingGroups(groups)) {
                delayedLayouts.push_back({index, layoutFallback});
                continue;
            }
        }
        if (!finishGeometry()) continue;
        prepareFont();
        emit();
    }
    if (ctx.profileLoad && renderer.fixRenderBugs_) {
        log::info("Render fixes: over-limit font batches={} stale affine guards bypassed={} precise pivot combos={}",
            ctx.fontUsage.size(), stalePoses, std::ranges::count_if(renderer.comboCpu_, &GroupComboCpuState::precisePivotRotation));
    }
}

template <bool Observe>
std::generator<float> GpuStaticRenderer::classifySpritesImpl(InitContext& ctx, census::Census* audit) {

    double* classifyTime = nullptr;
    if (ctx.profileLoad) {
        if constexpr (!Observe) {
            if (!potatoMode_ && ctx.mod->getLaunchFlag("object-census")) {
                census::Census data(ctx.count);
                for (float progress : classifySpritesImpl<true>(ctx, &data)) co_yield progress;
                data.write(ctx, skipGuards_ && fixRenderBugs_, keepNativeDecorations_);
                co_return;
            }
        }
        classifyTime = &ctx.classifyMs;
    }
    ClassificationPass<Observe> pass(*this, ctx, audit);
    for (float progress : pass.run(classifyTime)) co_yield progress;
}

template struct GpuStaticRenderer::ClassificationPass<false>;
template struct GpuStaticRenderer::ClassificationPass<true>;

}
#endif
