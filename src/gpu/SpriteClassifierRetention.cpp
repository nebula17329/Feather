#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRendererInternal.hpp"
#include <Geode/Geode.hpp>
using namespace geode::prelude;
namespace gdopti::gpu {

bool GpuStaticRenderer::validSectionSlot(const GameObject& obj) const {
    const size_t x = obj.m_outerSectionIndex, y = obj.m_middleSectionIndex, index = obj.m_someOtherIndex;
    if (x >= layer_->m_sections.size() || x >= layer_->m_sectionSizes.size()) return false;
    auto* column = layer_->m_sections[x];
    auto* sizes = layer_->m_sectionSizes[x];
    if (!column || !sizes || y >= column->size() || y >= sizes->size()) return false;
    auto* cell = (*column)[y];
    const size_t count = (*sizes)[y];
    return cell && count <= cell->size() && index < count && (*cell)[index] == &obj;
}

void GpuStaticRenderer::removePromotedFromGroup(CCArray* group, const std::unordered_set<CCObject*>& roots) {
    if (!group->data || !group->data->num) return;
    auto& data = *group->data;
    GroupBackup backup{group, {}};
    unsigned write = 0;
    for (unsigned i = 0; i < data.num; ++i) {
        auto* entry = data.arr[i];
        if (roots.contains(entry)) {

            backup.removed.push_back({i, Ref<CCObject>::adopt(entry)});
        } else data.arr[write++] = entry;
    }
    std::fill(data.arr + write, data.arr + data.num, nullptr);
    data.num = write;
    if (!backup.removed.empty()) backups_.push_back(std::move(backup));
}

bool GpuStaticRenderer::detachPromotedSections() {

    using Cell = std::vector<GameObject*>;
    struct Snapshot { size_t x, y; Cell order; };
    std::unordered_map<Cell*, Snapshot> survivors;

    std::unordered_set<CCObject*> roots;
    roots.reserve(members_.size());
    for (auto& member : members_)
        if (!member.live && !roots.insert(member.object.data()).second) return false;
    for (auto& member : members_) {
        auto* obj = member.object.data();
        if (!validSectionSlot(*obj)) return false;
        if (member.live) continue;
        const size_t x = obj->m_outerSectionIndex, y = obj->m_middleSectionIndex;
        auto* cell = (*layer_->m_sections[x])[y];
        auto [it, fresh] = survivors.try_emplace(cell, x, y, Cell{});
        if (!fresh) {
            if (it->second.x != x || it->second.y != y) return false;
            continue;
        }
        const int count = (*layer_->m_sectionSizes[x])[y];
        for (int i = 0; i < count; ++i) {
            auto* entry = (*cell)[i];
            if (entry && (entry->m_outerSectionIndex != int(x) || entry->m_middleSectionIndex != int(y) ||
                          entry->m_someOtherIndex != i)) return false;
            if (!roots.contains(entry)) it->second.order.push_back(entry);
        }
    }
    detached_ = true;
    for (auto& member : members_) {
        auto* obj = member.object.data();
        if (!member.live && obj->m_isActivated) obj->deactivateObject(true);
        if (auto* glow = member.glow.data(); stripGlow_ && glow && blocked_.contains(glow) &&
            glow->getBatchNode() && glow->getParent() == glow->getBatchNode())
            glow->removeFromParentAndCleanup(false);
        if (member.live) {

            for (auto* sprite : {static_cast<Sprite*>(obj), member.detail.data()})
                if (sprite && sprite->getBatchNode() && sprite->getParent() == sprite->getBatchNode())
                    sprite->removeFromParentAndCleanup(false);
            continue;
        }

        if (!validSectionSlot(*obj)) return false;
        const auto x = obj->m_outerSectionIndex, y = obj->m_middleSectionIndex;
        const int before = (*layer_->m_sectionSizes[x])[y];
        layer_->removeObjectFromSection(obj);
        member.removed = obj->m_outerSectionIndex < 0;
        if ((*layer_->m_sectionSizes[x])[y] != before - 1) return false;
        obj->m_outerSectionIndex = -1;
        member.removed = true;
    }
    for (auto& [cell, snapshot] : survivors) {
        const auto& [x, y, order] = snapshot;
        if ((*layer_->m_sections[x])[y] != cell || size_t((*layer_->m_sectionSizes[x])[y]) != order.size() ||
            order.size() > cell->size()) return false;
        for (size_t i = 0; i < order.size(); ++i) {
            (*cell)[i] = order[i];
            if (order[i]) order[i]->m_someOtherIndex = int(i);
        }
    }

    for (const auto& [batch, plan] : batches_) {
        auto* list = batch->getDescendants();
        if (!list || !list->data || list->data->num > list->data->max ||
            (list->data->num && !list->data->arr)) return false;
        for (unsigned i = 0; i < list->data->num; ++i) {
            auto* node = typeinfo_cast<Sprite*>(list->data->arr[i]);
            if (!node || blocked_.contains(node)) return false;
        }
    }
    for (auto& member : members_) {
        auto* obj = member.object.data();
        if (obj->m_colorSprite != member.detail.data() ||
            (!obj->m_hasNoGlow && obj->m_glowSprite != member.glow.data()) ||
            obj->getParent() || (obj->getBatchNode() && !obj->getDontDraw()) ||
            (obj->m_colorSprite && obj->m_colorSprite->getBatchNode()) ||
            (!member.live && !obj->m_hasNoGlow && obj->m_glowSprite && obj->m_glowSprite->getBatchNode())) return false;
        for (const auto& child : member.children)
            if (child->getBatchNode() || !child->getParent()) return false;
    }
    std::unordered_set<CCArray*> seen;
    for (auto* groups : {&layer_->m_groups, &layer_->m_staticGroups, &layer_->m_optimizedGroups})
        for (auto* group : *groups)
            if (group && seen.insert(group).second) removePromotedFromGroup(group, roots);
    return true;
}

void GpuStaticRenderer::restoreObjects() {
    if (!std::exchange(detached_, false)) return;
    active_ = false;
    for (auto& backup : backups_) {

        auto* group = backup.array.data();
        if (!group || !group->data || !group->data->arr) continue;
        unsigned read = group->data->num;
        for (auto& item : backup.removed) group->addObject(item.object.data());
        auto** arr = group->data->arr;

        auto it = backup.removed.rbegin();
        for (unsigned write = group->data->num; write && it != backup.removed.rend(); --write) {
            if (read && write - 1 > it->at) arr[write - 1] = arr[--read];
            else {
                arr[write - 1] = it->object.data();
                ++it;
            }
        }
    }
    for (auto& member : members_) {
        if (member.live) {

            auto* obj = member.object.data();
            if (obj->m_isActivated && !obj->getParent()) {
                obj->deactivateObject(true);
                obj->activateObject();
            }
            continue;
        }
        if (!member.removed) continue;
        auto* obj = member.object.data();
        const auto& combo = combos_[member.combo];
        if (!combo.anchors.empty()) {
            double x = member.x, y = member.y;
            int disabled = 0;
            bool temp = false, off = false;
            for (auto id : combo.anchors) {
                const auto& a = anchors_[id];
                x += a.object->m_positionX - a.x;
                y += a.object->m_positionY - a.y;
                disabled += a.object->m_enabledGroupsCounter;
                temp |= a.object->m_isGroupDisabledTemp;
                off |= a.object->m_isGroupDisabled;
            }
            if (std::isfinite(x) && std::isfinite(y)) obj->setPosition({float(x), float(y)});
            obj->m_enabledGroupsCounter = disabled;
            obj->m_isGroupDisabled = off;
            obj->m_isGroupDisabledTemp = temp;
        }
        if (obj->m_outerSectionIndex < 0) layer_->addToSection(obj);
    }
    layer_->m_resetActiveObjects = true;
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

void stripPotatoNativeDecorations(PlayLayer& layer) {
    if (!layer.m_objects || !layer.m_objects->count()) return;
    const std::array groups{&layer.m_groups, &layer.m_staticGroups, &layer.m_optimizedGroups};
    std::unordered_set<GameObject*> anchors;
    for (const auto* groupList : groups) {
        for (const auto* group : *groupList) {
            if (!group || !group->data) continue;
            for (unsigned i = 0; i < std::min(2u, group->data->num); ++i) {
                anchors.insert(static_cast<GameObject*>(group->data->arr[i]));
            }
        }
    }
    std::unordered_set<int> linkedGroups;
    for (const auto& [key, route] : layer.m_targetGroups) linkedGroups.insert(key % 1'000'000);

    const PotatoDecorationFilter filter;
    PromotedObjects stripped(1, 0, layer.m_objects->count() / 16);
    for (auto* object : CCArrayExt<GameObject*>(layer.m_objects)) {
        if (!object || !canStripPotatoDecoration(*object) || anchors.contains(object)) continue;
        bool additive = false;
        if (auto* base = object->m_baseColor; base && layer.m_effectManager) {
            const int cid = base->m_colorID ? base->m_colorID : base->m_defaultColorID;
            if (auto* ca = cid > 0 ? layer.m_effectManager->getColorAction(cid) : nullptr) additive = ca->m_blending;
        }
        if (!filter.isOverlay(*object, additive)) continue;
        if (object->m_groupCount && (!object->m_groups || object->m_groupCount > object->m_groups->size() ||
            std::ranges::any_of(std::span(*object->m_groups).first(object->m_groupCount),
                [&](int group) { return linkedGroups.contains(group); }))) continue;
        stripped.insert(object);
    }
    detachPromotedSections(&layer, stripped);
    for (const auto* list : groups) {
        for (auto* group : *list) removePromotedFromGroup(group, stripped);
    }
    for (auto* object : stripped.objects) detachPotatoSprites(*object);
    log::info("Stripped overlays: {} (native rendering)", stripped.objects.size());
}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::moves(const GameObject* object) const {
    return movingGroups(inspectGroups(object));
}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::movingGroups(const ObjectGroups& info) const {
    constexpr uint16_t moverMembership = Moves | Follows | HasNativeMotion | HasRotation | ScalesRelatively |
        HasEditedAreaMove;
    constexpr uint32_t moverEffects = Scale | PivotScale | ReflectivePivotScale | Rotate | NativeMotion |
        Keyframe | AdvancedFollow | FollowY | DynamicRotate | NativeScale;
    return (info.membership & moverMembership) != 0 || (info.effects & moverEffects) != 0;
}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::stationaryText(GameObject* obj, const ObjectGroups& groups) const {
    return !groups.membership && !groups.effects && !obj->m_skipVisibilityCulling &&
        !obj->m_isUIObject && !obj->m_addToNodeContainer && !obj->m_isActivated &&
        (obj->m_ignoreEnter || obj->m_isDontEnter || !ctx.graph.affectedEnterChannels.contains(obj->m_enterChannel)) &&
        !ctx.cls.motionTargets.contains(obj) &&
        !ctx.graph.linkedAreaTargets.contains(obj) && !ctx.graph.nativeLinkedAreaTargets.contains(obj);
}

template <bool Observe>
void GpuStaticRenderer::ClassificationPass<Observe>::prepareRetention() {

    std::erase_if(renderer.emitterStacks_, [&](const auto& stack) {
        if (!std::ranges::any_of(stack, [this](const GameObject* o) { return moves(o); })) return false;
        const auto* first = stack.front();
        if (first->m_groupCount != 1 || !first->m_groups) return true;
        const auto group = first->m_groups->front();
        const auto index = static_cast<uint16_t>(group);
        if ((groupMembership[index] & ~MovesEased) != Moves || groupEffects[index]) return true;
        return std::ranges::any_of(stack, [&](const GameObject* o) {
            return o->m_groupCount != 1 || !o->m_groups || o->m_groups->front() != group;
        });
    });

    if (!renderer.fixRenderBugs_ || ctx.profileLoad) {
        InitCast<TextGameObject> asText;
        for (auto* obj : std::span(ctx.arr, ctx.count)) {
            auto* text = obj ? asText(obj) : nullptr;
            if (!text) continue;
            auto z = obj->m_zLayer == ZLayer::Default ? obj->m_defaultZLayer : obj->m_zLayer;
            if (z == ZLayer::Default) z = ZLayer::B1;
            const auto route = resolveColorRoute({obj, nullptr, renderer.initBlending_, ctx.graph.dynamicBlending, false});
            const size_t quads = std::max<size_t>(text->m_text.size(), text->getChildrenCount());
            const bool mobile = !stationaryText(obj, inspectGroups(obj)) || !route.validChannel || route.isDynBlend;
            CCSpriteBatchNode* last = nullptr;
            for (bool blend : {false, true}) {
                if (route.validChannel && !route.isDynBlend && blend != route.blending) continue;
                auto* batch = ctx.asBatch(ctx.layer->parentForZLayer(static_cast<int>(z), blend, obj->getParentMode(), 0));
                if (!batch || batch == last || std::ranges::find(ctx.textBatches, batch) == ctx.textBatches.end()) continue;
                last = batch;
                auto& usage = ctx.fontUsage[batch];
                usage.quads += quads;
                if (mobile) usage.mobile += quads;
            }
        }
        std::erase_if(ctx.fontUsage, [](const auto& item) { return item.second.quads <= kIndexedQuadLimit; });
        if (!renderer.keepNativeDecorations_ && !renderer.fixRenderBugs_) {
            for (auto& [batch, usage] : ctx.fontUsage) {
                if (usage.mobile > kIndexedQuadLimit) continue;
                usage.guard = renderer.fontGuards_.size();
                renderer.fontGuards_.emplace_back().budget = usage.quads - kIndexedQuadLimit;
            }
        }
    }
}

template <bool Observe>
void GpuStaticRenderer::ClassificationPass<Observe>::prepareFont() {

    const bool retainsFontRoot = !renderer.fixRenderBugs_ &&
        (ctx.fontAtlasMayOverflow(targetBatch) || ctx.fontAtlasMayOverflow(normalBatch) || ctx.fontAtlasMayOverflow(blendBatch));

    guard = nullptr;
    if (retainsFontRoot && !renderer.keepNativeDecorations_ && ctx.fontAtlasMayOverflow(targetBatch) && !keepNativeObject &&
        !isDynBlend &&
        !pendingBounds && !pendingHeldFrame && stationaryText(obj, groups) &&
        typeinfo_cast<TextGameObject*>(obj)) {
        const size_t index = ctx.fontUsage.at(targetBatch).guard;
        if (index != SIZE_MAX) guard = &renderer.fontGuards_[index];
    }
    retainsFontAttachment = retainsFontRoot && !renderer.keepNativeDecorations_ && !guard;
    if (retainsFontAttachment) ctx.cls.nativeOverflowText.insert(obj);
}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::needsDetachment() const {
    if (sharedComboOnly) return true;
    if (!rotatingDecoration && !syncedDecoration) return false;
    const bool geometricEnter = usesEnterAffine && (replaysClassicGeometry || ctx.graph.enterGeometry[enterChannel]);
    return geometricEnter || (rotatingDecoration ? rotates || areaRotate : usesArea || splitDetailBatch);
}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::requiresNativeOrder() const {
    if (renderer.skipGuards_ || !renderer.shaderLevel_ || ctx.cls.wrapMotionGroups.empty() || !hasGroup(Moves))
        return false;

    return std::ranges::any_of(std::span(groups.key.ids).first(groups.key.count), [&](int group) {
        return ctx.cls.wrapMotionGroups.contains(group);
    });
}

template <bool Observe>
void GpuStaticRenderer::ClassificationPass<Observe>::retain() {
    const auto& key = groups.key;

    const auto inEmitterColumn = [this](std::span<const double> positions, double x) {
        const double start = std::floor(x / ctx.sectionWidth) * ctx.sectionWidth;
        const auto it = std::ranges::lower_bound(positions, start);
        return it != positions.end() && *it < start + ctx.sectionWidth;
    };
    const bool retainsNativeOrder = !obj->m_isUIObject && !keepNativeObject && !renderer.keepNativeDecorations_ &&
        !pendingBounds && !pendingHeldFrame && requiresNativeOrder() &&
        inEmitterColumn(ctx.cls.particleColumns, obj->m_positionX);
    if (retainsNativeOrder) ctx.cls.nativeOrderMotion.insert(obj);
    if constexpr (Observe) {
        auto& r = audit->row();
        auto retain = [&](bool test, uint64_t bit) { if (test) r.retained |= bit; };
        retain(renderer.keepNativeDecorations_ && !pendingBounds && !pendingHeldFrame, keep("diff keeps native"));
        retain(gameplay, keep("gameplay collision"));
        retain(sampleAreaAffine && retainedScaleMoveAffine, keep("sample Area Scale+Move affine"));
        retain(sampleAreaAffine && !retainedScaleMoveAffine, keep("sample Area Rotate+Move affine"));
        retain(individualMovePosition && movingObliqueLeaf, keep("individual oblique affine"));
        retain(individualMovePosition && !movingObliqueLeaf, keep("individual moving glow position"));
        retain(representative, keep("group representative"));
        retain(obj->m_linkVisibleIndex > 0, keep("Link Visible"));
        retain(newCombo && key.count > 0 && renderer.comboCpu_[comboIndex].rep == obj, keep("new group combination"));
        retain(retainsFontAttachment, keep("font index overflow"));
        retain(retainsNativeOrder, keep("wrap in emitter column"));
    }
    if (keepNativeObject || retainsFontAttachment || retainsNativeOrder) {

        if constexpr (Observe) audit->row().replay(true);
        ctx.cls.nativeObjectsWithReplayedVisuals.push_back(obj);
        if (renderer.comboCpu_[comboIndex].anchorPose == AnchorPose::Affine) ctx.cls.sampledAffineObjects.insert(obj);
        ctx.countReplayObject(*obj);
        ctx.stats.replayedGameplay += gameplay;
        ctx.stats.replayedAnchors += !gameplay;
    } else if (pendingBounds) {
        if constexpr (Observe) audit->row().skip("pending bounds", family("Bounds"));
        ctx.cls.entries.back().pendingBoundsObject = obj;
        if (analyzeSectionOrder && obj->m_outerSectionIndex >= 0) latePromotions.push_back(obj);
        ++ctx.stats.pendingBoundsCount;
    } else if (pendingHeldFrame) {
        if (analyzeSectionOrder && obj->m_outerSectionIndex >= 0) latePromotions.push_back(obj);
        if constexpr (Observe) audit->row().block("pending held frame", family("Animation") | family("HeldFrame"));
        if (!registerLiveAtlasObject(obj, LiveDecoration::Animation))
            registerLiveFallback(obj, LiveDecoration::Animation);
    } else {
        if constexpr (Observe) audit->row().replay(renderer.keepNativeDecorations_);
        if (analyzeSectionOrder && obj->m_outerSectionIndex >= 0) {
            sectionOrderCandidates.push_back({obj, comboIndex, i, movingGroups(objectRoute->groups)});
        } else {
            ctx.cls.promoted->insert(obj);
        }
        if (guard) guard->roots.push_back({obj->getObjectTextureRect(), obj, obj->getChildrenCount()});
        ctx.countReplayObject(*obj);
        ctx.stats.promotedInstantMoveArea += areaWithInstantMove;
        ctx.stats.promotedBasicEnterAreaGeometry += usesArea && areaGeometry && replaysBasicEnter;
        ctx.stats.promotedEditedAreaMove += usesArea && hasGroup(HasEditedAreaMove);
        ctx.stats.promotedRoutedTint += areaTint && routedDirectTarget;
        ctx.stats.promotedStackedEnterScaleFade += usesEnter && stackedEnterScaleFade;
        ctx.stats.replayedRootVertexMods += rootVertexMod;
    }
}

namespace {

std::unordered_set<int> emitterOrderFollowers(const InitContext& ctx, std::span<const uint8_t> blending,
                                               std::vector<std::pair<double, double>>& travel) {
    const auto& graph = ctx.graph;
    if (graph.groupFollowGroups.empty() || graph.toggleGroups.empty()) return {};
    std::vector<int> stacks;
    for (const auto& [group, particles] : graph.particleGroupMembers) {
        if (particles.size() < 2 || !graph.groupFollowGroups.contains(group) || !graph.toggleGroups.contains(group)) continue;

        const auto overlap = [&](const GameObject* a, const GameObject* b) {
            if (a->m_positionX != b->m_positionX || a->m_positionY != b->m_positionY ||
                SpriteClassification::depth(*a) != SpriteClassification::depth(*b)) return false;
            const size_t ca = a->m_activeMainColorID, cb = b->m_activeMainColorID;
            return ca != cb && ca < blending.size() && cb < blending.size() &&
                (blending[ca] != blending[cb] || graph.dynamicBlending[ca] || graph.dynamicBlending[cb]);
        };
        if (std::ranges::adjacent_find(particles, overlap) != particles.end()) stacks.push_back(group);
    }
    if (stacks.empty()) return {};

    std::unordered_map<int, const EffectGameObject*> follows;
    std::unordered_set<int> playerLocks;
    struct Toggles {
        double firstOff = std::numeric_limits<double>::infinity();
        double lastOn = -std::numeric_limits<double>::infinity();
    };
    std::unordered_map<int, Toggles> toggles;
    constexpr int kFollow = 1347, kMove = 901, kToggle = 1049;
    InitCast<EffectGameObject> asEffect;
    for (auto* obj : std::span(ctx.arr, ctx.count)) {
        if (!obj) continue;
        const auto id = obj->m_objectID;
        if (id != kFollow && id != kMove && id != kToggle) continue;
        const auto* trigger = asEffect(obj);
        if (!trigger || trigger->m_targetGroupID <= 0 || !std::in_range<int16_t>(trigger->m_targetGroupID)) continue;
        const int group = trigger->m_targetGroupID;
        const bool direct = !trigger->m_isSpawnTriggered && !trigger->m_isTouchTriggered;
        if (id == kFollow) {
            const bool unit = direct && trigger->m_followXMod == 1.f && trigger->m_followYMod == 1.f;
            const auto [it, first] = follows.try_emplace(group, unit ? trigger : nullptr);
            if (!first) it->second = nullptr;
        } else if (direct && id == kMove && trigger->m_lockToPlayerX) {
            playerLocks.insert(group);
        } else if (direct && id == kToggle && graph.particleGroupMembers.contains(group)) {
            auto& times = toggles[group];
            if (trigger->m_activateGroup) times.lastOn = std::max(times.lastOn, obj->m_positionX);
            else times.firstOff = std::min(times.firstOff, obj->m_positionX);
        }
    }

    std::unordered_set<int> groups;
    for (int id : stacks) {
        const auto found = follows.find(id);
        const auto times = toggles.find(id);
        if (found == follows.end() || times == toggles.end()) continue;
        const auto* stack = found->second;
        if (!stack || stack->m_duration <= 0.f || !playerLocks.contains(stack->m_centerGroupID) ||
            times->second.firstOff > stack->m_positionX || times->second.lastOn <= stack->m_positionX) continue;
        travel.emplace_back(stack->m_positionX, times->second.lastOn);
        for (const auto& [group, other] : follows) {
            if (!other || other->m_positionX > stack->m_positionX) continue;

            const bool shared = other->m_centerGroupID == stack->m_centerGroupID &&
                other->m_duration >= stack->m_duration;
            const bool continuous = other->m_duration < 0.f && playerLocks.contains(other->m_centerGroupID);
            if (shared || continuous) groups.insert(group);
        }
    }
    return groups;
}

}

template <bool Observe>
void GpuStaticRenderer::ClassificationPass<Observe>::finishRetention() {
    if (!sectionOrderCandidates.empty() || !latePromotions.empty() || !delayedLayouts.empty() ||
        !hiddenSectionOrderCandidates.empty()) {

        InitObjectSet candidates(ctx.firstObjectId, ctx.lastObjectId,
            sectionOrderCandidates.size() + hiddenSectionOrderCandidates.size());
        bool levelHasMovers = false;
        for (const auto& candidate : sectionOrderCandidates) {
            candidates.insert(candidate.object);
            levelHasMovers |= candidate.moving;
        }
        for (auto* object : hiddenSectionOrderCandidates) {
            candidates.insert(object);
            levelHasMovers |= moves(object);
        }

        struct ColorUse {
            bool main = false, pulseFlag = false, hsv = false, absoluteSaturation = false, absoluteBrightness = false;
            int mode = 0, lighterKey = 0;
            short pulseCount = 0, opacityCount = 0;
            std::array<short, 10> pulses{}, opacities{};
            float hue = 0, saturation = 0, brightness = 0;
            bool operator==(const ColorUse&) const = default;
        };
        const auto colorUse = [](const GameObject* object, bool main) {
            constexpr int kLighterColorId = 1012;
            ColorUse use;
            use.main = main;
            use.mode = main ? object->m_activeMainColorID : object->m_activeDetailColorID;
            if (!main && use.mode == kLighterColorId) {

                use.lighterKey = object->m_mainColorKeyIndex;
            } else if (object->m_colorGroupCount > 0 && object->m_colorGroups) {
                use.pulseCount = std::min<short>(object->m_colorGroupCount, 10);
                std::copy_n(object->m_colorGroups->begin(), use.pulseCount, use.pulses.begin());
                use.pulseFlag = main && !object->m_customSpriteColor;
            }
            const auto* color = main ? object->m_baseColor : object->m_detailColor;
            if ((main ? object->m_baseUsesHSV : object->m_detailUsesHSV) && color) {
                use.hsv = true;
                use.hue = color->m_hsv.h;
                use.saturation = color->m_hsv.s;
                use.brightness = color->m_hsv.v;
                use.absoluteSaturation = color->m_hsv.absoluteSaturation;
                use.absoluteBrightness = color->m_hsv.absoluteBrightness;
            }
            if (object->m_opacityGroupCount > 0 && object->m_opacityGroups) {
                use.opacityCount = std::min<short>(object->m_opacityGroupCount, 10);
                std::copy_n(object->m_opacityGroups->begin(), use.opacityCount, use.opacities.begin());
            }
            return use;
        };

        const auto& sections = ctx.layer->m_sections;
        std::vector<std::vector<uint8_t>> sensitive(sections.size());
        std::array<bool, kMaxInitWorkers> nativeMovers{};
        const auto workers = initWorkerCount(ctx.count, 32768);
        runInitWorkers(workers, [&](size_t worker) {
            struct FirstUse {
                const GameObject* object;
                bool main;
            };
            std::vector<FirstUse> keys(4096);
            std::vector<int> touched;
            std::unordered_map<int, FirstUse> overflow;
            bool mover = levelHasMovers;
            const auto conflicts = [&](int key, const GameObject* object, bool main) {
                if (key <= 0) return false;
                FirstUse* first;
                if (static_cast<size_t>(key) < keys.size()) {
                    first = &keys[key];
                    if (!first->object) touched.push_back(key);
                } else {
                    first = &overflow[key];
                }
                if (!first->object) {
                    *first = {object, main};
                    return false;
                }
                return colorUse(first->object, first->main) != colorUse(object, main);
            };
            for (size_t x = worker; x < sections.size(); x += workers) {
                const auto* column = sections[x];
                if (!column) continue;
                const auto& sizes = *ctx.layer->m_sectionSizes[x];
                for (size_t y = 0; y < column->size(); ++y) {
                    auto* section = (*column)[y];
                    if (!section || sizes[y] < 2) continue;
                    for (int key : touched) keys[key].object = nullptr;
                    touched.clear();
                    overflow.clear();

                    for (auto* object : std::span(section->data(), static_cast<size_t>(sizes[y]))) {
                        if (!object || candidates.contains(object)) continue;
                        if (!mover) mover = moves(object);
                        if (conflicts(object->m_mainColorKeyIndex, object, true) ||
                            (object->m_colorSprite && conflicts(object->m_detailColorKeyIndex, object, false))) {
                            if (sensitive[x].empty()) sensitive[x].resize(column->size());
                            sensitive[x][y] = 1;
                            break;
                        }
                    }
                }
            }
            nativeMovers[worker] = mover;
        });

        levelHasMovers = std::ranges::any_of(nativeMovers, [](bool value) { return value; });
        const auto inSensitiveCell = [&](const GameObject* object) {
            const size_t x = object->m_outerSectionIndex, y = object->m_middleSectionIndex;
            return levelHasMovers && x < sensitive.size() && y < sensitive[x].size() && sensitive[x][y];
        };

        std::erase_if(delayedLayouts, [&](const DelayedLayout& candidate) {
            if (!inSensitiveCell(ctx.arr[candidate.index])) return false;
            obj = ctx.arr[candidate.index];
            if constexpr (Observe) audit->begin(candidate.index);
            layoutFallback = candidate.fallback;
            useLiveLayout("native section order");
            return true;
        });

        for (const auto* object : latePromotions) {
            if (inSensitiveCell(object) && !moves(object)) renderer.sectionOrderResidents_.insert(object);
        }
        for (auto* object : hiddenSectionOrderCandidates) {
            if (!inSensitiveCell(object)) ctx.cls.hiddenDetached->insert(object);
        }
        const auto canPark = [](const GameObject* object) {
            constexpr int kCollisionBlockObjectId = 1816;
            return object->m_objectType == GameObjectType::Decoration && object->m_objectID != kCollisionBlockObjectId;
        };

        std::vector<uint8_t> followCombos;
        const auto keepFollower = [&](const SectionOrderCandidate& candidate) {
            if (followCombos.empty() || !followCombos[candidate.combo]) return false;
            auto* object = candidate.object;
            return canPark(object) && !object->m_isUIObject &&
                (object->m_classType == GameObjectClassType::Game || object->m_classType == GameObjectClassType::Enhanced) &&
                !ctx.cls.detachedMotionObjects.contains(object);
        };
        const auto followers = emitterOrderFollowers(ctx, renderer.initBlending_, renderer.emitterTravel_);
        if (!followers.empty()) {
            followCombos.resize(renderer.comboCpu_.size());
            for (const int group : followers) {
                const auto it = renderer.groupToCombos_.find(static_cast<int16_t>(group));
                if (it == renderer.groupToCombos_.end()) continue;
                for (const auto combo : it->second) followCombos[combo] = 1;
            }

            constexpr size_t kMaxOrderFollowers = 2048;
            size_t count = 0;
            for (const auto& candidate : sectionOrderCandidates) {
                if (candidate.moving && keepFollower(candidate) && ++count > kMaxOrderFollowers) {
                    followCombos.clear();
                    break;
                }
            }
        }
        for (size_t i = 0; i < sectionOrderCandidates.size(); ++i) {
            const auto& candidate = sectionOrderCandidates[i];
            auto* object = candidate.object;
            const bool retainOrder = candidate.moving ? keepFollower(candidate) : inSensitiveCell(object);
            if (!retainOrder) {
                ctx.cls.promoted->insert(object);
                continue;
            }

            if (canPark(object)) renderer.sectionOrderParked_.push_back(object);
            if (candidate.moving) renderer.orderFollowers_.push_back(object);
            ctx.cls.detachedMotionObjects.erase(object);
            ctx.cls.nativeObjectsWithReplayedVisuals.push_back(object);
            if (renderer.comboCpu_[candidate.combo].anchorPose == AnchorPose::Affine) ctx.cls.sampledAffineObjects.insert(object);
            ++renderer.sectionOrderRetained_;
            if constexpr (Observe) {
                audit->begin(candidate.row);
                audit->row().retained |= keep("section order");
                audit->row().replay(true);
            }
        }
    }

    if (renderer.potatoMode_) {
        const std::unordered_set<GameObject*> keptReplay(ctx.cls.nativeObjectsWithReplayedVisuals.begin(),
                                                        ctx.cls.nativeObjectsWithReplayedVisuals.end());
        std::unordered_set<const CCNode*> approximateRoots;
        std::unordered_map<GroupComboKey, uint32_t, GroupComboKeyHash> bakedCombos;
        std::map<LiveDecoration, size_t> bakedCategories;
        for (auto* obj : ctx.cls.potatoFallbackCandidates) {
            if (ctx.cls.promoted->contains(obj) || keptReplay.contains(obj)) continue;
            const auto key = inspectGroups(obj).key;
            if (obj->m_groupCount > key.ids.size()) continue;
            auto z = obj->m_zLayer == ZLayer::Default ? obj->m_defaultZLayer : obj->m_zLayer;
            if (z == ZLayer::Default) z = ZLayer::B1;
            const auto zOrder = obj->m_zOrder ? obj->m_zOrder : obj->m_defaultZOrder;
            const auto drawOrder = static_cast<uint32_t>(obj->m_uniqueID);
            const auto resolveChannel = [](const GJSpriteColor* color) {
                if (!color) return 0;
                const auto id = color->m_colorID ? color->m_colorID : color->m_defaultColorID;
                return id >= 0 && id < static_cast<int>(kColorChannelCount) ? id : 0;
            };
            const auto colorID = resolveChannel(obj->m_baseColor);
            const auto detailID = resolveChannel(obj->m_detailColor);
            const auto parentXf = readBuildTransform(obj, false);
            const auto stockBounds = obj->getObjectTextureRect();
            const auto first = ctx.cls.entries.size();
            uint32_t sub = 0;
            bool supported = true;
            const auto emit = [&](auto&& self, CCSprite* sprite, const CCAffineTransform& xf, int channel,
                                  const GJSpriteColor* color, int zLayer, unsigned depth) -> void {
                if (!supported || depth > 16) { supported = false; return; }
                const auto emitChildren = [&](bool behind) {
                    if (!sprite->getChildren()) return;
                    for (auto* child : CCArrayExt<CCNode*>(sprite->getChildren())) {
                        if (child == obj->m_colorSprite || child == obj->m_glowSprite || !child->isVisible() ||
                            (child->getZOrder() < 0) != behind) continue;
                        auto* leaf = typeinfo_cast<CCSprite*>(child);
                        if (!leaf) { supported = false; continue; }
                        self(self, leaf, CCAffineTransformConcat(readBuildTransform(leaf, false), xf),
                             channel, color, zLayer, depth + 1);
                    }
                };
                emitChildren(true);
                if (!sprite->getDontDraw()) {
                    auto* texture = sprite->getTexture();
                    auto* batch = ctx.asBatch(ctx.layer->parentForZLayer(zLayer, renderer.initBlending_[channel], obj->getParentMode(), 0));
                    if ((!ctx.isLevelBatch(batch) || batch->getTexture() != texture) && sprite->getBatchNode())
                        batch = sprite->getBatchNode();
                    if (!texture || !ctx.isLevelBatch(batch) || batch->getTexture() != texture ||
                        !batch->getShaderProgram() || !batch->getTextureAtlas()) {
                        supported = false;
                        return;
                    }
                    auto& entry = ctx.cls.entries.emplace_back(batch, zOrder, drawOrder, sub++, obj->m_objectID,
                                                       static_cast<uint32_t>(ctx.cls.quadInputs.size()));
                    const auto offset = sprite->getOffsetPosition();
                    const auto size = sprite->getTextureRect().size;
                    ctx.cls.quadInputs.push_back({xf, offset.x, offset.y, offset.x + size.width, offset.y + size.height});
                    auto& sp = entry.sprite;
                    const auto& q = sprite->m_sQuad;
                    sp.uv[0] = q.bl.texCoords.u; sp.uv[1] = q.bl.texCoords.v;
                    sp.uv[2] = q.br.texCoords.u; sp.uv[3] = q.br.texCoords.v;
                    sp.uv[4] = q.tr.texCoords.u; sp.uv[5] = q.tr.texCoords.v;
                    sp.uv[6] = q.tl.texCoords.u; sp.uv[7] = q.tl.texCoords.v;
                    sp.startCenter[0] = static_cast<float>(obj->m_positionX);
                    sp.startCenter[1] = static_cast<float>(obj->m_positionY);
                    sp.liveCenter[0] = obj->m_positionX;
                    sp.liveCenter[1] = obj->m_positionY;
                    sp.stockUnrotatedSize[0] = stockBounds.origin.x;
                    sp.stockUnrotatedSize[1] = stockBounds.origin.y;
                    sp.stockTextureSize[0] = stockBounds.size.width;
                    sp.stockTextureSize[1] = stockBounds.size.height;
                    sp.flags = 1u | (obj->m_isObjectBlack ? 2048u : 0u);
                    sp.colorChannel = color && color->m_usesHSV ? resolveHsvSlot(channel, color->m_hsv) : channel;
                    sp.baseColorAndVariance = channel;
                    sp.baseOpacity = 1.0f;
                    sp.intrinsicOpacity = -(obj->m_opacityMod2 > 0.0f ? obj->m_opacityMod2 : 1.0f);
                }
                emitChildren(false);
            };
            const auto emitDetail = [&] {
                auto* detail = obj->m_colorSprite;
                if (!detail) return;
                const auto size = obj->getContentSize();
                const auto anchor = detail->getAnchorPointInPoints();
                const auto centered = CCAffineTransformMake(1.0f, 0.0f, 0.0f, 1.0f,
                    size.width * 0.5f - anchor.x, size.height * 0.5f - anchor.y);
                emit(emit, detail, CCAffineTransformConcat(centered, parentXf), detailID ? detailID : colorID,
                     obj->m_detailColor, static_cast<int>(z) + obj->m_colorZLayerRelated, 0);
            };
            if (!obj->m_colorZLayerRelated) emitDetail();
            emit(emit, obj, parentXf, colorID, obj->m_baseColor, static_cast<int>(z), 0);
            if (obj->m_colorZLayerRelated) emitDetail();
            if (!supported || ctx.cls.entries.size() == first) {
                ctx.cls.quadInputs.resize(ctx.cls.quadInputs.size() - (ctx.cls.entries.size() - first));
                ctx.cls.entries.erase(ctx.cls.entries.begin() + first, ctx.cls.entries.end());
                continue;
            }
            uint32_t combo = 0;
            if (key.count) {
                const auto [it, inserted] = bakedCombos.try_emplace(key, static_cast<uint32_t>(renderer.comboCpu_.size()));
                combo = it->second;
                if (inserted) {
                    auto& state = renderer.comboCpu_.emplace_back();
                    state.groups.assign(key.ids.begin(), key.ids.begin() + key.count);
                    for (const auto group : state.groups) renderer.groupToCombos_[group].push_back(combo);
                }
                ctx.cls.usedCombos.resize(renderer.comboCpu_.size());
                ctx.cls.usedCombos[combo] = 1;
            }
            for (size_t i = first; i < ctx.cls.entries.size(); ++i) ctx.cls.entries[i].sprite.comboIndex = combo;
            ctx.cls.promoted->insert(obj);
            ctx.cls.potatoBaked.push_back(obj);
            if (const auto motion = ctx.cls.motionTargets.find(obj); motion != ctx.cls.motionTargets.end()) {
                ctx.cls.detachedMotionArrays.insert(motion->second.array);
                ctx.cls.detachedMotionObjects.insert(obj);
            }
            if (const auto record = ctx.cls.potatoFallbackCategories.find(obj); record != ctx.cls.potatoFallbackCategories.end()) {
                --ctx.stats.liveDecorationCounts[static_cast<size_t>(record->second)];
                ++bakedCategories[record->second];
            }
            for (auto* root : {static_cast<CCSprite*>(obj), obj->m_colorSprite, obj->m_glowSprite}) {
                if (root) approximateRoots.insert(root);
            }
        }
        std::erase_if(ctx.cls.liveRoots, [&](const auto& root) { return approximateRoots.contains(root.node); });
        log::info("Potato approximate replay: {} decorations (animation={}, effect={}, layout={}, motion={}, audio={}, atlas={})",
            ctx.cls.potatoBaked.size(), bakedCategories[LiveDecoration::Animation], bakedCategories[LiveDecoration::Effect],
            bakedCategories[LiveDecoration::Layout], bakedCategories[LiveDecoration::MotionTarget],
            bakedCategories[LiveDecoration::AudioScale], bakedCategories[LiveDecoration::AtlasRoute]);
    }
}

template bool GpuStaticRenderer::ClassificationPass<false>::needsDetachment() const;
template bool GpuStaticRenderer::ClassificationPass<true>::needsDetachment() const;
template bool GpuStaticRenderer::ClassificationPass<false>::requiresNativeOrder() const;
template bool GpuStaticRenderer::ClassificationPass<true>::requiresNativeOrder() const;
template bool GpuStaticRenderer::ClassificationPass<false>::movingGroups(const ObjectGroups& info) const;
template bool GpuStaticRenderer::ClassificationPass<true>::movingGroups(const ObjectGroups& info) const;
template bool GpuStaticRenderer::ClassificationPass<false>::moves(const GameObject* object) const;
template bool GpuStaticRenderer::ClassificationPass<true>::moves(const GameObject* object) const;
template bool GpuStaticRenderer::ClassificationPass<false>::stationaryText(GameObject* obj, const ObjectGroups& groups) const;
template bool GpuStaticRenderer::ClassificationPass<true>::stationaryText(GameObject* obj, const ObjectGroups& groups) const;
template void GpuStaticRenderer::ClassificationPass<false>::prepareRetention();
template void GpuStaticRenderer::ClassificationPass<true>::prepareRetention();
template void GpuStaticRenderer::ClassificationPass<false>::prepareFont();
template void GpuStaticRenderer::ClassificationPass<true>::prepareFont();
template void GpuStaticRenderer::ClassificationPass<false>::retain();
template void GpuStaticRenderer::ClassificationPass<true>::retain();
template void GpuStaticRenderer::ClassificationPass<false>::finishRetention();
template void GpuStaticRenderer::ClassificationPass<true>::finishRetention();

}
#endif
