#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRendererInternal.hpp"
#include <Geode/Geode.hpp>
#include "TriggerGraph.hpp"
#include <Geode/binding/GJSpriteColor.hpp>
using namespace geode::prelude;
namespace gdopti::gpu {

static std::array<CCSpriteBatchNode*, 4> candidateSheets(PlayLayer& layer, ZLayer z, bool additive, bool glow) {
#define FEATHER_LAYER(name) case ZLayer::name: \
    if (glow) return {layer.m_glowLayer##name}; \
    if (additive) return {layer.m_gameBlendingLayer##name, layer.m_game2BlendingLayer##name, layer.m_pixelBlendingLayer##name, layer.m_fireBlendingLayer##name}; \
    return {layer.m_gameLayer##name, layer.m_game2Layer##name, layer.m_pixelLayer##name, layer.m_fireLayer##name}
    switch (z) {
        FEATHER_LAYER(T4);
        FEATHER_LAYER(T3);
        FEATHER_LAYER(T2);
        FEATHER_LAYER(T1);
        FEATHER_LAYER(B1);
        FEATHER_LAYER(B2);
        FEATHER_LAYER(B3);
        FEATHER_LAYER(B4);
        FEATHER_LAYER(B5);
        default: return {};
    }
#undef FEATHER_LAYER
}

static bool staticSprite(CCSprite& sprite) {
    const auto size = sprite.getTextureRect().size;
    return (sprite.getDontDraw() || (sprite.getTexture() && size.width > 0 && size.height > 0 &&
            std::isfinite(size.width) && std::isfinite(size.height))) && !sprite.getUseVertexMod() &&
           !(sprite.m_pActionManager && sprite.numberOfRunningActions() > 0);
}

bool GpuStaticRenderer::acceptsGeometry(GameObject& obj, Tree& tree, GeometryRejections* counts) const {
    tree.clear();
    using R = GeometryRejections;
    const auto reject = [counts](size_t R::* field) {
        if (counts) ++(counts->*field);
        return false;
    };

    if (obj.m_isHide) return reject(&R::hide);
    if (obj.m_isInvisible) return reject(&R::invisible);
    if (obj.m_usesAudioScale && !obj.m_hasNoAudioScale) return reject(&R::audio);
    if (obj.m_hasGroupParent || obj.m_hasGroupParentsString || obj.m_hasAreaParent) return reject(&R::parent);
    if (obj.m_hasFollower) return reject(&R::follower);
    if (obj.m_hasParticles || obj.m_particle) return reject(&R::particle);
    if (obj.m_objectType == GameObjectType::Hazard && obj.getHasRotateAction()) return reject(&R::animated);
    if (obj.m_hasAnimatedChild) return reject(&R::animated);
    if (obj.m_classType == GameObjectClassType::Enhanced) {

        auto& fixed = static_cast<EnhancedGameObject&>(obj);
        if (obj.m_usesAudioScale || fixed.m_animateOnTrigger || fixed.m_usesSpecialAnimation ||
            fixed.m_animationOffset || fixed.getHasRotateAction() ||
            (fixed.getHasSyncedAnimation() && (fixed.m_singleFrame <= 0 ||
             fixed.m_singleFrame > fixed.m_frames)))
            return reject(&R::animated);
    }
    if (obj.m_linkVisibleIndex > 0) return reject(&R::linkVis);

    const bool gameplay = obj.m_objectType != GameObjectType::Decoration;
    if (obj.m_objectID == 1816 || obj.m_isUIObject ||
        !std::isfinite(obj.m_positionX) || !std::isfinite(obj.m_positionY)) return reject(&R::other);
    if (!validSectionSlot(obj)) return reject(&R::section);
    auto* detail = obj.m_colorSprite;
    auto* glow = obj.m_hasNoGlow ? nullptr : obj.m_glowSprite;
    if (glow && stripGlow_ && !gameplay) {
        if (glow == &obj || glow == detail || (glow->getParent() && glow->getParent() != glow->getBatchNode()))
            return reject(&R::child);
        glow = nullptr;
    }
    if (!staticSprite(obj) || (detail && !staticSprite(*detail)) ||
        (glow && (!staticSprite(*glow) || (glow->m_pChildren &&
         (!glow->m_pChildren->data || glow->m_pChildren->data->num)))))
        return reject(&R::sprite);
    if (detail == &obj || glow == &obj || (detail && (detail == glow ||
        (detail->getParent() && detail->getParent() != &obj && detail->getParent() != detail->getBatchNode())))) return reject(&R::child);

    const bool hasDetailId = obj.m_detailColor && (obj.m_detailColor->m_colorID || obj.m_detailColor->m_defaultColorID);
    const bool specialMainChildren = (obj.m_isObjectBlack &&
        (obj.m_blackChildOpacityLocked || obj.m_blackChildOpacity != 1.f)) ||
        (!detail && (obj.m_isColorSpriteBlack || obj.m_isObjectBlack || hasDetailId));

    const auto collect = [&](auto& self, Sprite* node, bool onDetail, unsigned depth) -> bool {
        auto* children = node->m_pChildren;
        auto* data = children ? children->data : nullptr;
        if (children && (!data || data->num > data->max || (data->num && !data->arr))) return false;
        const bool addDetail = node == &obj && detail && detail->getParent() != &obj;
        if (depth >= 2 && ((data && data->num) || addDetail)) return false;
        std::vector<Sprite*> ordered;
        bool hasDetail = false;
        if (data && data->num) {
            if (data->num > slotCap_) return false;
            ordered.reserve(data->num + unsigned(addDetail));
            for (unsigned i = 0; i < data->num; ++i) {
                auto* entry = data->arr[i];
                auto* child = entry ? typeinfo_cast<Sprite*>(entry) : nullptr;
                if (!child || child == &obj || child == glow || child->getParent() != node ||
                    typeinfo_cast<GameObject*>(entry)) return false;
                if (child == detail) {
                    if (node != &obj || hasDetail) return false;
                    hasDetail = true;
                } else {
                    const int tag = child->getTag();
                    if ((tag != -1 && !(node == detail && tag == 1)) || !child->isVisible() ||
                        !staticSprite(*child) ||
                        node->isCascadeColorEnabled() || node->isCascadeOpacityEnabled() ||
                        child->isOpacityModifyRGB() != node->isOpacityModifyRGB()) return false;
                    if (node == &obj && ((!gameplay && specialMainChildren) ||
                        (detail && (child->m_nZOrder <= -100 || child->m_nZOrder >= 100))))
                        return false;
                    if (!gameplay && (node == &obj || node == detail)) {
                        const auto rgb = child->getColor(), parent = node->getColor();
                        if (rgb.r != parent.r || rgb.g != parent.g || rgb.b != parent.b ||
                            child->getOpacity() != node->getOpacity()) return false;
                    }
                }
                ordered.push_back(child);
            }
        }
        if (node == &obj && detail && !hasDetail && !addDetail) return false;
        if (ordered.size() > 1) {

            std::unordered_set<Sprite*> seen;
            for (auto* child : ordered) if (!seen.insert(child).second) return false;
            std::stable_sort(ordered.begin(), ordered.end(), [](Sprite* a, Sprite* b) {
                if (a->m_nZOrder != b->m_nZOrder) return a->m_nZOrder < b->m_nZOrder;
                return a->m_uOrderOfArrival < b->m_uOrderOfArrival;
            });
        }
        auto it = ordered.begin();
        const auto descend = [&](Sprite* child) {
            return self(self, child, onDetail || child == detail, depth + 1);
        };

        if (addDetail && !obj.m_colorZLayerRelated && !descend(detail)) return false;
        for (; it != ordered.end() && (*it)->m_nZOrder < 0; ++it)
            if (!descend(*it)) return false;
        if (tree.size() == slotCap_) return false;

        tree.push_back({node, onDetail, depth > (onDetail ? 2u : 1u)});
        for (; it != ordered.end(); ++it)
            if (!descend(*it)) return false;
        return !addDetail || !obj.m_colorZLayerRelated || descend(detail);
    };
    return collect(collect, &obj, false, 0) || reject(&R::child);
}

GpuStaticRenderer::Admission GpuStaticRenderer::queueParts(GameObject& obj, uint32_t combo, bool& live,
                                                           const setup::TriggerGraph& graph, const Tree& tree) {
    auto* detail = obj.m_colorSprite;
    auto* glow = obj.m_hasNoGlow ? nullptr : obj.m_glowSprite;

    auto* stripped = stripGlow_ && obj.m_objectType == GameObjectType::Decoration ? glow : nullptr;
    if (stripped && blocked_.contains(stripped)) return Admission::Geometry;
    if (live || stripped) glow = nullptr;

    const bool dynamicArrival = hasMirror_ || !graph.areaGroups.empty();
    if (glow && dynamicArrival) return Admission::Batch;

    if (!live && obj.m_objectID == 146 && !combos_[combo].anchors.empty()) return Admission::Geometry;
    size_t drawable = 0;
    bool drawMain = false, drawDetail = false;
    for (auto part : tree) {
        if (part.sprite->getDontDraw()) continue;
        ++drawable;
        (part.detail ? drawDetail : drawMain) = true;
    }
    if (!drawable || (glow && glow->getDontDraw())) return Admission::Geometry;
    if (drawable + unsigned(glow != nullptr) > slotCap_ - slots_) return Admission::Capacity;
    if (glow && blocked_.contains(glow)) return Admission::Geometry;
    for (auto part : tree) if (blocked_.contains(part.sprite)) return Admission::Geometry;

    if (detail && (obj.m_customSpriteColor || obj.m_colorSpriteLocked || (!detail->getParent() && obj.m_unk28c)))
        return Admission::Geometry;
    if (!live && glow && (obj.m_customGlowColor || obj.m_glowColorIsLBG || obj.m_cantColorGlow)) return Admission::Geometry;

    const auto channel = [&](GJSpriteColor* color) -> int {
        const int id = color ? (color->m_colorID ? color->m_colorID : color->m_defaultColorID) : 0;

        if (size_t(id) >= kColorChannelCount || id >= kShadedDetailChannel) return -1;
        const auto* effects = layer_->m_effectManager;
        if (id && id < 1010 && (!effects || size_t(id) >= effects->m_colorActionSpriteVector.size())) return -1;
        return id;
    };
    const int mainId = channel(obj.m_baseColor);
    const int detailId = detail && obj.m_detailColor ? channel(obj.m_detailColor) : mainId;
    if (mainId < 0 || detailId < 0) return Admission::Channel;
    const auto blends = [&](int id) { return replayChannelBlends(id, replayColorSprite(layer_->m_effectManager, id)); };
    const bool additive = blends(mainId);
    const bool detailBlend = blends(detailId);

    const bool dynamic = graph.dynamicBlending[mainId] || graph.dynamicBlending[detailId];
    if (dynamic && (detailId != mainId || glow || !drawMain)) return Admission::Channel;

    if (dynamic && hasMirror_ && (obj.m_objectID == 326 || obj.m_objectID == 1888 ||
        (obj.m_objectID == 1011 && obj.m_ignoreFade && (obj.m_isDontFade || obj.m_intrinsicDontFade))))
        live = true;
    if (dynamic && 2 * drawable > slotCap_ - slots_) return Admission::Capacity;
    const bool split = detail && additive != detailBlend;
    auto z = obj.m_zLayer == ZLayer::Default ? obj.m_defaultZLayer : obj.m_zLayer;
    if (z == ZLayer::Default) z = ZLayer::B1;
    const Order key{obj.m_zOrder ? obj.m_zOrder : obj.m_defaultZOrder, uint32_t(obj.m_uniqueID)};
    if (split) {

        if (obj.m_unk28c || detail->getParent() == &obj ||
            ((!detailBlend || dynamicArrival) && graph.depthCounts.at({int(z), key.first}) != 1)) return Admission::Batch;
        live = true;
        glow = nullptr;
    }

    const auto resolve = [&](Sprite& sprite, bool blend, bool lift, bool alternate = false) -> Batch* {
        auto sheets = candidateSheets(*layer_, z, blend, &sprite == glow);
        if (lift) {
            if (z == ZLayer::B1)
                sheets = {layer_->m_gameBlendingLayerB0, layer_->m_game2BlendingLayerB0,
                          layer_->m_pixelBlendingLayerB0, layer_->m_fireBlendingLayerB0};
            else if (z == ZLayer::T4)
                sheets = {layer_->m_gameBlendingLayerT5, layer_->m_game2BlendingLayerT5,
                          layer_->m_pixelBlendingLayerT5, layer_->m_fireBlendingLayerT5};
            else sheets = candidateSheets(*layer_, ZLayer(int(z) + 2), true, false);
        }
        Batch* batch = nullptr;
        for (auto* sheet : sheets) {
            if (!sheet || !batches_.contains(sheet) || !sheet->getTextureAtlas() ||
                sheet->getTexture() != sprite.getTexture() || !sheet->getShaderProgram()) continue;
            if (!alternate && sprite.getBatchNode() && sprite.getBatchNode() != sheet) continue;
            const auto func = sheet->getBlendFunc();
            if ((func.src != GL_ONE && func.src != GL_SRC_ALPHA) ||
                func.dst != (blend ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA)) continue;
            if (batch && batch != sheet) return nullptr;
            batch = sheet;
        }
        return batch;
    };
    Batch* batch = nullptr;
    Batch* alternate = nullptr;
    Batch* secondaryBatch = nullptr;
    for (auto [sprite, isDetail, fixed] : tree) {
        if (sprite->getDontDraw()) continue;
        const bool separate = split && isDetail;
        auto*& target = separate ? secondaryBatch : batch;
        const bool blend = separate ? detailBlend : additive;
        auto* found = resolve(*sprite, blend, split && blend && (isDetail == obj.m_colorZLayerRelated));
        if (!found || (target && found != target)) return Admission::Batch;
        target = found;
        if (dynamic) {
            auto* other = resolve(*sprite, !blend, false, true);
            if (!other || (alternate && alternate != other)) return Admission::Batch;
            alternate = other;
        }
    }
    const auto validTop = [](Sprite* sprite, Batch* target) {
        return !sprite || ((!sprite->getParent() || sprite->getParent() == target) &&
            (!sprite->getBatchNode() || sprite->getBatchNode() == target));
    };
    auto* light = glow ? resolve(*glow, true, false) : nullptr;
    if ((glow && !light) || !validTop(glow, light) || !validTop(&obj, batch ? batch : obj.getBatchNode()) ||
        (split ? !validTop(detail, secondaryBatch) : detail && detail->getParent() && detail->getParent() != &obj))
        return Admission::Batch;

    GroupComboKey groups;
    if (obj.m_colorGroupCount) {
        groups.count = uint8_t(obj.m_colorGroupCount);
        std::copy_n(obj.m_colorGroups->begin(), groups.count, groups.ids.begin());
    }
    const auto slotFor = [&](int id, bool blend, bool main, const GJSpriteColor* color, bool active) {
        Channel channel{id, blend, groups.count && main, groups, {}};
        if (color && (active || color->m_usesHSV)) {
            const auto& h = color->m_hsv;
            channel.hsv = {h.h, h.s, h.v, h.absoluteSaturation, h.absoluteBrightness};
        }
        auto [it, fresh] = channelIndex_.try_emplace(channel, uint32_t(channels_.size()));
        if (fresh) channels_.push_back(channel);
        return it->second;
    };

    const auto main = (drawMain || glow) ? slotFor(mainId, additive, !obj.m_customSpriteColor,
                                                obj.m_baseColor, obj.m_baseUsesHSV) : 0u;
    const bool enter = graph.usesEnter(obj, 0), exit = graph.usesEnter(obj, 1);
    const auto secondary = drawDetail ? slotFor(detailId, detailBlend, false, obj.m_detailColor, obj.m_detailUsesHSV) : main;
    auto add = [&](Batch* target, TreePart part) {
        auto [sprite, isDetail, fixed] = part;
        blocked_.insert(sprite);
        if (sprite->getDontDraw()) return;
        auto& plan = batches_.at(target);
        const Order order = sprite == glow ? Order{-1000, key.second} : key;
        const bool separate = isDetail && split;
        uint32_t index = combo;
        if (live) {
            index = uint32_t(liveParts_.size());
            liveParts_.push_back({&obj, sprite, separate ? detail : &obj});
        }
        plan.parts.push_back({sprite, &obj, order, isDetail ? secondary : main, index, enter, exit,
                              isDetail, fixed, live, dynamic, additive});
        if (alternate) {
            auto copy = plan.parts.back();
            copy.additive = !additive;
            batches_.at(alternate).parts.push_back(copy);
            ++slots_;
        }
        ++slots_;
    };
    for (auto part : tree) add(split && part.detail ? secondaryBatch : batch, part);
    if (glow) add(light, {glow, false, false});
    if (stripped) blocked_.insert(stripped);
    return Admission::Promoted;
}

}
#else
#include "SpriteClassifierInternal.hpp"

namespace gdopti::gpu {

#ifdef GEODE_IS_WINDOWS
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(GameObject, m_particle) == 0x308);
static_assert(offsetof(GameObject, m_hasFollower) == 0x268);
#pragma clang diagnostic pop
#endif

using namespace setup;
using namespace classifier;
using namespace setup::group_flags;
using census::family;
using census::gate;
using census::keep;
using census::condition;

namespace classifier {

bool seedsSyncedCombo(int objectId) {
    switch (objectId) {
        case 920:
        case 921:
        case 923:
        case 924:
        case 1050:
        case 1051:
        case 1052:
        case 1053:
        case 1054:
        case 1518:
        case 1592:
        case 1849:
        case 1853:
        case 1856:
        case 1857:
        case 1858:
        case 3000:
        case 3001:
        case 3002:
            return true;
        default:
            return false;
    }
}

bool taggedCycle(int id) {
    return (id >= 1050 && id <= 1052) || (id >= 3000 && id <= 3002);
}

std::optional<uint32_t> appendSyncedFrames(const EnhancedGameObject& object, CCSprite& source, int part,
                                          std::vector<SyncedAtlasFrame>& frames) {
    const bool detail = part == 1;
    const bool drops = object.m_objectID == 1858;
    auto* game = GameManager::sharedState();
    auto* dictionary = detail ? game->m_detailFramesForAnimation : game->m_mainFramesForAnimation;
    auto* names = dictionary ? typeinfo_cast<CCArray*>(dictionary->objectForKey(object.m_objectID)) : nullptr;
    const bool tagged = taggedCycle(object.m_objectID);
    if (drops) {
        if (object.m_frames != 8 || detail) return std::nullopt;
    } else if (!names || (tagged ? object.m_frames != 10 : names->count() != object.m_frames)) return std::nullopt;
    const auto first = static_cast<uint32_t>(frames.size());

    constexpr int firstCycle[] = {1, 2, 3, -3, -2, 6, 7, 8, -8, -7};
    constexpr int otherCycle[] = {1, 2, 3, 4, 5, 6, -5, -4, -3, -2};
    for (int i = 0; i < object.m_frames; ++i) {
        const int logical = !tagged ? i + 1 :
            (object.m_objectID == 1050 || object.m_objectID == 3000 ? firstCycle[i] : otherCycle[i]);
        const auto index = static_cast<unsigned>(std::abs(logical) - 1);
        CCSpriteFrame* frame = nullptr;
        auto* cache = CCSpriteFrameCache::sharedSpriteFrameCache();
        if (drops) {

            const auto name = fmt::format("gj_drops06{}_{:03}.png", part == 0 ? "" : part == 2 ? "_2" : "_3", logical);
            frame = cache->spriteFrameByName(name.c_str());
        } else if (index < names->count()) {
            if (auto* name = typeinfo_cast<CCString*>(names->objectAtIndex(index)))
                frame = cache->spriteFrameByName(name->getCString());
        }
        if (!frame || frame->getTexture() != source.getTexture() ||
            frame->getOriginalSize().width != source.getContentSize().width ||
            frame->getOriginalSize().height != source.getContentSize().height) {
            frames.resize(first);
            return std::nullopt;
        }
        auto* sprite = CCSprite::createWithSpriteFrame(frame);
        sprite->setFlipX(tagged ? logical < 0 : source.isFlipX());
        sprite->setFlipY(source.isFlipY());
        const auto offset = sprite->getOffsetPosition();
        const auto size = sprite->getTextureRect().size;
        const auto q = sprite->getQuad();
        frames.push_back({{offset.x, offset.y, offset.x + size.width, offset.y + size.height}, {
            q.bl.texCoords.u, q.bl.texCoords.v, q.br.texCoords.u, q.br.texCoords.v,
            q.tr.texCoords.u, q.tr.texCoords.v, q.tl.texCoords.u, q.tl.texCoords.v,
        }});
    }

    if (detail && object.m_objectID == 1592) std::reverse(frames.begin() + first + 1, frames.end());
    return first;
}

struct CornerEdits {
    bool allow;
    bool& detached;

    bool supports(CCSprite* sprite, bool endpoints = true) const {
        if (!sprite->getUseVertexMod()) return true;
        const std::array edits{sprite->getBlVertexMod(), sprite->getBrVertexMod(),
                               sprite->getTrVertexMod(), sprite->getTlVertexMod()};
        if (endpoints && std::ranges::all_of(edits, [](float v) { return v == 0.f || v == 1.f; })) return true;
        if (!allow || !std::ranges::all_of(edits, [](float v) { return v >= 0.f && v <= 1.f; })) return false;
        detached = true;
        return true;
    }
};

bool collectSpriteTree(CCSprite* root, GLuint texture, std::vector<SpriteTree>& result,
                       const CornerEdits& cuts, bool anyRunningActions, bool detailTree = false, size_t depth = 0) {
    auto* children = root->getChildren();
    if (!children || children->count() == 0) return true;
    if (depth == 16 || root->isCascadeColorEnabled() || root->isCascadeOpacityEnabled()) return false;
    result.reserve(children->count());
    for (auto* node : CCArrayExt<CCNode*>(children)) {
        auto* child = typeinfo_cast<CCSprite*>(node);
        const int tag = node->getTag();
        const bool plainChild = tag == -1 || (detailTree && depth == 0 && tag == 1);
        if (!child || !child->isVisible() || (anyRunningActions && child->numberOfRunningActions() > 0) || !plainChild ||
            !child->getTexture() || child->getTexture()->getName() != texture ||
            child->isOpacityModifyRGB() != root->isOpacityModifyRGB() || !cuts.supports(child, false)) return false;
        const auto rgb = child->getColor();
        const auto parentColor = root->getColor();
        if (depth == 0 && (rgb.r != parentColor.r || rgb.g != parentColor.g || rgb.b != parentColor.b ||
            child->getOpacity() != root->getOpacity())) return false;
        auto& entry = result.emplace_back(SpriteTree{child, {}});
        if (!collectSpriteTree(child, texture, entry.children, cuts, anyRunningActions, detailTree, depth + 1)) return false;
    }
    std::stable_sort(result.begin(), result.end(), [](const SpriteTree& a, const SpriteTree& b) {
        return a.sprite->getZOrder() < b.sprite->getZOrder();
    });
    return true;
}

CCPoint skewTangents(CCSprite* sprite) {
    constexpr float radiansPerDegree = 0.01745329238474369f;
    return {std::tan(sprite->getSkewX() * radiansPerDegree), std::tan(sprite->getSkewY() * radiansPerDegree)};
}

bool supportsFixedFrameDecoration(EnhancedGameObject& object, bool anyRunningActions) {
    return object.getHasSyncedAnimation() && !object.getHasRotateAction() &&
        !object.m_usesSpecialAnimation && !object.m_animateOnTrigger && !object.m_animationOffset &&
        object.m_singleFrame > 0 && object.m_singleFrame <= object.m_frames &&
        !object.m_hasAnimatedChild && (!anyRunningActions || object.numberOfRunningActions() == 0);
}

CCAffineTransform readBuildTransform(CCNode* node, bool keepNativeDecorations) {
    if (!keepNativeDecorations) return node->nodeToParentTransform();

    const auto cached = node->m_sTransform;
    const auto transformX = node->m_fTransformX;
    const auto transformY = node->m_fTransformY;
    const auto transformDirty = node->m_bTransformDirty;
    const auto positionDirty = node->m_bPositionDirty;
    const auto additionalDirty = node->m_bAdditionalTransformDirty;
    const auto transform = node->nodeToParentTransform();
    node->m_sTransform = cached;
    node->m_fTransformX = transformX;
    node->m_fTransformY = transformY;
    node->m_bTransformDirty = transformDirty;
    node->m_bPositionDirty = positionDirty;
    node->m_bAdditionalTransformDirty = additionalDirty;
    return transform;
}

}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::layout() {
    if (objectRoute->nativeLinked) {
        if constexpr (Observe) audit->row().blockers |= family("LinkedArea") | family("Area");
        useLiveLayout("unsupported linked Area target");
        return false;
    }
    auto* colorSprite = activeColorSprite(obj);
    detailSprite = ctx.cls.allowColorSprites ? colorSprite : nullptr;
    glowSprite = ctx.cls.allowGlow && !(renderer.stripGlow_ && !gameplay) ? obj->m_glowSprite : nullptr;
    rotationX = obj->getRotationX();
    rotationY = obj->getRotationY();
    detachedLayout = false;
    staticLayout = !keepNativeObject && !nativeMotion && !audioScale && !obj->m_isUIObject &&
        obj->m_classType == GameObjectClassType::Game && !obj->m_hasAnimatedChild;

    openingMove = !relaxedRounding && obj->m_isActivated && (rotationX != 0.0f || rotationY != 0.0f) &&
        hasGroup(MovesAtStartup);
    if (openingMove) {
        if (!staticLayout || detailSprite || glowSprite || obj->getChildrenCount() ||
            (authoredEnter && !obj->m_ignoreEnter && !obj->m_isDontEnter) ||
            objectRoute->effects || !obj->getBatchNode() || obj->getSkewX() || obj->getSkewY() ||
            obj->m_positionXOffset || obj->m_positionYOffset || obj->m_tempOffsetXRelated || obj->m_bAdditionalTransformDirty ||
            obj->getPositionX() != static_cast<float>(obj->m_positionX) ||
            obj->getPositionY() != static_cast<float>(obj->m_positionY)) {
            if constexpr (Observe) audit->row().blockers |= family("Move");
            useLiveLayout("opening Move affine");
            return false;
        }
        detachedLayout = true;
    }
    rootSkewed = obj->getSkewX() != 0.0f || obj->getSkewY() != 0.0f;
    glowSkewed = glowSprite && (glowSprite->getSkewX() != 0.0f || glowSprite->getSkewY() != 0.0f);
    detailSkewed = detailSprite && (detailSprite->getSkewX() != 0.0f || detailSprite->getSkewY() != 0.0f);
    nestedGlow = ctx.cls.allowGlow && glowSprite && glowSprite->getChildrenCount() > 0;
    rotatesGlowChildren = rotatingDecoration && nestedGlow;
    detailHasTree = ctx.cls.allowSpriteTrees && detailSprite && detailSprite->getChildrenCount() > 0;
    customGlow = glowSprite && (obj->m_customGlowColor || obj->m_cantColorGlow);
    hsvGlow = glowSprite && obj->m_baseColor && obj->m_baseColor->m_usesHSV;
    enterChannel = static_cast<size_t>(obj->m_enterChannel);
    replaysBasicEnter = !obj->m_isUIObject && enterChannel < kEnterChannelCount && ctx.graph.basicEnterChannels[enterChannel] &&
        !nativeEnter && !obj->m_isDontEnter && !obj->m_ignoreEnter;

    const auto& route = objectRoute->color;
    const bool sharedTranslation = !nativeMotion && !audioScale && !objectRoute->groupStage.usesScale &&
        !objectRoute->groupStage.rotates && !objectRoute->area.geometric && !obj->m_hasAreaParent &&
        !enhanced && !obj->m_hasAnimatedChild && !nestedGlow && !customGlow && !detailHasTree &&
        !rootSkewed && !detailSkewed && !glowSkewed && !route.independentBlend &&
        (!detailSprite || route.detailBlending == route.blending);
    pulseNeedsDetachment = obj->m_colorGroupCount > 0 && (detailSprite || glowSprite) &&
        hasGroup(Moves) && hasGroup(Toggles) && !sharedTranslation;
    if (pulseNeedsDetachment && keepNativeObject) {
        if constexpr (Observe) audit->row().blockers |= family("Move") | family("Toggle") | family("Anchor");
        useLiveLayout("Toggle/Move/Pulse affine");
        return false;
    }
    replaysClassicGeometry = replaysBasicEnter && ctx.graph.classicEnterGeometry[enterChannel];
    easedClassicEnter = !relaxedRounding && replaysClassicGeometry &&
        hasGroup(MovesInstantAndEased);
    obliqueAxes = std::fmod(rotationX, 90.0f) != 0.0f || std::fmod(rotationY, 90.0f) != 0.0f;
    orientedClassicMotion = !relaxedRounding && obj->m_shouldUseOuterOb && obliqueAxes &&
        enterChannel < kEnterChannelCount && ctx.graph.classicEnterGeometry[enterChannel] &&
        hasGroup(Moves | Follows | HasNativeMotion | HasRotation);
    if (orientedClassicMotion && !keepNativeObject) {

        if constexpr (Observe) audit->row().blockers |= family("Enter") | family("Bounds");
        useLiveLayout("oblique classic Enter");
        return false;
    }
    if (easedClassicEnter && keepNativeObject &&
        (orientedClassicMotion || objectRoute->groupStage.usesScale || nativeMotion ||
            objectRoute->groupStage.rotates || ((objectRoute->effects >> kAreaModeShift) & kAreaGeometry))) {
        if constexpr (Observe) audit->row().blockers |= family("Move") | family("Enter") | family("Anchor");
        useLiveLayout("eased classic Enter");
        return false;
    }
    if ((!ctx.cls.allowColorSprites && colorSprite) || (obj->m_glowSprite && !glowSprite && !(renderer.stripGlow_ && !gameplay)) ||
        obj->m_particle || obj->m_hasFollower) {
        useLiveLayout("unmodeled sprite route");
        return false;
    }

    tex = obj->getTexture();
    if (!tex) {
        if constexpr (Observe) audit->row().skip("no root texture", family("NoVisual"));
        return false;
    }

    const CornerEdits cuts{staticLayout && ctx.allowScale && ctx.cls.allowSpriteTrees, detachedLayout};
    rootVertexMod = !detailSprite && obj->getUseVertexMod();
    if (rootVertexMod && (gameplay || !ctx.allowScale || !cuts.supports(obj))) {
        useLiveLayout("root vertex modification");
        return false;
    }

    if (detailSprite && (obj->m_customSpriteColor || obj->m_hasAnimatedChild ||
        (!detailHasTree && detailSprite->getChildrenCount() > 0) || hasRunningActions(detailSprite) ||
        !detailSprite->getTexture() || detailSprite->getTexture()->getName() != tex->getName() ||
        detailSprite->isIgnoreAnchorPointForPosition() || (!ctx.allowScale && detailSkewed) ||
        !cuts.supports(obj) || !cuts.supports(detailSprite))) {
        if constexpr (Observe) audit->row().blockers |= family("Detail");
        useLiveLayout("detail sprite state");
        return false;
    }

    detailTree.clear();
    if (detailHasTree && !collectSpriteTree(detailSprite, tex->getName(), detailTree, cuts, anyRunningActions, true)) {
        if constexpr (Observe) audit->row().blockers |= family("Detail");
        useLiveLayout("detail tree");
        return false;
    }

    hasRotatedChild = false;
    blackChildren = false;
    childSprites.clear();
    mainTree.clear();
    if (obj->getChildrenCount() > 0) {
        const bool hasDetailId = obj->m_detailColor &&
            (obj->m_detailColor->m_colorID != 0 || obj->m_detailColor->m_defaultColorID != 0);

        blackChildren = staticLayout && !objectRoute->color.blending && !objectRoute->color.isDynBlend &&
            obj->m_isObjectBlack && obj->m_isColorSpriteBlack &&
            obj->m_hasCustomChild && !glowSprite && !obj->m_unk28c && !obj->m_colorSpriteLocked &&
            !obj->m_blackChildOpacityLocked && obj->m_blackChildOpacity > 0.f && obj->m_blackChildOpacity < 1.f &&
            (detailSprite || (!hasDetailId && !colorSprite)) && !obj->isCascadeColorEnabled() &&
            !obj->isCascadeOpacityEnabled();
        if (!detailSprite && !blackChildren && (obj->m_hasAnimatedChild || hasDetailId ||
            obj->m_isColorSpriteBlack || obj->m_isObjectBlack)) {
            if constexpr (Observe) audit->row().blockers |= family("Detail");
            useLiveLayout("children without detail sprite");
            return false;
        }
        auto* children = obj->getChildren();
        if (!children || !children->data) {
            useLiveLayout("missing children array");
            return false;
        }
        bool childrenOk = true;
        childSprites.reserve(children->data->num);
        for (unsigned int ci = 0; ci < children->data->num; ++ci) {
            auto* rawChild = children->data->arr[ci];
            if (detailSprite && rawChild == detailSprite) continue;
            if (detailSprite && !detailHasTree && keepNativeObject) {
                childrenOk = false;
                break;
            }
            auto* child = ctx.asSprite(rawChild);
            if (!child || hasRunningActions(child) ||
                !cuts.supports(child, detailSprite != nullptr) ||
                (detailSprite && ((child->getTag() != -1 && !(syncedDecoration && taggedCycle(obj->m_objectID) &&
                    child->getTag() == 1)) || child->getZOrder() <= -100 || child->getZOrder() >= 100)) ||
                !child->getTexture() || child->getTexture()->getName() != tex->getName()) {
                childrenOk = false;
                break;
            }
            const ccColor3B cc = child->getColor();
            const bool tinted = cc.r != 255 || cc.g != 255 || cc.b != 255;

            if (blackChildren) {
                if (child->getTag() != -1 || child->getChildrenCount() || cc.r || cc.g || cc.b ||
                    !child->isVisible() || child->isOpacityModifyRGB() != obj->isOpacityModifyRGB()) {
                    childrenOk = false;
                    break;
                }
                detachedLayout = true;
            } else if (tinted || child->getChildrenCount() > 0) {
                const auto parent = obj->getColor();
                if (keepNativeObject || nativeMotion || pendingHeldFrame || !child->isVisible() ||
                    obj->m_hasAnimatedChild || objHasRunningActions() || typeinfo_cast<TextGameObject*>(obj) ||
                    (child->getTag() != -1 && !(syncedDecoration && taggedCycle(obj->m_objectID) && child->getTag() == 1)) ||
                    cc.r != parent.r || cc.g != parent.g || cc.b != parent.b ||
                    child->getOpacity() != obj->getOpacity() || child->isOpacityModifyRGB() != obj->isOpacityModifyRGB() ||
                    obj->isCascadeColorEnabled() || obj->isCascadeOpacityEnabled()) {
                    childrenOk = false;
                    break;
                }
                if (child->getChildrenCount() > 0) {
                    auto& descendants = mainTree[child];
                    if (enhanced || !ctx.cls.allowSpriteTrees || !collectSpriteTree(child, tex->getName(), descendants, cuts, anyRunningActions, false, 1)) {
                        childrenOk = false;
                        break;
                    }
                }

                sharedComboOnly = !obj->m_isUIObject;
            }
            const bool rotated = child->getRotationX() != 0.0f || child->getRotationY() != 0.0f;
            if (rotated && child->isOpacityModifyRGB() != obj->isOpacityModifyRGB()) {
                childrenOk = false;
                break;
            }
            hasRotatedChild |= rotated;
            childSprites.push_back(child);
        }
        if (!childrenOk) {
            useLiveLayout("child layout");
            return false;
        }
    }
    blackChildren = blackChildren && !childSprites.empty();
    if (detachedLayout && (objHasRunningActions() || obj->isIgnoreAnchorPointForPosition())) {
        useLiveLayout("child layout");
        return false;
    }
    ZLayer zLayer = (obj->m_zLayer != ZLayer::Default) ? obj->m_zLayer : obj->m_defaultZLayer;
    if (zLayer == ZLayer::Default) zLayer = ZLayer::B1;
    glowBatch = nullptr;
    glowChildren.clear();
    glowTree.clear();
    if (glowSprite) {
        glowBatch = ctx.asBatch(
            obj->parentForZLayer(static_cast<int>(zLayer), true, kGlowParentMode));

        if ((detailSprite && !ctx.cls.allowColorSprites) || obj->m_isObjectBlack || (customGlow && !ctx.cls.allowGlow) ||
            (obj->m_glowColorIsLBG && !customGlow) ||
            obj->m_hasAnimatedChild || (!nestedGlow && (obj->getDontDraw() || glowSprite->getDontDraw() ||
            glowSprite->getChildrenCount() > 0)) || hasRunningActions(glowSprite) ||
            !glowSprite->getTexture() || !glowBatch || !glowBatch->getTexture() || !glowBatch->getShaderProgram() ||
            !ctx.isLevelBatch(glowBatch) ||
            glowBatch->getTexture()->getName() != glowSprite->getTexture()->getName() ||
            glowBatch->getBlendFunc().src != GL_SRC_ALPHA || glowBatch->getBlendFunc().dst != GL_ONE ||
            (glowSprite->getParent() && glowSprite->getParent() != glowBatch) ||
            glowSprite->isIgnoreAnchorPointForPosition() || obj->isIgnoreAnchorPointForPosition() ||
            (!ctx.allowScale && (rootSkewed || glowSkewed)) ||
            glowSprite->getUseVertexMod() ||
            glowSprite->getPositionX() != obj->getPositionX() || glowSprite->getPositionY() != obj->getPositionY() ||
            glowSprite->getRotationX() != rotationX || glowSprite->getRotationY() != rotationY ||
            glowSprite->getScaleX() != obj->getScaleX() || glowSprite->getScaleY() != obj->getScaleY()) {
            if constexpr (Observe) audit->row().blockers |= family("Glow");
            useLiveLayout("glow sprite state");
            return false;
        }
        if (nestedGlow && ctx.cls.allowSpriteTrees && !rotatesGlowChildren) {
            if (!collectSpriteTree(glowSprite, glowBatch->getTexture()->getName(), glowTree, {false, detachedLayout}, anyRunningActions)) {
                if constexpr (Observe) audit->row().blockers |= family("Glow");
                useLiveLayout("glow tree");
                return false;
            }
        } else if (nestedGlow) {
            if (rotationX != rotationY && !ctx.allowScale) {
                if constexpr (Observe) audit->row().blockers |= family("Glow");
                useLiveLayout("asymmetric glow tree");
                return false;
            }
            auto* children = glowSprite->getChildren();
            if (!children || !children->data) {
                if constexpr (Observe) audit->row().blockers |= family("Glow");
                useLiveLayout("missing glow children array");
                return false;
            }
            for (auto* node : CCArrayExt<CCNode*>(children)) {
                auto* child = ctx.asSprite(node);
                if (!child || !child->isVisible() || child->getDontDraw() || child->getChildrenCount() > 0 ||
                    hasRunningActions(child) || !child->getTexture() || child->getUseVertexMod() ||
                    child->isIgnoreAnchorPointForPosition() || child->isOpacityModifyRGB() != glowSprite->isOpacityModifyRGB() ||
                    child->getTexture()->getName() != glowBatch->getTexture()->getName()) break;
                glowChildren.push_back(child);
            }
            if (glowChildren.size() != children->count()) {
                if constexpr (Observe) audit->row().blockers |= family("Glow");
                useLiveLayout("glow child layout");
                return false;
            }
            std::stable_sort(glowChildren.begin(), glowChildren.end(), [](CCSprite* a, CCSprite* b) {
                return a->getZOrder() < b->getZOrder();
            });
        }
    }

    const auto& colorRoute = objectRoute->color;
    if (!colorRoute.validChannel) {
        if constexpr (Observe) audit->row().skip("invalid color channel", family("Color"));
        ++ctx.stats.rejColorId;
        return false;
    }
    const bool dualRoute = colorRoute.rejection == DetailRouteRejection::BothDynamic ||
        colorRoute.rejection == DetailRouteRejection::AdditiveMainDynamicDetail;
    if (!dualRoute && colorRoute.rejection != DetailRouteRejection::None) {
        if constexpr (Observe) audit->row().detail = detailRouteRejectionName(colorRoute.rejection);
        ++ctx.stats.stageAudit.detailRoute[static_cast<size_t>(colorRoute.rejection)];
        if constexpr (Observe) audit->row().blockers |= family("Detail") | family("DetailBlend");
        useLiveLayout("detail color route");
        return false;
    }
    colorID = colorRoute.colorID;
    detailColorID = colorRoute.detailColorID;
    blending = colorRoute.blending;
    isDynBlend = colorRoute.isDynBlend;
    detailColor = obj->m_detailColor;
    shadedDetail = colorRoute.shadedDetail;
    detailDynamicBlend = colorRoute.detailDynamicBlend;
    detailBlending = colorRoute.detailBlending;
    independentBlend = colorRoute.independentBlend;
    const bool independentNormalDetail = colorRoute.independentNormalDetail;

    canBlend = colorRoute.canBlend;
    additiveIntrinsicNoFade = obj->m_intrinsicDontFade && obj->m_isSolidColorBlock &&
        !obj->m_ignoreFade && canBlend;

    const bool additiveLeaf = additiveIntrinsicNoFade &&
        (!keepNativeObject || (gameplay && replaysBasicEnter && !isDynBlend)) &&
        !detailSprite && !glowSprite && childSprites.empty();
    dynamicAdditiveBlock = additiveLeaf && isDynBlend && !nativeMotion;

    const bool fixedBlock = additiveIntrinsicNoFade && !additiveLeaf && staticLayout &&
        !isDynBlend && !detailDynamicBlend && !objectRoute->effects && !detailHasTree &&
        !nestedGlow && !customGlow && !rootSkewed && !detailSkewed && childSprites.empty();
    const bool supportedBlock = fixedBlock || (additiveLeaf && (!isDynBlend || dynamicAdditiveBlock));
    replayAdditiveBlock = supportedBlock && replaysBasicEnter;
    additiveBlockEdge = supportedBlock && !replaysBasicEnter && !obj->m_isDontFade;
    if (fixedBlock) detachedLayout = true;
    if (additiveIntrinsicNoFade && !replayAdditiveBlock && !additiveBlockEdge) {
        useLiveLayout("additive intrinsic no-fade");
        return false;
    }
    cachedParentMode = obj->m_parentMode;

    parentMode = obj->getParentMode();
    splitDetailBatch = splitAdditiveBatch = attachedAdditiveBatch = nullptr;
    splitNormalDetail = independentNormalDetail ||
        (detailSprite && !independentBlend && blending && !detailBlending);
    detachedDetail = false;
    if (detailSprite && (independentBlend || detailBlending != blending)) {
        if (obj->m_unk28c) {
            if constexpr (Observe) audit->row().blockers |= family("Detail") | family("DetailBlend");
            useLiveLayout("locked detail parent");
            return false;
        }
        const bool oblique = std::fmod(rotationX, 90.0f) != 0.0f || std::fmod(rotationY, 90.0f) != 0.0f;
        const bool fixedNormal = !independentBlend && !detailBlending;
        const bool mixedTree = detailHasTree && (keepNativeObject || rootSkewed || detailSkewed ||
            (!potatoDecoration && oblique));
        const bool mixedChild = !childSprites.empty() && independentBlend && !splitNormalDetail;

        const bool cachedTree = !renderer.skipGuards_ && fixedNormal && detailHasTree && renderer.shaderLevel_ &&
            (oblique || obj->m_groupCount > 1);
        const bool sharedNormal = !renderer.skipGuards_ && splitNormalDetail && !ctx.cls.uniqueDepth[SpriteClassification::depth(*obj)];
        if (sharedNormal) {
            const auto found = splitDepths.find({SpriteClassification::depth(*obj), tex->getName()});
            if (found == splitDepths.end()) {
                if constexpr (Observe) audit->row().blockers |= family("Detail") | family("DetailOrder");
                useLiveLayout("live normal detail order");
                return false;
            }
            const auto& depth = found->second;
            auto nearby = [&](const std::vector<int>& columns) {
                const auto column = obj->m_outerSectionIndex;
                const auto width = static_cast<int>(kReplayDensityWindowSections);
                auto it = std::lower_bound(columns.begin(), columns.end(), column - width);
                return it != columns.end() && *it <= column + width;
            };
            const bool moving = movingGroups(groups);
            const bool unstable = moving ? (depth.heterogeneous || depth.overlap || obj->m_groupCount != 1 ||
                (groups.membership & Toggles)) : nearby(depth.mobileColumns);

            const bool mixedToggle = (groups.membership & Toggles) && std::any_of(
                groups.key.ids.begin(), groups.key.ids.begin() + groups.key.count,
                [&](int id) { return movingSplitToggles.contains(id); });
            if (unstable || mixedToggle || nearby(depth.lateColumns)) {
                if constexpr (Observe) audit->row().blockers |= family("Detail") | family("DetailOrder");
                useLiveLayout("live normal detail order");
                return false;
            }
        }
        detachedDetail = dualRoute || sharedNormal || fixedNormal || mixedTree || mixedChild;
        if (cachedTree || (detachedDetail && keepNativeObject) || (mixedTree && (rootSkewed || detailSkewed)) ||
            obj->isIgnoreAnchorPointForPosition() || (!ctx.allowScale && rootSkewed)) {
            if constexpr (Observe) {
                auto& r = audit->row();
                r.blockers |= family("Detail") | family("DetailBlend");
                r.test(mixedTree || cachedTree, condition("mixed detail tree"));
                r.test(fixedNormal, condition("mixed fixed normal"));
                r.test(mixedChild, condition("mixed child"));
                r.test(obj->isIgnoreAnchorPointForPosition(), condition("mixed anchor"));
                r.test(!ctx.allowScale && rootSkewed, condition("mixed skew"));
            }
            if (useLiveLayout("mixed detail blend")) ctx.stats.promotedNormalDetails += !detailBlending;
            return false;
        }
        if (oblique && (obj->m_groupCount > 0 || (!renderer.skipGuards_ && renderer.shaderLevel_ &&
            !obj->m_isUIObject && !potatoDecoration))) {
            detachedDetail = true;
        }

        const bool fixedSplit = staticLayout && !independentBlend && !movingGroups(groups) &&
            (!authoredEnter || obj->m_ignoreEnter || obj->m_isDontEnter) &&
            !objectRoute->effects && !ctx.graph.hasMirrorPortals && !rootSkewed && !detailSkewed &&
            !obj->m_positionXOffset && !obj->m_positionYOffset && !obj->isIgnoreAnchorPointForPosition() &&
            !objHasRunningActions();
        const bool cachedOblique = !renderer.skipGuards_ && renderer.shaderLevel_ && !fixedSplit &&
            (!splitNormalDetail || movingGroups(groups));
        if (oblique && detachedDetail && (cachedOblique || keepNativeObject ||
            rootSkewed || detailSkewed || (rotationX != rotationY && !splitNormalDetail))) {
            if constexpr (Observe) audit->row().blockers |= family("Detail") | family("DetailBlend");
            useLiveLayout("oblique split detail under shader");
            return false;
        }
        auto batch = [&](bool additive, bool lift) -> CCSpriteBatchNode* {
            auto* b = ctx.asBatch(obj->parentForZLayer(static_cast<int>(zLayer) + lift, additive, parentMode));
            return b && b->getTexture() && b->getShaderProgram() && ctx.isLevelBatch(b) &&
                b->getBlendFunc().dst == (additive ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA) &&
                b->getTexture()->getName() == tex->getName() ? b : nullptr;
        };
        splitDetailBatch = batch(!splitNormalDetail, !splitNormalDetail && obj->m_colorZLayerRelated);

        const bool both = independentBlend && isDynBlend && detailDynamicBlend;
        if (both) splitAdditiveBatch = batch(true, obj->m_colorZLayerRelated);
        if (dualRoute) attachedAdditiveBatch = batch(true, false);
        auto* parent = detailSprite->getParent();
        if (!splitDetailBatch || (both && !splitAdditiveBatch) || (dualRoute && !attachedAdditiveBatch) ||
            (parent && parent != obj && parent != splitDetailBatch && parent != splitAdditiveBatch)) {
            if constexpr (Observe) audit->row().blockers |= family("Detail") | family("DetailBlend") | family("Atlas");
            useLiveLayout(splitNormalDetail ? "normal detail batch" : "additive detail batch");
            return false;
        }
    } else if (detailSprite && detailSprite->getParent() && detailSprite->getParent() != obj) {
        if constexpr (Observe) audit->row().blockers |= family("Detail");
        useLiveLayout("external detail parent");
        return false;
    }
    targetBatch = nullptr;
    normalBatch = nullptr;
    blendBatch = nullptr;

    const int rootLayer = static_cast<int>(zLayer);
    const int additiveRootLayer = rootLayer + (splitNormalDetail && !obj->m_colorZLayerRelated);
    if (!isDynBlend) {
        const int targetLayer = blending ? additiveRootLayer : rootLayer;
        CCNode* targetParent = obj->parentForZLayer(targetLayer, blending, parentMode);
        targetBatch = ctx.asBatch(targetParent);
        if (!targetBatch || !targetBatch->getTexture() || !targetBatch->getShaderProgram() ||
            !ctx.isLevelBatch(targetBatch)) {
            if constexpr (Observe) audit->row().block("invalid parent batch", family("Atlas"));
            if (!registerLiveFallback(obj, LiveDecoration::AtlasRoute)) ++ctx.stats.rejParent;
            return false;
        }
        if (targetBatch->getTexture()->getName() != tex->getName()) {
            if constexpr (Observe) audit->row().block("texture mismatch", family("Atlas"));
            if (registerLiveFallback(obj, LiveDecoration::AtlasRoute)) return false;
            if (ctx.stats.rejTexMismatch < 5) {
                log::info(
                    "GPU texMismatch: objID={} zLayer={} blending={} parentMode={} objTex={} batchTex={}",
                    obj->m_objectID, static_cast<int>(zLayer), blending, parentMode,
                    tex->getName(), targetBatch->getTexture()->getName()
                );
            }
            ++ctx.stats.rejTexMismatch;
            return false;
        }
    } else {
        normalBatch = ctx.asBatch(
            obj->parentForZLayer(rootLayer, false, parentMode)
        );
        blendBatch = ctx.asBatch(
            obj->parentForZLayer(additiveRootLayer, true, parentMode)
        );
        auto validBatch = [&](CCSpriteBatchNode* b) {
            return b && b->getTexture() && b->getShaderProgram() &&
                   ctx.isLevelBatch(b) &&
                   b->getTexture()->getName() == tex->getName();
        };
        if (!validBatch(normalBatch) || !validBatch(blendBatch)) {
            if constexpr (Observe) audit->row().block("dynamic blend batch", family("Atlas"));
            if (!registerLiveFallback(obj, LiveDecoration::AtlasRoute)) ++ctx.stats.rejDynBlend;
            return false;
        }
    }

    return true;
}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::bounds() {
    const auto& key = groups.key;
    if ((detailHasTree || !glowTree.empty()) && rotationX != rotationY && !ctx.allowScale) {
        useLiveLayout("asymmetric child tree");
        return false;
    }
    customBounds = obj->m_useObjectRect;

    const bool reflectedQuarterTurn = (obj->m_isFlipX || obj->m_isFlipY) &&
        std::fmod(std::abs(rotationX), 180.0f) == 90.0f && rotationX == rotationY;

    const bool scaledMove = usesScale && !nativeMotion && !groups.repeatedGroups &&
        geometryModes == areaModeBit(GJAreaActionType::Move);
    const bool stackedResidual = areaMoves.count > 1 &&
        (areaMoves.mixedCenters || areaTint || usesEnter || exactEdgeFade || scaledMove ||
            (!areaRotate && hasGroup(Toggles) && reflectedQuarterTurn));
    const bool retainedAreaAffine = !linkedArea && areaRotate && (geometryModes & areaModeBit(GJAreaActionType::Move)) &&
        (customBounds || (areaMoves.count > 1 && (rotates || areaMoves.hasXYVariance)));

    retainedScaleMoveAffine = !linkedArea && (!usesEnter || noFadeOnly) &&
        geometryModes == (areaModeBit(GJAreaActionType::Move) | areaModeBit(GJAreaActionType::Scale)) &&
        !detailSprite && childSprites.empty();
    sampleAreaAffine = !obj->m_isUIObject && (retainedScaleMoveAffine || (retainedAreaAffine && areaMoveRotate && !usesEnter)) &&
        !customBounds && !gameplay && !usesScale && objectAreaModes == geometryModes &&
        !exactEdgeFade && !nativeMotion && !audioScale && !rotatingDecoration && !syncedDecoration &&
        (!glowSprite || obj->m_hasNoGlow) && !splitDetailBatch && !detailHasTree && !isDynBlend && !rootVertexMod;

    mixedAreaGeometry = linkedArea && areaGeometry &&
        std::ranges::any_of(std::span(key.ids).first(key.count), [&](int group) {
            const auto direct = ctx.graph.directAreaModes.find(group);
            return (direct != ctx.graph.directAreaModes.end() && (direct->second & kAreaGeometry)) ||
                (ctx.graph.routedDirectArea.contains(group) &&
                 std::ranges::none_of(linkedLists, [group](const auto& list) { return list.group == group; }));
        });
    const bool sideHistory = usesArea && (!linkedArea || mixedAreaGeometry) && hasGroup(HasAreaSideHistory);
    const bool journalDirectAffine = (requireAreaDetachment || sideHistory) && sampleAreaAffine;
    if (journalDirectAffine) sampleAreaAffine = false;
    const bool stackedDetail = geometryModes == areaModeBit(GJAreaActionType::Move) &&
        !usesEnter && !exactEdgeFade && detailSprite && !obj->m_hasAreaParent && !linkedArea &&
        std::ranges::any_of(std::span(key.ids).first(key.count), [&](int group) {
            const auto authored = ctx.graph.singleAreaMove.find(group);
            return authored != ctx.graph.singleAreaMove.end() && !authored->second;
        });

    const bool retainMoveRect = geometryModes == areaModeBit(GJAreaActionType::Move) &&
        !usesEnter && !exactEdgeFade && !linkedArea && !usesScale && !nativeMotion &&
        !rotatingDecoration && !syncedDecoration && !groups.repeatedGroups && !customBounds &&
        areaMoves.count == 1;
    const bool mixedLinked = linkedArea && !nativeMotion &&
        ((geometryModes & (geometryModes - 1u)) != 0u || areaMoves.count > 1 ||
         (journalAreaRotate && !areaScale && !groups.repeatedGroups && !customBounds &&
          linkedLists.size() == 1 && linkedTargets && linkedTargets->count() <= kChunkSize) ||
         (geometryModes == areaModeBit(GJAreaActionType::Move) && hasGroup(Moves) && !groups.repeatedGroups));
    if (renderer.fixRenderBugs_ && retainedAreaAffine && !sampleAreaAffine) ++stalePoses;
    const bool exactPosition = (!renderer.skipGuards_ && (stackedResidual || stackedDetail)) ||
        (!renderer.fixRenderBugs_ && retainedAreaAffine);
    const bool jointDirectAxes = !linkedArea && journalAreaScale && areaRotate;
    journalPosition = !sampleAreaAffine && (exactPosition || retainMoveRect || mixedLinked || mixedAreaGeometry ||
        journalDirectAffine || jointDirectAxes || sideHistory ||
        (requireAreaDetachment && routedDirectTarget && areaTint && (geometryModes & areaModeBit(GJAreaActionType::Move))));

    if (journalPosition && areaRotate && customBounds &&
        (obj->m_shouldUseOuterOb || obj->m_orientedBox ||
         obj->m_customBoxOffset.x != 0.0f || obj->m_customBoxOffset.y != 0.0f)) {
        if constexpr (Observe) audit->row().blockers |= family("Area") | family("Bounds");
        useLiveLayout("rotating offset Area bounds");
        return false;
    }
    if (journalPosition && (nativeMotion || groups.repeatedGroups ||
        (areaScale && !journalAreaScale))) {
        if constexpr (Observe) audit->row().blockers |= family("Area") | family("Residual");
        useLiveLayout("Area position needs independent replay");
        return false;
    }
    detachArea |= journalPosition && !gameplay && !pendingHeldFrame && !renderer.skipGuards_;
    if (journalPosition && areaRotate && !areaScale && !rotatingDecoration && !syncedDecoration &&
        !rootSkewed && !glowSkewed && !detailSkewed && !audioScale)
        journalAreaRotate = true;
    if (sideHistory && areaRotate && !journalAreaRotate && !journalAreaScale &&
        std::ranges::any_of(std::span(key.ids).first(key.count), [&](int group) {
            auto side = ctx.graph.areaSideTriggers.find(group);
            return side != ctx.graph.areaSideTriggers.end() && std::ranges::any_of(side->second,
                [](const auto* trigger) { return trigger->m_objectID == 3007; });
        })) {
        if constexpr (Observe) audit->row().blockers |= family("Area") | family("Residual");
        useLiveLayout("Area rotation needs independent history");
        return false;
    }

    const bool mirrorAxes = ctx.graph.hasMirrorPortals && (usesPivotScale || rotationX != rotationY || obliqueAxes);

    const bool customRotate = usesEnter && ctx.graph.enterRotate[enterChannel];

    tracksAreaVisits = (rotates || mirrorAxes || customRotate || (usesScale && areaRotate)) &&
        areaGeometry && !sampleAreaAffine && (!linkedArea || (customRotate && areaRotate) || journalAreaRotate || journalAreaScale ||
            geometryModes == areaModeBit(GJAreaActionType::Move));
    asymmetric = rotationX != rotationY;
    skewed = rootSkewed || glowSkewed || detailSkewed;
    if (audioScale && (skewed ||
        (obj->m_customAudioScale && !ctx.cls.allowSpriteTrees &&
            (journalAreaScale || journalAreaRotate || rotatingDecoration)) ||
        obj->m_scaleXOffset != 0.0f || obj->m_scaleYOffset != 0.0f ||
        !std::isfinite(obj->m_minAudioScale) || !std::isfinite(obj->m_maxAudioScale))) {
        if constexpr (Observe) audit->row().block("audio geometry", family("Audio"));
        useLiveAudioScale();
        return false;
    }
    composite = detailSprite || glowSprite || !childSprites.empty();
    extendedScale = usesScale;
    stableInitialAngles = obj->m_startRotationX == rotationX && obj->m_startRotationY == rotationY;
    const bool zeroRotationOffsets =
        obj->m_rotationXOffset == 0.0f && obj->m_rotationYOffset == 0.0f &&
        obj->m_unk2A8 == 0.0f && obj->m_unk2B0 == 0.0f;
    usesScaleRotate = usesScale && usesPivotScale && rotates &&
        zeroRotationOffsets && stableInitialAngles;

    const bool areaPivotAxes = usesArea && zeroRotationOffsets &&
        !(syncedDecoration && (isDynBlend || detailDynamicBlend));
    usesRotatedScale = usesScale && usesPivotScale && stableInitialAngles &&
        (replaysBasicEnter || enterFadeUsesGroupScale || (exactEdgeFade && pivotScaleFade) ||
            areaPivotAxes || rotatingDecoration || toggledShaderPivot || usesReflectivePivotScale || usesScaleRotate ||
            (areaRotate && (linkedArea || journalAreaRotate)) ||
            scaledEnterGeometry || exactMovingScaledTint || journalAreaScale ||
            (!rotates && !areaGeometry && !enterChangesGeometry && zeroRotationOffsets &&
                (areaTint || (usesEnter && ctx.graph.enterTint[enterChannel]) ||
                 (!usesArea && !usesEnter && (obj->m_isDontFade || obj->m_intrinsicDontFade || obj->m_isUIObject)))) ||
            (!rotates && (rotationX != 0.0f || rotationY != 0.0f)));
    if (!renderer.skipGuards_ && !obj->m_isUIObject && usesScaleRotate && obj->m_scaleX != obj->m_scaleY &&
        hasGroup(MovesEased) &&
        std::ranges::any_of(std::span(key.ids).first(key.count), [&](int group) {
            return ctx.graph.externalPivotDivideScaleGroups.contains(group);
        })) {

        if constexpr (Observe) audit->row().blockers |= family("Scale") | family("Rotate") | family("Move");
        useLiveLayout("unequal moving reciprocal Scale with Rotate");
        return false;
    }
    const bool linkedKeyframeScale = linkedArea && journalAreaScale && replayKeyframe && !affectedEnter;

    const bool translatedScale = sharedMotion && (potatoDecoration ||
        (!replayKeyframe && !affectedEnter && !enterChangesGeometry));
    if (usesScaleRotate && usesSelfPivotDivideScale &&
        (gameplay || (areaGeometry && !linkedKeyframeScale) ||
         (nativeMotion && !translatedScale && !linkedKeyframeScale && !(classicKeyframeScale && keyframeEnterReplay)) ||
         (enterChangesGeometry && !journalScaledEnter && !(potatoDecoration && scaledEnterGeometry) &&
          !(classicKeyframeScale && keyframeEnterReplay)))) {

        if constexpr (Observe) audit->row().block("self-pivot divide and Rotate", family("Scale") | family("Rotate"));
        useLiveEffect(false, true, false);
        ++ctx.stats.liveScaleReasons["self-pivot divide and Rotate"];
        return false;
    }
    const auto boxOffset = obj->m_customBoxOffset;
    offsetBounds = boxOffset.x != 0.0f || boxOffset.y != 0.0f;
    outerBounds = obj->m_shouldUseOuterOb || obj->m_orientedBox;

    enterRotatingBounds = usesEnterAffine && ctx.graph.enterRotate[enterChannel] && customBounds &&
        !usesScale && !areaScale && !offsetBounds && !outerBounds;

    const bool visualRotation = staticLayout && rotates && !areaGeometry &&
        (!affectedEnter || (usesEnter && !ctx.graph.enterRotate[enterChannel]));
    const bool journalRotation = ((rotates && !usesArea) || (areaRotate && journalPosition)) &&
        !asymmetric && !affectedEnter;

    const bool directAreaRotation = areaRotate && !linkedArea && !rotates && !nativeMotion;
    replaysCenteredRotatingBounds = (journalRotation || visualRotation || directAreaRotation) &&
        customBounds && !usesScale && !areaScale && !skewed && zeroRotationOffsets &&
        stableInitialAngles && !offsetBounds && !outerBounds && !obj->isIgnoreAnchorPointForPosition() &&
        obj->m_boxOffset.x == 0.0f && obj->m_boxOffset.y == 0.0f &&
        obj->m_positionXOffset == 0.0f && obj->m_positionYOffset == 0.0f &&
        obj->m_scaleXOffset == 0.0f && obj->m_scaleYOffset == 0.0f &&
        std::abs(obj->getScaleX()) == std::abs(obj->m_scaleX) &&
        std::abs(obj->getScaleY()) == std::abs(obj->m_scaleY);
    if (replaysCenteredRotatingBounds && visualRotation && !journalRotation) detachedLayout = true;
    if (!gameplay && rotates && customBounds && !usesScale && !replaysCenteredRotatingBounds) {
        if constexpr (Observe) audit->row().blockers |= family("Bounds") | family("Rotate");
        useLiveLayout("rotating custom bounds");
        return false;
    }
    const bool canReplaySpecialBounds = usesRotatedScale &&
        !composite && !asymmetric && !skewed && !isDynBlend && !affectedEnter && zeroRotationOffsets &&
        obj->m_groupCount <= key.ids.size() && std::isfinite(boxOffset.x) && std::isfinite(boxOffset.y);

    fixedOffsetBounds = customBounds && (offsetBounds || outerBounds) && !usesEnter && !exactEdgeFade &&
        !usesScale && !usesArea && !audioScale && !rotates &&
        !rotatingDecoration && !syncedDecoration &&
        !hasGroup(Follows | HasNativeMotion | HasRotation) &&
        (!hasGroup(Moves) || obj->m_positionXOffset == 0.0f);
    const bool unresolvedOffset = offsetBounds && obj->m_boxOffsetCalculated;
    usesOffsetBounds = customBounds && offsetBounds && !outerBounds && canReplaySpecialBounds;
    usesOrientedBounds = customBounds && obj->m_shouldUseOuterOb && obj->m_orientedBox &&
        canReplaySpecialBounds;
    pendingBounds = unresolvedOffset && (usesOffsetBounds || usesOrientedBounds);
    if (toggledShaderPivot && pendingBounds) {
        ++ctx.stats.liveScaleReasons["toggled pivot pending bounds"];
        if constexpr (Observe) audit->row().blockers |= family("Scale") | family("Toggle");
        useLiveLayout("toggled shader pivot Scale");
        return false;
    }
    if (nativeMotion && pendingBounds) {
        if constexpr (Observe) audit->row().block("motion pending bounds", family("NativeMotion") | family("Bounds"));
        useLiveMotion();
        return false;
    }
    usesExactSkew = skewed && key.count > 0 &&
        (composite ? ctx.allowScale : extendedScale) &&
        std::isfinite(obj->getSkewX()) && std::isfinite(obj->getSkewY()) &&
        (!glowSkewed || (std::isfinite(glowSprite->getSkewX()) && std::isfinite(glowSprite->getSkewY()))) &&
        (!detailSkewed || (std::isfinite(detailSprite->getSkewX()) && std::isfinite(detailSprite->getSkewY())));
    if (ctx.allowScale && skewed && composite && !usesExactSkew) {
        useLiveLayout("skewed composite");
        return false;
    }
    if (usesScale) {

        const bool staticChildAxes = staticLayout && ctx.cls.allowSpriteTrees &&
            !areaGeometry && !skewed && !usesOffsetBounds && !usesOrientedBounds;
        const bool childAxes = !rotatingDecoration && !(obj->m_isUIObject && ctx.cls.allowSpriteTrees) &&
            (!usesEnter || keepNativeObject || usesArea || nativeMotion) &&
            std::ranges::any_of(childSprites, [](CCSprite* child) {
                const auto transform = readBuildTransform(child, true);
                return transform.b != 0.0f || transform.c != 0.0f;
            });

        const bool incompatibleScaleBounds = customBounds &&
            ((outerBounds && !usesOrientedBounds) || (offsetBounds && !usesOffsetBounds && !usesOrientedBounds));

        const bool incompatibleAreaRotation = !linkedArea && areaScale &&
            (areaRotate || (rotates && !journalAreaScale));
        if (incompatibleAreaRotation ||
            (replaysBasicEnter && customBounds && !childSprites.empty() && !scaleEnterChild) ||
            obj->m_hasGroupParent || obj->m_hasGroupParentsString || obj->m_isScaleStick ||
            obj->m_scaleXOffset != 0.0f || obj->m_scaleYOffset != 0.0f ||
            !std::isfinite(obj->m_scaleX) || !std::isfinite(obj->m_scaleY) ||
            obj->m_scaleX == 0.0f || obj->m_scaleY == 0.0f ||
            (!audioScale && ((obj->m_isFlipX ? -obj->m_scaleX : obj->m_scaleX) != obj->getScaleX() ||
                             (obj->m_isFlipY ? -obj->m_scaleY : obj->m_scaleY) != obj->getScaleY())) ||
            (asymmetric && (!extendedScale || (usesPivotScale && !usesRotatedScale))) ||
            (skewed && !usesExactSkew) || obj->isIgnoreAnchorPointForPosition() ||
            (usesPivotScale && ((rotates && !usesScaleRotate) ||
                ((usesReflectivePivotScale || rotationX != 0.0f || rotationY != 0.0f) && !usesRotatedScale))) ||
            incompatibleScaleBounds || (childAxes && !staticChildAxes)) {
            if constexpr (Observe) {
                auto& r = audit->row();
                r.check(incompatibleScaleBounds, gate("Scale bounds"), family("Bounds"));
                r.check(asymmetric, gate("unequal Scale axes"));
                r.test(incompatibleAreaRotation, condition("Scale with Area rotation"),
                       family("Area") | family("Rotate"));
                r.test(replaysBasicEnter && customBounds && !childSprites.empty() && !scaleEnterChild,
                       condition("Scale with Basic child"), family("Enter") | family("Bounds"));
                r.test(obj->m_hasGroupParent || obj->m_hasGroupParentsString, condition("Scale parent"), family("GroupParent"));
                r.test(obj->m_isScaleStick, condition("Scale stick"));
                r.test(obj->m_scaleXOffset != 0 || obj->m_scaleYOffset != 0, condition("Scale offsets"));
                r.test(!std::isfinite(obj->m_scaleX) || !std::isfinite(obj->m_scaleY) ||
                       obj->m_scaleX == 0 || obj->m_scaleY == 0, condition("Scale zero/nonfinite"));
                r.test((obj->m_isFlipX ? -obj->m_scaleX : obj->m_scaleX) != obj->getScaleX() ||
                       (obj->m_isFlipY ? -obj->m_scaleY : obj->m_scaleY) != obj->getScaleY(), condition("Scale flip mismatch"));
                r.test(asymmetric && (!extendedScale || (usesPivotScale && !usesRotatedScale)), condition("Scale asymmetry"));
                r.test(skewed && !usesExactSkew, condition("Scale skew"));
                r.test(obj->isIgnoreAnchorPointForPosition(), condition("Scale anchor"));
                r.test(usesPivotScale && rotates && !usesScaleRotate, condition("Scale pivot rotation"), family("Rotate"));
                r.test(usesPivotScale && (usesReflectivePivotScale || rotationX != 0 || rotationY != 0) &&
                       !usesRotatedScale, condition("Scale reflective pivot"));
                r.test(childAxes && !staticChildAxes, condition("Scale rotated child"), family("Layout"));
            }
            ++ctx.stats.rejectedScaleGeometry;
            ctx.stats.liveScaleReasons["custom bounds"] += incompatibleScaleBounds;
            ctx.stats.liveScaleReasons["unequal rotation axes"] += asymmetric;
            ctx.stats.liveScaleReasons["Scale and Rotate"] += rotates;
            ctx.stats.liveScaleReasons["Scale and Area"] += usesArea;
            ctx.stats.liveScaleReasons["Scale and Enter"] += usesEnter;
            if constexpr (Observe) audit->row().block("Scale geometry", family("Scale"));
            useLiveEffect(false, true, false);
            return false;
        }
        if (childAxes) detachedLayout = true;
    }

    if (skipHsv && ((obj->m_baseColor && obj->m_baseColor->m_usesHSV) ||
                    (detailSprite && detailColor->m_usesHSV))) {
        if constexpr (Observe) audit->row().skip("debug HSV filter", family("Diagnostic"));
        ++ctx.stats.diagnosticFlags;
        ++ctx.stats.rejFlags;
        return false;
    }
    if (gameplay && (!renderer.replayTransforms_ || objectRoute->protectedTarget || obj->m_hasGroupParent ||
        obj->m_linkVisibleIndex > 0 || hasGroup(HasNativeMotion) || pendingBounds ||
        obj->m_hasAnimatedChild || obj->getHasSyncedAnimation() || objHasRunningActions() ||
        (rotates && customBounds && !usesScale && !replaysCenteredRotatingBounds))) {
        if constexpr (Observe) {
            auto& r = audit->row();
            r.block(type == GameObjectType::Solid ? "native solid" : type == GameObjectType::Slope ? "native slope" :
                    "native hazard", family("Gameplay"));
            r.disposition = "live_gameplay";
            r.check(!renderer.replayTransforms_, gate("native transform"));
            r.check(objectRoute->protectedTarget, gate("protected"), family("Protected"));
            r.check(obj->m_hasGroupParent, gate("parent"), family("GroupParent"));
            r.check(obj->m_linkVisibleIndex > 0, gate("Link Visible"), family("LinkVisible"));
            r.check(hasGroup(HasNativeMotion), gate("native motion"), family("NativeMotion"));
            r.check(pendingBounds, gate("pending bounds"), family("Bounds"));
            r.check(obj->m_hasAnimatedChild || obj->getHasSyncedAnimation() || objHasRunningActions(),
                    gate("animated gameplay"), family("Animation"));
            r.check(rotates && customBounds && !usesScale && !replaysCenteredRotatingBounds,
                    gate("rotated bounds"), family("Bounds"));
        }
        registerLiveSprites(obj, false);
        ctx.stats.promotedSolids += type == GameObjectType::Solid;
        ctx.stats.promotedSlopes += type == GameObjectType::Slope;
        ctx.stats.promotedHazards += type == GameObjectType::Hazard;
        ctx.stats.promotedRotatedChildren += hasRotatedChild;
        return false;
    }

    transfersHeldEnter = usesEnter && !replaysClassicGeometry && !ctx.graph.enterGeometry[enterChannel];
    const bool transfersHeldArea = usesArea && !usesEnter && !sampleAreaAffine &&
        !customBounds && !linkedArea && !areaScale && !(objectAreaModes & areaModeBit(GJAreaActionType::Fade));
    if (pendingHeldFrame && (keepNativeObject || pendingBounds ||
        nativeMotion || usesScale || (usesArea && !transfersHeldArea) || (usesEnter && !transfersHeldEnter) || rotates ||
        audioScale || isDynBlend || detailDynamicBlend || rootVertexMod ||
        (glowSprite && !obj->m_hasNoGlow) ||
        (detailSprite && detailSprite->getUseVertexMod()) || obj->m_isActivated)) {
        if constexpr (Observe) {
            auto& r = audit->row();
            r.block("held frame incompatible", family("Animation") | family("HeldFrame"));
            r.check(keepNativeObject, gate("held native"), family("Anchor"));
            r.check(pendingBounds, gate("pending bounds"), family("Bounds"));
            r.check(nativeMotion, gate("native motion"), family("NativeMotion"));
            r.check(usesScale || rotates || (usesArea && !transfersHeldArea) || (usesEnter && !transfersHeldEnter),
                    gate("held geometry"));
            if (usesScale) r.blockers |= family("Scale");
            if (rotates) r.blockers |= family("Rotate");
            if (usesArea && !transfersHeldArea) r.blockers |= family("Area");
            if (usesEnter && !transfersHeldEnter) r.blockers |= family("Enter");
            r.check(audioScale, gate("held audio"), family("Audio"));
            r.check(isDynBlend || detailDynamicBlend, gate("held blend"), family("DetailBlend"));
            r.check(rootVertexMod || (glowSprite && !obj->m_hasNoGlow) || (detailSprite && detailSprite->getUseVertexMod()),
                    gate("held children"), family("Layout"));
            r.check(obj->m_isActivated, gate("held activation"));
        }
        if (!registerLiveAtlasObject(obj, LiveDecoration::Animation))
            registerLiveFallback(obj, LiveDecoration::Animation);
        return false;
    }
    auto resolveColorSlot = [&](int channel, const GJSpriteColor* color, bool mainColor) {
        uint32_t colorSlot = static_cast<uint32_t>(channel);
        if (obj->m_colorGroups && obj->m_colorGroupCount > 0) {

            const int groupCount = std::min<int>(obj->m_colorGroupCount, obj->m_colorGroups->size());
            GroupPulseKey pKey{colorSlot, mainColor, {}};
            pKey.groups.count = static_cast<uint8_t>(groupCount);
            std::copy_n(obj->m_colorGroups->begin(), groupCount, pKey.groups.ids.begin());
            auto [pIt, pInserted] = groupPulseMap.try_emplace(pKey, static_cast<uint32_t>(renderer.extraColorSlots_.size()));
            if (pInserted) {
                const auto first = pKey.groups.ids.begin();
                renderer.extraColorSlots_.push_back(ExtraColorSlot{true, colorSlot, {}, {first, first + groupCount}, mainColor});
            }
            colorSlot = static_cast<uint32_t>(kColorChannelCount + pIt->second);
        }
        if (color && color->m_usesHSV) colorSlot = resolveHsvSlot(colorSlot, color->m_hsv);
        return colorSlot;
    };
    colorSlot = resolveColorSlot(colorID, obj->m_baseColor, !obj->m_customSpriteColor);
    detailSlot = 0;
    if (shadedDetail) {

        detailSlot = resolveHsvSlot(colorSlot, cchsv(0.0f, 0.65f, 0.15f, false, true), kShadedDetailChannel);
        if (detailColor->m_usesHSV) detailSlot = resolveHsvSlot(detailSlot, detailColor->m_hsv);
    } else if (detailSprite) {
        detailSlot = resolveColorSlot(detailColorID, detailColor, false);
    }

    return true;
}

template <bool Observe>
bool GpuStaticRenderer::ClassificationPass<Observe>::finishGeometry() {

    animationUsesReplayAxes = asymmetric || journalAreaScale || usesRotatedScale || rotates || areaRotate || linkedTargets || sampleNativePose ||
        (areaGeometry && ctx.graph.hasMirrorPortals) || tracksAreaVisits || enterResetsAngle || (usesEnterAffine && ctx.graph.enterRotationState[enterChannel]);
    const bool animationUsesCustomScaleBounds = customBounds && (usesScale || areaScale);
    const bool animationUsesEnterGeometry = usesEnterAffine && (replaysClassicGeometry || ctx.graph.enterGeometry[enterChannel]);

    fixedRotationBounds = rotatingDecoration && customBounds && !usesScale && !areaGeometry &&
        !animationUsesReplayAxes && !animationUsesEnterGeometry &&
        !hasGroup(Moves) && !hasGroup(Follows);
    fixedAreaBounds = usesArea && customBounds && (offsetBounds || outerBounds || !childSprites.empty()) &&
        !usesScale && !areaGeometry && !rotates && !nativeMotion && !audioScale && !enterChangesGeometry &&
        !rotatingDecoration && !syncedDecoration && !hasGroup(Follows | HasNativeMotion | HasRotation) &&
        (!hasGroup(Moves) || ((offsetBounds || outerBounds) && !usesEnter && !exactEdgeFade));
    syncedMainFrames = {};
    syncedDetailFrames = {};
    syncedOpacityIndex = 0;
    syncedMain = syncedDetail = nullptr;
    if (prepareHeldFrame) {
        if (!keepNativeObject && !pendingBounds) {
            prepareHeldFrame->updateSyncedAnimation(0.0f, 0);
            if (prepareHeldFrame->m_maybeAnimationVariableXInt == prepareHeldFrame->m_singleFrame) {
                ++ctx.stats.fixedFramesReady;
                return true;
            }
        }
        if constexpr (Observe) audit->row().block("held frame incompatible", family("Animation") | family("HeldFrame"));
        if (!registerLiveAtlasObject(obj, LiveDecoration::Animation))
            registerLiveFallback(obj, LiveDecoration::Animation);
        return false;
    }

    if (disabledRotation && (pendingBounds || (animationUsesEnterGeometry && customBounds) ||
        (audioScale && hasGroup(Moves)) || (gameplay && usesEnterAffine && hasGroup(HasRotation)))) {
        if constexpr (Observe) audit->row().block("disabled rotation", family("Animation"));
        if (!registerLiveAtlasObject(obj, LiveDecoration::Animation))
            registerLiveFallback(obj, LiveDecoration::Animation);
        return false;
    }
    const auto incompatibleRotationChild = [](CCSprite* child) {
        return child->getTag() == 2 || child->isIgnoreAnchorPointForPosition() ||
            child->getSkewX() != 0.0f || child->getSkewY() != 0.0f;
    };

    const bool incompatibleRotor = rotatingDecoration && detailSprite &&
        (!detailHasTree || !detailSprite->getDontDraw() || !obj->getDontDraw() ||
         independentBlend || obj->m_unk28c || audioScale || areaGeometry || !ctx.cls.allowSpriteTrees ||
         incompatibleRotationChild(detailSprite) || std::ranges::any_of(detailTree, [&](const SpriteTree& node) {
             return !node.children.empty() || node.sprite->getDontDraw() || node.sprite->getUseVertexMod() ||
                 incompatibleRotationChild(node.sprite);
         }));
    if (rotatingDecoration && ((keepNativeObject && (needsDetachment() || nativeMotion || customBounds)) ||
        incompatibleRotor || linkedTargets || sampleNativePose ||
        (customBounds && !fixedRotationBounds) || (renderer.shaderLevel_ && glowSprite && !rotatesGlowChildren) ||
        skewed || obj->isIgnoreAnchorPointForPosition() || childSprites.empty() ||
        std::ranges::any_of(childSprites, incompatibleRotationChild) ||
        (rotatesGlowChildren && std::ranges::any_of(glowChildren, incompatibleRotationChild)))) {
        if constexpr (Observe) audit->row().block("rotation layout", family("Animation"));
        if (!registerLiveAtlasObject(obj, LiveDecoration::Animation)) {
            if constexpr (Observe) audit->row().skip("rotation atlas unavailable", family("Atlas"));
        }
        return false;
    }
    if (syncedDecoration) {
        const bool drops = obj->m_objectID == 1858;
        const bool mirrored = taggedCycle(obj->m_objectID);
        const bool tagged = mirrored || obj->m_objectID == 1518;
        const auto frameLeaf = [](CCSprite* child) {
            return child->isVisible() && !child->getDontDraw() && !child->getChildrenCount() &&
                !child->getUseVertexMod() && !child->isIgnoreAnchorPointForPosition() &&
                !child->getSkewX() && !child->getSkewY();
        };
        const auto taggedLeaf = [&](CCSprite* child) { return child->getTag() == 1 && frameLeaf(child); };
        if (tagged && obj->getDontDraw() && childSprites.size() == 1 && taggedLeaf(childSprites.front())) {
            syncedMain = childSprites.front();

        } else if (drops && !canBlend && !obj->getDontDraw() && !detailSprite && childSprites.size() == 2 &&
            childSprites[0]->getTag() != childSprites[1]->getTag() &&
            std::ranges::all_of(childSprites, [&](CCSprite* leaf) {
                return (leaf->getTag() == 2 || leaf->getTag() == 3) && frameLeaf(leaf) &&
                    leaf->getOpacity() == obj->getOpacity();
            })) {
            syncedMain = obj;
        } else if (!drops && !tagged && !obj->getDontDraw() && childSprites.empty()) {
            syncedMain = obj;
        }

        if (detailSprite && !independentBlend) {
            if (!detailHasTree && !detailSprite->getDontDraw()) syncedDetail = detailSprite;
            else if (detailSprite->getDontDraw() && detailTree.size() == 1 && detailTree.front().children.empty() &&
                     !detailTree.front().sprite->getDontDraw()) syncedDetail = detailTree.front().sprite;
        }

        if (mirrored && detailSprite && (obj->m_objectID < 3000 || !syncedDetail || syncedDetail == detailSprite ||
            (usesEnterAffine && hasGroup(Moves)) || !taggedLeaf(syncedDetail))) syncedDetail = nullptr;

        if ((!keepNativeObject || (!needsDetachment() && !nativeMotion && !customBounds)) &&
            (!areaGeometry || journalAreaScale) && !linkedTargets && !sampleNativePose && !animationUsesCustomScaleBounds &&
            !pendingBounds && !independentBlend && !skewed && !(usesRotatedScale && asymmetric) &&
            (!(isDynBlend || detailDynamicBlend) || !animationUsesReplayAxes) &&
            !obj->isIgnoreAnchorPointForPosition() && syncedMain && !obj->getUseVertexMod() &&
            (!detailSprite || (syncedDetail && !syncedDetail->getUseVertexMod()))) {

            const int count = syncedDecoration->m_frames;
            syncedOffset = std::max(0, syncedDecoration->m_singleFrame) % count;
            if (syncedOffset && syncedDecoration->m_animationShouldUseSpeed && syncedDecoration->m_animationSpeed < 0.f)
                syncedOffset = count - syncedOffset;
            auto resolveFrames = [&](CCSprite& source, int part) {
                const auto size = source.getContentSize();
                auto [table, inserted] = syncedFrameTables.try_emplace(std::tuple{obj->m_objectID,
                    source.getTexture()->getName(), part, source.isFlipX(), source.isFlipY(), size.width, size.height, syncedOffset});
                if (inserted) {
                    auto& frames = ctx.cls.syncedFrames;
                    table->second = appendSyncedFrames(*syncedDecoration, source, part, frames);
                    if (table->second && syncedOffset) {
                        const auto first = frames.begin() + *table->second;
                        std::rotate(first, first + syncedOffset, frames.end());
                    }
                }
                return table->second;
            };
            syncedMainFrames = resolveFrames(*syncedMain, 0);
            if (syncedDetail) syncedDetailFrames = resolveFrames(*syncedDetail, 1);
            if (drops) {
                for (auto* leaf : childSprites) {
                    const auto frames = resolveFrames(*leaf, leaf->getTag());
                    syncedChildFrames[leaf->getTag() - 2] = frames;
                    if (!frames) syncedMainFrames.reset();
                    if (leaf->getTag() == 2 && ctx.layer->m_effectManager) {
                        auto initial = activeChannelColor(*ctx.layer->m_effectManager, colorID);
                        if (obj->m_baseColor && obj->m_baseColor->m_usesHSV)
                            initial = GameToolbox::transformColor(initial, obj->m_baseColor->m_hsv);

                        if (initial == obj->getColor() &&
                            !(leaf->getColor() == GameToolbox::transformColor(initial, cchsv(0.f, .65f, .15f, false, true))))
                            syncedMainFrames.reset();
                    }
                }
            }
        }
        if (!syncedMainFrames || (detailSprite && !syncedDetailFrames)) {
            if constexpr (Observe) audit->row().block("synced animation layout", family("Animation"));
            if (!registerLiveAtlasObject(obj, LiveDecoration::Animation)) {
                if constexpr (Observe) audit->row().skip("synchronized atlas unavailable", family("Atlas"));
            }
            return false;
        }
        syncedOpacityIndex = static_cast<uint32_t>(renderer.initialAnimationState_.size());
        renderer.initialAnimationState_.push_back((obj->_realOpacity != 0 ? 1u : 0u) |
            (detailSprite && detailSprite->_realOpacity != 0 ? 2u : 0u));
    }

    return true;
}

template bool GpuStaticRenderer::ClassificationPass<false>::layout();
template bool GpuStaticRenderer::ClassificationPass<true>::layout();
template bool GpuStaticRenderer::ClassificationPass<false>::bounds();
template bool GpuStaticRenderer::ClassificationPass<true>::bounds();
template bool GpuStaticRenderer::ClassificationPass<false>::finishGeometry();
template bool GpuStaticRenderer::ClassificationPass<true>::finishGeometry();

}
#endif
