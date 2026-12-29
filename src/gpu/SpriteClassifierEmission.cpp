#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRendererInternal.hpp"
#include <Geode/Geode.hpp>
using namespace geode::prelude;
namespace gdopti::gpu {

static CCAffineTransform originTransform(CCNode& node) {
    const auto position = node.m_obPosition;
    const auto transform = node.m_sTransform;
    const auto x = node.m_fTransformX, y = node.m_fTransformY;
    const bool dirty = node.m_bTransformDirty, moved = node.m_bPositionDirty;
    const bool additional = node.m_bAdditionalTransformDirty;
    node.m_obPosition = CCPoint{};
    node.m_bTransformDirty = true;
    const auto result = node.nodeToParentTransform();
    node.m_obPosition = position;
    node.m_sTransform = transform;
    node.m_fTransformX = x;
    node.m_fTransformY = y;
    node.m_bTransformDirty = dirty;
    node.m_bPositionDirty = moved;
    node.m_bAdditionalTransformDirty = additional;
    return result;
}

bool GpuStaticRenderer::emitSprite(const Part& part, GpuSprite& s) const {
#pragma clang fp contract(off)
    auto& root = *part.root;
    auto& sprite = *part.sprite;
    const auto o = sprite.getOffsetPosition();
    const auto size = sprite.getTextureRect().size;
    const auto& q = sprite.m_sQuad;
    s.comboIndex = part.combo;
    s.colorChannel = part.channel;

    const unsigned route = part.dynamic ? (1u << 19) | (unsigned(part.additive) << 20) : 0u;
    s.startAngle = sprite.getVertexZ();
    if (part.live) {

        s.flags = 4096u | route;
        unsigned i = 0;
        for (auto* v : {&q.tl, &q.bl, &q.tr, &q.br}) {
            s.localP[i] = o.x + (i >= 4 ? size.width : 0.f);
            s.localP[i+1] = o.y + ((i & 2) ? 0.f : size.height);
            s.uv[i] = v->texCoords.u;
            s.uv[i+1] = v->texCoords.v;
            if (!std::isfinite(s.localP[i] + s.localP[i+1] + s.uv[i] + s.uv[i+1])) return false;
            i += 2;
        }
        return std::isfinite(s.startAngle);
    }
    const bool glow = !root.m_hasNoGlow && &sprite == root.m_glowSprite;
    auto& cached = glow ? sprite : static_cast<Sprite&>(root);
    const auto anchor = cached.getAnchorPointInPoints();
    auto xf = originTransform(root);
    if (glow) {

        xf.tx = -(xf.a * anchor.x + xf.c * anchor.y);
        xf.ty = -(xf.b * anchor.x + xf.d * anchor.y);
    }
    const bool axes = hasMirror_ || part.enter || part.exit || areaCombos_.contains(part.combo);
    if (axes && !root.isIgnoreAnchorPointForPosition()) {

        s.flags = 8192u;
        s.stockUnrotatedSize[0] = xf.a;
        s.stockUnrotatedSize[1] = xf.b;
        s.cachedScale[0] = xf.c;
        s.cachedScale[1] = xf.d;
        s.scale[0] = root.m_fScaleX;
        s.scale[1] = root.m_fScaleY;
        s.liveAngle = root.m_fRotationX;
        if (hasMirror_ && root.m_fRotationX != root.m_fRotationY) {

            const float y = root.m_fRotationY;
            root.m_fRotationY = root.m_fRotationX;
            const auto aligned = originTransform(root);
            root.m_fRotationY = y;
            s.flags |= 32u;
            s.scale[0] = aligned.a;
            s.scale[1] = aligned.b;
        }
        s.rotationOffset[0] = anchor.x;
        s.rotationOffset[1] = anchor.y;
    }
    s.startCenter[0] = xf.tx;
    s.startCenter[1] = xf.ty;
    xf.tx = xf.ty = 0;
    if (s.flags & 8192u) xf = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};
    if (!cached.m_bTransformDirty && !cached.m_bAdditionalTransformDirty && (!glow || root.m_isActivated)) {
        s.cachedPosition[0] = cached.m_fTransformX;
        s.cachedPosition[1] = cached.m_fTransformY;
        s.cachedTranslation[0] = cached.m_sTransform.tx;
        s.cachedTranslation[1] = cached.m_sTransform.ty;
        s.blendAndOpacity = 1u;
    }
    if (!glow && &sprite != &root) {

        std::array<Sprite*, 16> path;
        size_t depth = 0;
        for (auto* node = &sprite; node != &root;) {
            if (!node || depth == path.size()) return false;
            path[depth++] = node;
            node = node == root.m_colorSprite ? &root : typeinfo_cast<Sprite*>(node->getParent());
        }

        if (depth > 2) return false;
        bool second = false;
        while (depth) {
            auto* node = path[--depth];
            auto local = node->nodeToParentTransform();
            if (node == root.m_colorSprite && !node->getParent()) {
                const auto anchor = node->getAnchorPointInPoints();
                const auto size = root.getContentSize();

                local.a = local.d = 1.f;
                local.b = std::tan(node->getSkewY() * (3.14159265f / 180.f));
                local.c = std::tan(node->getSkewX() * (3.14159265f / 180.f));
                local.tx = (size.width * 0.5f - anchor.x) - anchor.y * local.c;
                local.ty = (size.height * 0.5f - anchor.x * local.b) - anchor.y;
            }
            const auto parent = xf;
            xf.a  = parent.a * local.a  + parent.c * local.b;
            xf.b  = parent.b * local.a  + parent.d * local.b;
            xf.c  = parent.a * local.c  + parent.c * local.d;
            xf.d  = parent.b * local.c  + parent.d * local.d;
            const float dx = parent.a * local.tx + parent.c * local.ty;
            const float dy = parent.b * local.tx + parent.d * local.ty;
            if (second) {
                s.boundsFactorOrAngles[0] = dx;
                s.boundsFactorOrAngles[1] = dy;
                s.flags |= 32768u;
            } else {
                xf.tx = dx;
                xf.ty = dy;
            }
            second = true;
        }
    }
    if (s.flags & 8192u) {
        s.childTransform[0] = xf.a;
        s.childTransform[1] = xf.b;
        s.childTransform[2] = xf.c;
        s.childTransform[3] = xf.d;
        xf.a = xf.d = 1.f;
        xf.b = xf.c = 0.f;
    }
    s.childCross[0] = xf.tx;
    s.childCross[1] = xf.ty;
    const auto bounds = root.getObjectTextureRect();
    if (!std::isfinite(bounds.size.width) || !std::isfinite(bounds.size.height)) return false;
    s.stockTextureSize[0] = bounds.size.width;
    s.stockTextureSize[1] = bounds.size.height;
    unsigned i = 0;
    for (auto* v : {&q.tl, &q.bl, &q.tr, &q.br}) {
        const float x = o.x + (i >= 4 ? size.width : 0.f);
        const float y = o.y + ((i & 2) ? 0.f : size.height);
        s.localP[i] = xf.a * x + xf.c * y;
        s.localP[i+1] = xf.b * x + xf.d * y;
        s.uv[i] = v->texCoords.u;
        s.uv[i+1] = v->texCoords.v;
        const auto radius = std::hypot(s.localP[i] + xf.tx + s.startCenter[0],
                                       s.localP[i+1] + xf.ty + s.startCenter[1]);
        if (!std::isfinite(radius) || !std::isfinite(s.uv[i]) || !std::isfinite(s.uv[i+1])) return false;
        s.radius = std::max(s.radius, radius);
        i += 2;
    }
    s.liveCenter[0] = ReplayScalar::pack(root.m_positionX);
    s.liveCenter[1] = ReplayScalar::pack(root.m_positionY);
    s.flags |= route;
    if (part.enter || part.exit || areaCombos_.contains(part.combo))
        s.flags |= uint32_t(root.m_varianceIndex) << 21;
    s.latchedEnterMode = part.enter ? 1 + 2 * root.m_enterChannel : 0;
    s.beforeAreaColor = part.exit ? 2 + 2 * root.m_enterChannel : 0;
    if (part.detail) s.flags |= 16384u;
    s.positionOffset[0] = root.m_fadeMargin;
    s.intrinsicOpacity = root.m_opacityMod2 > 0.f ? root.m_opacityMod2 : 1.f;
    s.baseOpacity = glow && root.m_opacityMod > 0.f ? root.m_opacityMod : 1.f;

    s.flags |= (sprite.isOpacityModifyRGB() ? 1u : 0u) |
              ((part.detail ? root.m_isColorSpriteBlack : root.m_isObjectBlack) ? 2u : 0u) |
              ((root.m_isDontFade || root.m_intrinsicDontFade) ? 4u : 0u) |
              (root.m_ignoreFade ? 8u : 0u) |
              (root.m_skipVisibilityCulling ? 128u : 0u);

    if (!glow && !part.fixedColor && (part.dynamic || channels_[part.channel].blend)) {
        s.flags |= 512u;
        if (part.detail) s.flags |= 1024u;
        if (part.detail ? root.m_childColorType == 1 : root.m_colorType > 0) s.flags |= 2048u;
    }
    if (part.fixedColor) {
        const auto rgb = sprite.getColor();
        s.flags |= 16u;
        s.baseColorAndVariance = uint32_t(rgb.r) | (uint32_t(rgb.g) << 8) |
            (uint32_t(rgb.b) << 16) | (uint32_t(sprite.getOpacity()) << 24);
    }
    return std::isfinite(s.startAngle) && std::isfinite(s.positionOffset[0]) &&
           std::isfinite(s.intrinsicOpacity) && std::isfinite(s.baseOpacity);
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

namespace {

void packCornerEdits(CCSprite& sprite, GpuSprite& sp, SpriteClassification& cls) {
    const std::array edits{sprite.getBlVertexMod(), sprite.getBrVertexMod(),
                           sprite.getTrVertexMod(), sprite.getTlVertexMod()};
    const bool rotated = sprite.isTextureRectRotated();
    const float low = rotated ? sprite.m_fTextureLeft : sprite.m_fTextureBottom;
    const float high = rotated ? sprite.m_fTextureRight : sprite.m_fTextureTop;
    std::array<float, 4> weights{};
    bool fractional = false;
    for (size_t i = 0; i < edits.size(); ++i) {
        if (edits[i] == 0.f) continue;
        sp.flags |= kCollapseBottomLeft << i;
        fractional |= edits[i] != 1.f;
        weights[i] = 1.f - edits[i];
        if (i < 2) {
            sp.uv[2 * i + 1] = sprite.m_fTextureTop -
                (sprite.m_fTextureTop - sprite.m_fTextureBottom) * weights[i];
        } else {
            sp.uv[2 * i + !rotated] = low + (high - low) * weights[i];
        }
    }
    if (!fractional) return;

    auto& steps = cls.spriteTreeSteps;
    auto [it, added] = cls.vertexWeights.try_emplace(weights, static_cast<uint32_t>(steps.size()) + 1u);
    if (added) steps.push_back({{weights[0], weights[1], weights[2], weights[3], 0, 0}});
    sp.childTransform[3] = static_cast<float>(it->second);
}

}

template <bool Observe>
void GpuStaticRenderer::ClassificationPass<Observe>::emit() {
    const auto& key = groups.key;
    if (usesScale) ++ctx.stats.promotedScale;
    if (usesArea) {
        ++ctx.stats.promotedArea;
        for (const auto type : kAreaOrder) {
            if ((objectAreaModes & areaModeBit(type)) != 0u) {
                ++ctx.stats.promotedAreaModes[static_cast<size_t>(type)];
            }
        }
    }

    const float cx = static_cast<float>(obj->m_positionX);
    const float cy = static_cast<float>(obj->m_positionY);

    const bool committed = !obj->m_bTransformDirty && !obj->m_bAdditionalTransformDirty;
    const bool glowCommitted = glowSprite && !glowSprite->m_bTransformDirty && !glowSprite->m_bAdditionalTransformDirty;
    const bool detailCommitted = detailSprite && !detailSprite->m_bTransformDirty && !detailSprite->m_bAdditionalTransformDirty;
    const bool preserveCache = ctx.keepNativeDecorations || keepNativeObject || openingMove;
    const auto parentXf = readBuildTransform(obj, preserveCache);
    const auto stockBounds = comboIndex == 0 ? obj->getObjectTextureRect() : CCRect{};
    const auto glowXf = glowSprite ? readBuildTransform(glowSprite, preserveCache) : CCAffineTransform{};
    CCAffineTransform detailTransform{};
    CCAffineTransform detailWorld{};
    CCAffineTransform splitDetailWorld{};
    if (detailSprite) {
        const auto anchor = detailSprite->getAnchorPointInPoints();
        if (splitDetailBatch) {
            const auto pos = obj->getPosition();
            splitDetailWorld = parentXf;
            if (obliqueAxes && !rootSkewed && !detailSkewed) {

                const float rx = -rotationX * 0.01745329238474369f;
                const float ry = -rotationY * 0.01745329238474369f;
                const float sx = obj->getScaleX(), sy = obj->getScaleY();
                splitDetailWorld.tx = pos.x + ((-anchor.x * std::cos(ry)) * sx - (-anchor.y * std::sin(rx)) * sy);
                splitDetailWorld.ty = pos.y + ((-anchor.y * std::cos(rx)) * sy - (anchor.x * std::sin(ry)) * sx);
                if (detailSprite->getBatchNode() && detailSprite->getParent() != obj)
                    splitDetailWorld = readBuildTransform(detailSprite, preserveCache);
            } else {
                splitDetailWorld.tx = pos.x - (parentXf.a * anchor.x + parentXf.c * anchor.y);
                splitDetailWorld.ty = pos.y - (parentXf.b * anchor.x + parentXf.d * anchor.y);
            }
        }
        if (!splitDetailBatch || independentBlend) {
            const auto size = obj->getContentSize();

            if (detailSkewed) {
                const auto shear = skewTangents(detailSprite);
                detailTransform = CCAffineTransformTranslate(
                    CCAffineTransformMake(1.0f, shear.y, shear.x, 1.0f, size.width * 0.5f, size.height * 0.5f),
                    -anchor.x, -anchor.y);
            } else {
                detailTransform = CCAffineTransformMake(1.0f, 0.0f, 0.0f, 1.0f,
                    size.width * 0.5f - anchor.x, size.height * 0.5f - anchor.y);
            }
            detailWorld = CCAffineTransformConcat(detailTransform, parentXf);
        }
    }

    const bool intrinsicFadeOverride = replayAdditiveBlock || additiveBlockEdge;

    const bool areaFadeChannel = intrinsicChannelFade || (exactAreaEdgeFade && hasEnterTriggers && enterChannel < kEnterChannelCount &&
        (ctx.graph.noFadeEnterChannels[enterChannel] || ctx.graph.enterNonTint[enterChannel] ||
         ctx.graph.enterTint[enterChannel]));
    const uint32_t baseFlags =
        ((obj->m_isDontFade || (obj->m_intrinsicDontFade && !intrinsicFadeOverride)) ? 1u : 0u) |
        ((usesEnter || areaFadeChannel) ? (static_cast<uint32_t>(obj->m_enterChannel) + 1u) << 16u : 0u) |
        (usesEnterAffine ? kEnterAffine : 0u) |
        (usesEnter && obj->m_ignoreFade ? kEnterIgnoreFade : 0u) |
        (exactEdgeFade ? kExactEdgeFade : 0u) |
        (usesRotatedScale ? kRotatedScale : 0u) |
        (!obj->m_canRotateFree ? 8u : 0u) |

        (obj->m_isObjectBlack ? 2048u : 0u);
    const bool cachesGlowOpacity = hsvGlow || replayBasicGlow ||

        (glowSprite && (obj->m_colorGroupCount > 0 || ctx.graph.blackCapableChannels[colorID])) ||
        (areaTint && (simpleAreaTintGlow || compositeAreaTintGlow) && blending);
    const int zOrder = (obj->m_zOrder != 0) ? obj->m_zOrder : obj->m_defaultZOrder;

    const auto drawOrder = static_cast<uint32_t>(obj->m_uniqueID);
    if (ctx.cls.entries.empty()) {
        ctx.stats.firstTexPremul = tex->hasPremultipliedAlpha();
    }

    uint32_t subIdx = 0;
    std::vector<CCAffineTransform> treePath;
    auto emitSpriteQuad = [&](CCSprite* spr, const CCAffineTransform& xf, float opacityScale,
                              bool isGlow = false, bool isDetailChild = false, bool splitDetail = false) {

        if (spr->getDontDraw()) return;
        const auto& q = spr->m_sQuad;
        const auto offset = spr->getOffsetPosition();
        const auto size = spr->getTextureRect().size;
        const bool grouped = comboIndex != 0;

        const bool isDetail = spr == detailSprite || isDetailChild;
        const bool blendsIndependently = !isGlow && isDetail && independentBlend;
        const bool attachedBlend = isDynBlend ? detailBlending : blending;
        const bool bothDynamic = splitAdditiveBatch != nullptr;
        auto* additiveRoot = isDynBlend ? blendBatch : targetBatch;
        const bool liftRoot = attachedAdditiveBatch && attachedAdditiveBatch != additiveRoot;
        const bool dualBatch = !isGlow && !blendsIndependently && !splitDetail && isDynBlend;
        auto* primaryBatch = isGlow ? glowBatch : splitDetail ? splitDetailBatch :
            blendsIndependently && attachedAdditiveBatch ? (bothDynamic ? normalBatch : attachedAdditiveBatch) :
            blendsIndependently && isDynBlend ? (attachedBlend ? blendBatch : normalBatch) :
            dualBatch ? normalBatch : targetBatch;
        SpriteQuadInput quad{xf, offset.x, offset.y, offset.x + size.width, offset.y + size.height};
        std::array uv{q.bl.texCoords, q.br.texCoords, q.tr.texCoords, q.tl.texCoords};

        bool didGradientInset = false;
        if (!gradientFrames.empty() && !isGlow && !isDetail &&
            !gameplay && !spr->getUseVertexMod() &&
            !syncedDecoration && !rotatingDecoration) {
            const auto texture = spr->getTexture();
            const auto gradientFrame = std::ranges::find_if(gradientFrames, [&](CCSpriteFrame* frame) {
                return frame->getTexture() == texture && frame->isRotated() == spr->isTextureRectRotated() &&
                    frame->getRect().equals(spr->getTextureRect());
            });
            const ccTex2F alongX{uv[1].u - uv[0].u, uv[1].v - uv[0].v};
            const ccTex2F alongY{uv[3].u - uv[0].u, uv[3].v - uv[0].v};
            const float width = static_cast<float>(texture->getPixelsWide());
            const float height = static_cast<float>(texture->getPixelsHigh());
            const float texelsX = std::abs(alongX.u) * width + std::abs(alongX.v) * height;
            const float texelsY = std::abs(alongY.u) * width + std::abs(alongY.v) * height;
            if (gradientFrame != gradientFrames.end() && texelsX > 1.0f && texelsY > 1.0f) {
                const float insetX = 0.5f / texelsX;
                const float insetY = 0.5f / texelsY;
                for (size_t i = 0; i < uv.size(); ++i) {
                    const float x = i == 0 || i == 3 ? insetX : -insetX;
                    const float y = i < 2 ? insetY : -insetY;
                    uv[i].u += alongX.u * x + alongY.u * y;
                    uv[i].v += alongX.v * x + alongY.v * y;
                }
                didGradientInset = true;
                if (!skewed && !asymmetric && !nativeMotion && !usesScale &&
                    !areaGeometry && !enterChangesGeometry && !audioScale) {
                    ctx.cls.gradientTiles.push_back({static_cast<uint32_t>(ctx.cls.entries.size()), *gradientFrame});
                }
            }
        }

        if (!isGlow && !didGradientInset && !atlasBleedInsets.empty() && !spr->getUseVertexMod()) {
            if (auto* texture = spr->getTexture()) {
                const auto rr = spr->getTextureRect();
                const BleedKey bk{texture, spr->isTextureRectRotated(),
                                  static_cast<int>(std::lround(rr.origin.x * 4.f)),
                                  static_cast<int>(std::lround(rr.origin.y * 4.f)),
                                  static_cast<int>(std::lround(rr.size.width * 4.f)),
                                  static_cast<int>(std::lround(rr.size.height * 4.f))};
                if (const auto found = atlasBleedInsets.find(bk); found != atlasBleedInsets.end()) {
                    const float invW = 1.0f / static_cast<float>(texture->getPixelsWide());
                    const float invH = 1.0f / static_cast<float>(texture->getPixelsHigh());
                    float minU = uv[0].u, maxU = uv[0].u, minV = uv[0].v, maxV = uv[0].v;
                    for (const auto& t : uv) {
                        minU = std::min(minU, t.u); maxU = std::max(maxU, t.u);
                        minV = std::min(minV, t.v); maxV = std::max(maxV, t.v);
                    }
                    const float epsU = invW * 0.25f, epsV = invH * 0.25f;
                    for (auto& t : uv) {
                        if (t.u <= minU + epsU) t.u += found->second[0] * invW;
                        else if (t.u >= maxU - epsU) t.u -= found->second[2] * invW;
                        if (t.v <= minV + epsV) t.v += found->second[1] * invH;
                        else if (t.v >= maxV - epsV) t.v -= found->second[3] * invH;
                    }
                }
            }
        }

        if (isGlow && !glowSeamInsets.empty() && !spr->getUseVertexMod()) {
            const auto texture = spr->getTexture();
            const auto found = std::ranges::find_if(glowSeamInsets, [&](const auto& g) {
                return g.texture == texture && g.rotated == spr->isTextureRectRotated() &&
                    g.rect.equals(spr->getTextureRect());
            });
            if (found != glowSeamInsets.end() && texture) {
                const float texW = static_cast<float>(texture->getPixelsWide());
                const float texH = static_cast<float>(texture->getPixelsHigh());
                const float invW = 1.0f / texW;
                const float invH = 1.0f / texH;
                float minU = uv[0].u, maxU = uv[0].u, minV = uv[0].v, maxV = uv[0].v;
                for (const auto& t : uv) {
                    minU = std::min(minU, t.u); maxU = std::max(maxU, t.u);
                    minV = std::min(minV, t.v); maxV = std::max(maxV, t.v);
                }
                const float epsU = invW * 0.25f, epsV = invH * 0.25f;

                const auto edgeTrim = [&](const ccTex2F& a, const ccTex2F& b) -> float {
                    if (a.u <= minU + epsU && b.u <= minU + epsU) return found->geomTrims[0];
                    if (a.u >= maxU - epsU && b.u >= maxU - epsU) return found->geomTrims[2];
                    if (a.v <= minV + epsV && b.v <= minV + epsV) return found->geomTrims[1];
                    if (a.v >= maxV - epsV && b.v >= maxV - epsV) return found->geomTrims[3];
                    return 0.f;
                };
                const float texelsX = std::abs(uv[1].u - uv[0].u) * texW + std::abs(uv[1].v - uv[0].v) * texH;
                const float texelsY = std::abs(uv[3].u - uv[0].u) * texW + std::abs(uv[3].v - uv[0].v) * texH;
                if (texelsX > 4.f && texelsY > 4.f) {
                    const float ptPerTexelX = (quad.right - quad.left) / texelsX;
                    const float ptPerTexelY = (quad.top - quad.bottom) / texelsY;
                    quad.left   += edgeTrim(uv[0], uv[3]) * ptPerTexelX;
                    quad.right  -= edgeTrim(uv[1], uv[2]) * ptPerTexelX;
                    quad.bottom += edgeTrim(uv[0], uv[1]) * ptPerTexelY;
                    quad.top    -= edgeTrim(uv[3], uv[2]) * ptPerTexelY;
                }
                for (auto& t : uv) {
                    if (t.u <= minU + epsU) t.u += found->uvInsets[0] * invW;
                    else if (t.u >= maxU - epsU) t.u -= found->uvInsets[2] * invW;
                    if (t.v <= minV + epsV) t.v += found->uvInsets[1] * invH;
                    else if (t.v >= maxV - epsV) t.v -= found->uvInsets[3] * invH;
                }
            }
        }
        const auto quadIndex = static_cast<uint32_t>(ctx.cls.quadInputs.size());
        ctx.cls.quadInputs.push_back(quad);
        const auto firstEntry = ctx.cls.entries.size();
        auto& entry = ctx.cls.entries.emplace_back(primaryBatch, isGlow ? kGlowZOrder : zOrder, drawOrder,
                                           subIdx++, obj->m_objectID, quadIndex);
        entry.sourceObject = obj;
        if (splitDetail) {
            entry.splitRoot = obj;

            entry.resetDetailAffine = obj->m_isUIObject || (syncedDetail && spr == syncedDetail) ||
                (detailHasTree && detailSprite->getDontDraw());
        }
        auto& sp = entry.sprite;
        for (size_t i = 0; i < uv.size(); ++i) {
            sp.uv[i * 2] = uv[i].u;
            sp.uv[i * 2 + 1] = uv[i].v;
        }

        sp.startCenter[0] = cx;
        sp.startCenter[1] = cy;
        sp.comboIndex = comboIndex;
        sp.flags = isDetail ? (baseFlags & ~2048u) | kDetailSprite |
            (obj->m_isColorSpriteBlack && !blackChildren ? 2048u : 0u) : baseFlags;
        if (!grouped) {

            sp.liveCenter[0] = obj->m_positionX;
            sp.liveCenter[1] = obj->m_positionY;
            sp.stockTextureSize[0] = stockBounds.size.width;
            sp.stockTextureSize[1] = stockBounds.size.height;
            sp.stockUnrotatedSize[0] = stockBounds.origin.x;
            sp.stockUnrotatedSize[1] = stockBounds.origin.y;
            if (obj->m_skipVisibilityCulling) sp.flags |= 256u;
        }
        if ((detailSprite || rootVertexMod || detachedLayout) && spr->getUseVertexMod())
            packCornerEdits(*spr, sp, ctx.cls);
        const bool heldEnterPose = pendingHeldFrame && transfersHeldEnter;
        if (renderer.replayTransforms_ && (obj->m_isUIObject || grouped || usesEnterAffine || audioScale || rotatingDecoration ||
                                  syncedDecoration || heldEnterPose || (ctx.graph.hasMirrorPortals && (asymmetric || spr != obj || rotationX != 0.0f)))) {
            sp.flags |= 16u | (obj->m_tempOffsetXRelated ? 32u : 0u);
            sp.liveCenter[0] = obj->m_positionX;
            sp.liveCenter[1] = obj->m_positionY;
            sp.positionOffset[0] = obj->m_positionXOffset;
            sp.positionOffset[1] = obj->m_positionYOffset;
            sp.startAngle = rotationX;
            sp.liveAngle = sp.startAngle;
            sp.rotationOffset[0] = obj->m_unk2A8;
            sp.rotationOffset[1] = obj->m_unk2B0;
            auto* transformRoot = isGlow ? glowSprite : splitDetail ? detailSprite : obj;
            const auto child = spr == transformRoot || !treePath.empty() ? CCAffineTransform{} :
                isDetail ? detailTransform : readBuildTransform(spr, preserveCache);

            const bool independentAxisAngles = ctx.allowScale && (!usesScale || extendedScale);
            if ((sp.startAngle == rotationY || independentAxisAngles) &&
                (!skewed || usesExactSkew) && !obj->isIgnoreAnchorPointForPosition()) {
                sp.flags |= 64u | (obj->m_skipVisibilityCulling ? 256u : 0u) | (obj->m_useObjectRect ? 512u : 0u);
                if (obj->m_useObjectRect && !obj->m_isMirroredByScale && (usesScale || areaScale)) {
                    renderer.signedCustomBounds_ = true;
                }
                if (rotatingDecoration && isDetail) {
                    sp.flags |= 128u;
                } else if (!treePath.empty() || (spr != transformRoot && (sp.childTransform[3] != 0.f ||
                    (journalAreaScale && linkedArea && usesScale && (child.b != 0.f || child.c != 0.f))))) {
                    sp.flags |= kAffineChild;
                    sp.childTransform[0] = static_cast<float>(ctx.cls.spriteTreeSteps.size());
                    sp.childTransform[1] = treePath.empty() ? 1.f : static_cast<float>(treePath.size());
                    if (treePath.empty()) ctx.cls.spriteTreeSteps.push_back({child});
                    for (const auto& step : treePath) ctx.cls.spriteTreeSteps.push_back({step});
                } else if (spr != transformRoot) {
                    sp.flags |= 128u;
                    sp.childTransform[0] = child.a;
                    sp.childTransform[1] = child.d;
                    sp.childTransform[2] = child.tx;
                    sp.childTransform[3] = child.ty;
                    if (child.b != 0.0f || child.c != 0.0f) {
                        sp.flags |= kAffineChild;
                        sp.childCross[0] = child.b;
                        sp.childCross[1] = child.c;
                    }
                }
                if (sp.startAngle != rotationY || usesRotatedScale || linkedTargets || sampleNativePose) {
                    sp.flags |= 8192u;
                    sp.boundsFactorOrAngles[0] = rotationY;
                    sp.boundsFactorOrAngles[1] = rotationY;
                }
                if (usesEnterAffine) sp.positionOffset[1] = ctx.graph.enterRotate[enterChannel] ? 1.0f : 0.0f;
                const auto anchor = transformRoot->getAnchorPointInPoints();
                sp.startCenter[0] = anchor.x;
                sp.startCenter[1] = anchor.y;
                const bool changesScale = usesScale || areaScale;

                const bool transientScale = audioScale || (usesEnter && (
                    ctx.graph.enterScale[enterChannel] ||
                    (replaysClassicGeometry && ctx.graph.classicEnterScale[enterChannel])));
                sp.scale[0] = changesScale ? obj->m_scaleX :
                    transientScale ? (obj->m_isFlipX ? -obj->m_scaleX : obj->m_scaleX) : obj->getScaleX();
                sp.scale[1] = changesScale ? obj->m_scaleY :
                    transientScale ? (obj->m_isFlipY ? -obj->m_scaleY : obj->m_scaleY) : obj->getScaleY();
                if (usesScale) sp.flags |= 1024u;
                const bool attachedAreaDetail = splitDetail && usesArea &&
                    (objectAreaModes & areaModeBit(GJAreaActionType::Fade)) != 0u &&
                    detailSprite->getParent() == splitDetailBatch;
                auto* cachedRoot = attachedAreaDetail ? detailSprite : static_cast<CCSprite*>(obj);
                sp.cachedScale[0] = cachedRoot->getScaleX();
                sp.cachedScale[1] = cachedRoot->getScaleY();
                const auto& position = cachedRoot->getPosition();
                sp.cachedPosition[0] = position.x;
                sp.cachedPosition[1] = position.y;
                const auto cachedTransform = attachedAreaDetail ? readBuildTransform(cachedRoot, preserveCache) : isGlow ? glowXf :
                    splitDetail ? splitDetailWorld : parentXf;
                sp.cachedTranslation[0] = cachedTransform.tx;
                sp.cachedTranslation[1] = cachedTransform.ty;
                const bool cachedCommitted = attachedAreaDetail ? detailCommitted : isGlow ? glowCommitted :
                    splitDetail ? detailCommitted : committed;
                const bool reuseInactive = committed && !obj->m_isActivated && !isGlow && !splitDetail &&
                    obj->getRotationX() == rotationX && obj->getRotationY() == rotationY;
                sp.cachedAngle = ((obj->m_isActivated && cachedCommitted) || reuseInactive) && !(usesExactSkew && splitDetail) &&
                    !(isDetail && independentBlend && (detailSprite->getParent() == obj) == splitDetail)
                    ? sp.startAngle : std::numeric_limits<float>::quiet_NaN();

                if (openingMove || reuseInactive) {
                    if (obj->m_bTransformDirty) sp.cachedAngle = std::numeric_limits<float>::quiet_NaN();
                    else {
                        sp.cachedPosition[0] = obj->m_fTransformX;
                        sp.cachedPosition[1] = obj->m_fTransformY;
                        sp.cachedTranslation[0] = obj->m_sTransform.tx;
                        sp.cachedTranslation[1] = obj->m_sTransform.ty;
                    }
                }
                if (!pendingBounds) {
                    const auto bounds = obj->getObjectTextureRect();
                    sp.stockTextureSize[0] = bounds.size.width;
                    sp.stockTextureSize[1] = bounds.size.height;
                }
                const auto size = obj->m_hasContentSize ? obj->m_contentSize : obj->getContentSize();
                sp.stockUnrotatedSize[0] = usesScale || areaScale ? size.width : size.width * std::abs(obj->m_scaleX);
                sp.stockUnrotatedSize[1] = usesScale || areaScale ? size.height : size.height * std::abs(obj->m_scaleY);

                if (journalAreaScale && !customBounds) {
                    sp.stockTextureSize[0] = sp.scale[0];
                    sp.stockTextureSize[1] = sp.scale[1];
                }
                if (customBounds && (usesScale || areaScale || replaysCenteredRotatingBounds || enterRotatingBounds)) {
                    sp.stockUnrotatedSize[0] = obj->m_width;
                    sp.stockUnrotatedSize[1] = obj->m_height;
                    sp.stockTextureSize[0] = obj->m_spriteWidthScale;
                    sp.stockTextureSize[1] = obj->m_spriteHeightScale;
                }
                if (fixedRotationBounds || fixedAreaBounds || fixedOffsetBounds) {
                    const auto origin = obj->getObjectTextureRect().origin;
                    sp.stockUnrotatedSize[0] = origin.x;
                    sp.stockUnrotatedSize[1] = origin.y;
                }
                sp.localP[0] = quad.left; sp.localP[1] = quad.bottom;
                sp.localP[2] = quad.right; sp.localP[3] = quad.bottom;
                sp.localP[4] = quad.top;
                const bool areaAxes = areaRotate || tracksAreaVisits;
                sp.localP[5] = areaAxes ? obj->m_startRotationY : rotationY;
                if (areaAxes) {
                    sp.startAngle = obj->m_startRotationX;
                    sp.rotationOffset[0] = obj->m_rotationXOffset - obj->m_unk2A8;
                    sp.rotationOffset[1] = obj->m_rotationYOffset - obj->m_unk2B0;
                }
                if (usesExactSkew) {
                    const auto shear = skewTangents(transformRoot);
                    sp.localP[6] = shear.x;
                    sp.localP[7] = shear.y;
                } else {
                    sp.localP[6] = 0.0f;
                    sp.localP[7] = 0.0f;
                }

                if (audioScale && !obj->m_customAudioScale)
                    sp.localP[3] = obj->m_classType == GameObjectClassType::Effect ? -1.0f : 0.0f;
                if (audioScale && obj->m_customAudioScale) {
                    const float low = obj->m_minAudioScale, high = obj->m_maxAudioScale;
                    if (ctx.cls.allowSpriteTrees) {

                        const auto key = std::bit_cast<uint64_t>(std::array{low, high});
                        auto& steps = ctx.cls.spriteTreeSteps;
                        auto [it, added] = ctx.cls.audioRanges.try_emplace(key, static_cast<uint32_t>(steps.size()));
                        if (added) steps.push_back({{low, high, 0, 0, 0, 0}});
                        sp.localP[3] = static_cast<float>(it->second);
                    } else {
                        sp.localP[6] = low;
                        sp.localP[7] = high;
                    }
                }
                if (fixedRotationBounds || fixedAreaBounds || fixedOffsetBounds) {
                    sp.radius = kFixedCustomBounds;
                    if ((fixedAreaBounds || fixedOffsetBounds) && hasGroup(Moves)) {

                        sp.radius = kInitialCustomBounds;
                        renderer.movingAreaOrigin_ = true;
                    }
                } else if (replaysCenteredRotatingBounds || enterRotatingBounds) {
                    sp.radius = obj->m_isRotationAligned ? kCenteredRotatingAlignedBounds : kCenteredRotatingBounds;
                } else if (customBounds && (usesScale || areaScale)) {
                    sp.radius = obj->m_isRotationAligned ? 1.0f : 0.0f;
                    if (pendingBounds) {
                        sp.radius = usesOrientedBounds ? kPendingOrientedBounds :
                            (obj->m_isRotationAligned ? kPendingOffsetAlignedBounds : kPendingOffsetBounds);
                    } else if (usesOffsetBounds || usesOrientedBounds) {

                        const auto cachedOffset = offsetBounds ? obj->m_boxOffset : CCPoint{};
                        sp.radius = usesOrientedBounds ? kOrientedBounds :
                            (obj->m_isRotationAligned ? kOffsetAlignedBounds : kOffsetBounds);
                        sp.childCross[0] = cachedOffset.x;
                        sp.childCross[1] = cachedOffset.y;
                    }
                } else entry.boundsRadius = true;
                if (journalPosition && !linkedArea && !usesEnter && !exactEdgeFade &&
                    !usesScale && !areaScale && !rotatingDecoration && !syncedDecoration &&
                    (geometryModes & areaModeBit(GJAreaActionType::Move))) {
                    renderer.retainedAreaRects_ = true;
                    entry.boundsRadius = false;
                    sp.radius = kRetainedAreaRect - (replaysCenteredRotatingBounds ?
                        (obj->m_isRotationAligned ? 2.0f : 1.0f) : 0.0f);
                    sp.positionOffset[0] = std::numeric_limits<float>::quiet_NaN();
                }

                if (journalPosition && journalAreaScale && !linkedArea && !usesScale && !rotates &&
                    !areaRotate && !nativeMotion && !ctx.graph.hasMirrorPortals &&
                    (!(rotatingDecoration || syncedDecoration) || animationUsesReplayAxes) &&
                    (!customBounds || (!usesOffsetBounds && !usesOrientedBounds && !pendingBounds &&
                        sp.stockTextureSize[0] == 1.f && sp.stockTextureSize[1] == 1.f)) &&
                    (!usesEnter || !ctx.graph.enterRotate[enterChannel]) &&
                    (geometryModes & areaModeBit(GJAreaActionType::Move))) {
                    renderer.retainedAreaRects_ = true;
                    sp.stockTextureSize[0] = sp.scale[0];
                    sp.stockTextureSize[1] = sp.scale[1];
                    sp.positionOffset[1] = std::numeric_limits<float>::quiet_NaN();
                    sp.rotationOffset[0] = std::numeric_limits<float>::quiet_NaN();
                }
                if (rotatingDecoration && spr != transformRoot && (!isGlow || rotatesGlowChildren)) {
                    entry.boundsRadius = false;
                    const bool attached = isDetail && !splitDetail;
                    auto* rotor = attached ? detailSprite : spr;
                    const auto size = obj->getContentSize();
                    const auto position = attached ? CCPoint{size.width * .5f, size.height * .5f} : rotor->getPosition();
                    const auto childAnchor = rotor->getAnchorPointInPoints();
                    if (attached) {

                        ctx.cls.rotatingDetail = true;
                        sp.flags |= kAffineChild;
                        sp.localP[3] = static_cast<float>(ctx.cls.spriteTreeSteps.size());
                        ctx.cls.spriteTreeSteps.push_back({treePath.back()});
                    }
                    sp.radius = fixedRotationBounds ? kRotatingChildWithFixedBounds :
                        animationUsesReplayAxes ? kRotatingChildWithReplayAxes : kRotatingDecorationChild;
                    sp.childTransform[0] = attached ? 1.f : rotor->getScaleX();
                    sp.childTransform[1] = attached ? 1.f : rotor->getScaleY();
                    sp.childTransform[2] = position.x;
                    sp.childTransform[3] = position.y;
                    sp.childCross[0] = childAnchor.x;
                    sp.childCross[1] = childAnchor.y;
                    const auto tag = static_cast<float>(rotor->getTag());
                    const float angle = attached && rotor->getParent() != obj ? 0.f : rotor->getRotationX();
                    if (animationUsesReplayAxes) {
                        sp.localP[animationClockSlot(sp, journalAreaScale, audioScale)] = static_cast<float>(renderer.initialAnimationState_.size());
                        renderer.initialAnimationState_.insert(renderer.initialAnimationState_.end(), {
                            std::bit_cast<uint32_t>(tag), std::bit_cast<uint32_t>(angle),
                            std::bit_cast<uint32_t>(rotatingDecoration->m_rotationAnimationSpeed),
                            std::bit_cast<uint32_t>(rotatingDecoration->m_rotationDelta),
                        });
                    } else {
                        sp.boundsFactorOrAngles[0] = tag;
                        sp.boundsFactorOrAngles[1] = angle;
                        sp.rotationOffset[0] = rotatingDecoration->m_rotationAnimationSpeed;
                        sp.rotationOffset[1] = rotatingDecoration->m_rotationDelta;
                    }
                }
                const bool dropLeaf = syncedDecoration && obj->m_objectID == 1858 && spr != obj && !isGlow;
                const auto frameStart = spr == syncedMain ? syncedMainFrames : spr == syncedDetail ? syncedDetailFrames :
                    dropLeaf ? syncedChildFrames[spr->getTag() - 2] : std::nullopt;
                if (frameStart) {
                    entry.boundsRadius = false;
                    sp.radius = animationUsesReplayAxes ? kSyncedSpriteWithReplayAxes : kSyncedAtlasSprite;
                    const bool reverse = syncedDecoration->m_animationShouldUseSpeed && syncedDecoration->m_animationSpeed < 0.0f;
                    const int count = syncedDecoration->m_frames;
                    const int current = std::clamp(syncedDecoration->m_maybeAnimationVariableXInt, 0, count);

                    const auto initialFrame = current ? 1 + (current - 1 + count - syncedOffset) % count : 0;
                    const auto frameState = (static_cast<uint32_t>(syncedDecoration->m_frames) << 16u) | initialFrame |
                        (reverse ? 1u << 31u : 0u);

                    if (animationUsesReplayAxes) {

                        sp.localP[animationClockSlot(sp, journalAreaScale, audioScale)] = static_cast<float>(renderer.initialAnimationState_.size());
                        renderer.initialAnimationState_.insert(renderer.initialAnimationState_.end(), {
                            syncedOpacityIndex, *frameStart, frameState,
                            std::bit_cast<uint32_t>(syncedDecoration->m_animationRandomizedStartValue),
                            std::bit_cast<uint32_t>(syncedDecoration->m_frameTime),
                        });
                    } else {
                        sp.localP[6] = static_cast<float>(syncedOpacityIndex);
                        sp.boundsFactorOrAngles[0] = static_cast<float>(*frameStart);
                        sp.boundsFactorOrAngles[1] = std::bit_cast<float>(frameState);
                        sp.rotationOffset[0] = std::bit_cast<float>(syncedDecoration->m_animationRandomizedStartValue);
                        sp.rotationOffset[1] = syncedDecoration->m_frameTime;
                    }
                }
            }
        }

        if (usesEnterAffine || exactEdgeFade) sp.positionOffset[0] = obj->m_fadeMargin;
        if (exactAreaEdgeFade && directAreaEdgeFade && areaRotate) sp.positionOffset[1] = 1.0f;
        if (usesEnter || exactEdgeFade) {
            if (obj->m_enterType != -1) {
                sp.flags |= kEnterRightSide;
                sp.latchedEnterMode = obj->m_enterType;
            } else if (obj->m_exitType != -1) {
                sp.flags |= kEnterLeftSide;
                sp.latchedEnterMode = obj->m_exitType;
            }
            if (replaysClassicGeometry) {
                const int mode = sp.latchedEnterMode;
                const float angle = obj->m_unk3D8;
                if ((mode == -9 && angle == 135.0f) || (mode == -10 && angle == -135.0f) ||
                    (mode == -12 && angle == 180.0f) || (mode == -13 && angle == 360.0f)) {
                    sp.latchedEnterMode = -mode;
                }
                if (obj->m_isActivated && !obj->m_unk3E8) sp.latchedEnterMode += kClassicScaleSettled;
            }
        }
        sp.colorChannel = isDetail ? detailSlot : colorSlot;

        if (syncedDecoration && obj->m_objectID == 1858 && spr != obj && !isGlow && spr->getTag() == 2)
            sp.colorChannel = resolveHsvSlot(colorSlot, cchsv(0.f, .65f, .15f, false, true));
        if (pendingHeldFrame) {
            entry.pendingHeldObject = pendingHeldFrame;
            entry.pendingHeldSprite = spr;
        }

        const bool independentColor = treePath.size() > (isDetail && !splitDetail ? 2u : 1u);
        if (independentColor || (isGlow && obj->m_cantColorGlow)) {
            const auto rgb = (independentColor ? spr : glowSprite)->getColor();
            sp.colorChannel = kFixedSpriteColor | packColor(rgb);
        } else if (isGlow && obj->m_customGlowColor) {
            sp.colorChannel = obj->m_glowColorIsLBG ? kLightBackgroundGlowColor : kBackgroundGlowColor;
        }

        sp.intrinsicOpacity = obj->m_opacityMod2 > 0.0f ? obj->m_opacityMod2 : 1.0f;
        if (renderer.cullDeco_ && !gameplay) sp.intrinsicOpacity = -sp.intrinsicOpacity;
        sp.baseOpacity = independentColor ? -static_cast<float>(spr->getOpacity()) - 1.0f : opacityScale;
        sp.baseColorAndVariance = static_cast<uint32_t>(isDetail ? detailColorID : colorID);
        const auto blendChannel = isDetail && independentBlend && isDynBlend ? colorID : sp.baseColorAndVariance;
        sp.blendAndOpacity = blendChannel << kSpriteBlendShift;
        if (enterResetsAngle) sp.blendAndOpacity |= kSpriteEnterResetsAngle;

        const bool movingDetail = splitDetail && !usesArea && !rotates && !usesScale &&
            !nativeMotion && !audioScale && hasGroup(MovesEased);
        const bool toggledEnterDetail = splitDetail && usesEnter && hasGroup(Toggles);
        if (rebuildPivotAffine || movingDetail || toggledEnterDetail) sp.blendAndOpacity |= kSpriteRebuildOnActivation;
        if (journalAreaScale) sp.blendAndOpacity |= kSpriteJournalAreaScale;
        if (journalAreaRotate) sp.blendAndOpacity |= kSpriteJournalAreaRotate;

        const bool maskChild = blackChildren && spr != obj && !isDetail;
        if (isGlow && replayBasicGlow && obj->m_customGlowColor) {
            sp.baseOpacity = obj->m_opacityMod;
        } else if (maskChild || (isGlow && (cachesGlowOpacity || (extendedGlowOpacity && !independentColor)))) {
            if (maskChild) ctx.cls.blackChildOpacity = true;
            sp.baseOpacity = maskChild ? obj->m_blackChildOpacity : obj->m_opacityMod;
            sp.baseColorAndVariance |= kSpriteCachesGlowOpacity;
            sp.blendAndOpacity |= obj->getOpacity() | (static_cast<uint32_t>(spr->getOpacity()) << 8u) |
                (static_cast<uint32_t>(std::clamp<int>(obj->m_colorType, 0, 2)) << 16u);
        }
        const int spriteChannel = isDetail ? detailColorID : colorID;
        const auto* spriteColor = isDetail ? detailColor : obj->m_baseColor;
        const bool syncedOpacity = syncedDecoration && (spr == syncedMain || spr == syncedDetail ||
            (obj->m_objectID == 1858 && !isGlow));
        const bool tracksBlackOpacity = (syncedOpacity && canBlend) || (replayBlackBasicEnter && !isGlow) ||
            (renderer.shaderLevel_ &&
            !isGlow && canBlend &&
            (obj->m_colorGroupCount > 0 || ctx.graph.blackCapableChannels[spriteChannel] || obj->m_isObjectBlack ||
             areaTint || (spriteColor && spriteColor->m_usesHSV) || exactEdgeFade));
        if (!maskChild && (tracksBlackOpacity || (spr == obj && exactEdgeFade && additiveShaderFade))) {
            sp.baseColorAndVariance |= kSpriteTracksBlackOpacity;
            if (!tracksBlackOpacity) sp.baseColorAndVariance |= kSpriteLegacyBlackFade;
            sp.blendAndOpacity |= std::clamp<int>(isDetail ? obj->m_childColorType : obj->m_colorType, 0, 2);
        }

        if (ownKeyframeAxes) sp.colorChannel |= kOwnKeyframeAxes;
        if (journalAreaScale && (linkedArea || (journalPosition && areaRotate))) {
            sp.colorChannel |= kLinkedScaleAxes;
            if (!linkedArea || mixedAreaGeometry) renderer.jointAreaAxes_ = true;
        }
        if (pendingHeldFrame) sp.colorChannel |= kPendingHeldFrame;
        if (usesEnter && replaysClassicGeometry) sp.baseColorAndVariance |= kSpriteClassicEnter;
        if (toggledShaderPivot) sp.baseColorAndVariance |= kSpriteRetainScaleAxes;
        if (obj->m_isUIObject) sp.flags |= kScreenSpace;
        if (audioScale) {
            sp.baseColorAndVariance |= kSpriteAudioScale;
            if (obj->m_customAudioScale) sp.baseColorAndVariance |= kSpriteCustomAudioScale;
        }

        if (areaFadeChannel) sp.beforeAreaColor = static_cast<uint32_t>(obj->m_areaOpacityRelated) << 24u;
        if (obj->m_isActivated && (sp.flags & 64u) != 0u) {
            sp.baseColorAndVariance |= kSpriteWasActive;
            sp.cachedColor = std::bit_cast<uint32_t>(q.tl.colors);
            if ((objectAreaModes & areaModeBit(GJAreaActionType::Fade)) != 0u) {
                const auto color = spr->getColor();
                sp.beforeAreaColor = color.r | (static_cast<uint32_t>(color.g) << 8u) |
                    (static_cast<uint32_t>(color.b) << 16u) | (static_cast<uint32_t>(obj->m_areaOpacityRelated) << 24u);
            }
        }
        if ((sp.flags & 64u) != 0u && (usesScale || areaScale)) {
            if (obj->m_isFlipX) sp.baseColorAndVariance |= kSpriteFlipX;
            if (obj->m_isFlipY) sp.baseColorAndVariance |= kSpriteFlipY;
        }
        if (usesAreaVariance || (usesEnter && usesEnterVariance)) sp.baseColorAndVariance |= static_cast<uint32_t>(obj->m_varianceIndex) << kSpriteColorBits;
        if (independentColor ? spr->getOpacity() == 0 : opacityScale <= 0.0f) ++ctx.stats.zeroBaseOp;

        auto predicate = [&](GpuSprite& copy, uint32_t expected) {
            copy.flags = (copy.flags & ~6u) | 6u;
            copy.blendAndOpacity |= (static_cast<uint32_t>(detailColorID) << 2u) | (expected << 13u);
        };
        auto duplicate = [&](CCSpriteBatchNode* batch) -> GpuSprite& {
            auto& copy = ctx.cls.entries.emplace_back(batch, zOrder, drawOrder, subIdx++, obj->m_objectID, quadIndex);
            const auto& source = ctx.cls.entries[firstEntry];
            copy.sprite = source.sprite;
            copy.boundsRadius = source.boundsRadius;
            copy.sourceObject = source.sourceObject;
            copy.splitRoot = source.splitRoot;
            copy.duplicateQuad = true;
            return copy.sprite;
        };
        if (blendsIndependently && bothDynamic) {
            auto* secondBatch = splitDetail ? splitAdditiveBatch : attachedAdditiveBatch;
            auto& second = duplicate(secondBatch);
            auto& first = ctx.cls.entries[firstEntry].sprite;
            predicate(first, splitDetail ? 1u : 0u);
            predicate(second, splitDetail ? 2u : 3u);
            const bool wrongPose = (detailSprite->getParent() == obj) == splitDetail;
            if (wrongPose || spr->getBatchNode() != primaryBatch) first.cachedColor = 0;
            if (wrongPose || spr->getBatchNode() != secondBatch) second.cachedColor = 0;
        } else if (!isGlow && !isDetail && liftRoot) {

            const size_t liftedIndex = dualBatch ? ctx.cls.entries.size() : firstEntry;
            if (dualBatch) duplicate(additiveRoot);
            auto& attached = duplicate(attachedAdditiveBatch);
            auto& lifted = ctx.cls.entries[liftedIndex].sprite;
            if (dualBatch) {
                auto& normal = ctx.cls.entries[firstEntry].sprite;
                normal.flags |= 1u << 1;
                if (spr->getBatchNode() != normalBatch) normal.cachedColor = 0;
            }
            predicate(lifted, 1u);
            predicate(attached, 3u);
            if (spr->getBatchNode() != additiveRoot) lifted.cachedColor = 0;
            if (spr->getBatchNode() != attachedAdditiveBatch) attached.cachedColor = 0;
        } else if (blendsIndependently) {
            const bool requiresAdditive = splitDetail != attachedBlend;
            sp.flags |= (requiresAdditive ? 2u : 1u) << 1;
            if (spr->getBatchNode() != primaryBatch || (detailSprite->getParent() == obj) == splitDetail) sp.cachedColor = 0u;
        } else if (dualBatch) {
            auto& additive = duplicate(blendBatch);
            auto& normal = ctx.cls.entries[firstEntry].sprite;
            additive.flags |= 2u << 1;
            normal.flags |= 1u << 1;

            if (dynamicAdditiveBlock) normal.flags |= 1u;
            auto* spriteBatch = spr->getBatchNode();
            if (spriteBatch != normalBatch) normal.cachedColor = 0u;
            if (spriteBatch != blendBatch) additive.cachedColor = 0u;
        }
    };

    auto emitTree = [&](auto&& self, CCSprite* sprite, const CCAffineTransform& world,
                        const std::vector<SpriteTree>& tree, bool isGlow, bool splitDetail = false, bool main = false) -> void {
        auto child = tree.begin();
        auto emitChild = [&](const SpriteTree& node) {
            const auto local = readBuildTransform(node.sprite, preserveCache);
            treePath.push_back(local);
            self(self, node.sprite, CCAffineTransformConcat(local, world), node.children, isGlow, splitDetail, main);
            treePath.pop_back();
        };
        for (; child != tree.end() && child->sprite->getZOrder() < 0; ++child) emitChild(*child);
        emitSpriteQuad(sprite, world, 1.0f, isGlow, !isGlow && !main, splitDetail);
        for (; child != tree.end(); ++child) emitChild(*child);
    };
    const auto firstSpriteEntry = ctx.cls.entries.size();

    auto mainChildOpacity = [&](CCSprite* child) {
        if (child->getOpacity() == obj->getOpacity()) return 1.0f;
        return static_cast<float>(child->getOpacity()) / 255.0f;
    };
    auto emitMainChild = [&](CCSprite* child) {
        if (!child->isVisible()) return;
        const auto local = readBuildTransform(child, preserveCache);
        const auto world = CCAffineTransformConcat(local, parentXf);
        if (child->getChildrenCount() > 0) {
            treePath.push_back(local);
            emitTree(emitTree, child, world, mainTree.at(child), false, false, true);
            treePath.pop_back();
        } else if (obj->m_isUIObject && usesScale && ctx.cls.allowSpriteTrees && (local.b != 0.0f || local.c != 0.0f)) {

            treePath.push_back(local);
            emitSpriteQuad(child, world, mainChildOpacity(child));
            treePath.pop_back();
        } else {
            emitSpriteQuad(child, world, mainChildOpacity(child));
        }
    };
    auto emitMain = [&] {
        if (childSprites.size() > 1) {
            std::stable_sort(childSprites.begin(), childSprites.end(), [](CCSprite* a, CCSprite* b) {
                return a->getZOrder() < b->getZOrder();
            });
        }
        for (CCSprite* child : childSprites) {
            if (child->getZOrder() >= 0) break;
            emitMainChild(child);
        }
        emitSpriteQuad(obj, parentXf, 1.0f);
        for (CCSprite* child : childSprites) {
            if (child->getZOrder() < 0) continue;
            emitMainChild(child);
        }
    };
    if (detailSprite) {
        auto emitDetail = [&] {
            if (!splitDetailBatch || independentBlend) {
                if (detailHasTree) {
                    treePath.push_back(detailTransform);
                    emitTree(emitTree, detailSprite, detailWorld, detailTree, false);
                    treePath.pop_back();
                } else {
                    emitSpriteQuad(detailSprite, detailWorld, 1.0f);
                }
            }
            if (splitDetailBatch) {
                emitTree(emitTree, detailSprite, splitDetailWorld, detailTree, false, true);
            }
        };
        if (!obj->m_colorZLayerRelated) emitDetail();
        emitMain();
        if (obj->m_colorZLayerRelated) emitDetail();
    } else {
        emitMain();
    }
    if (subIdx != 0) {
        ctx.cls.usedCombos.resize(renderer.comboCpu_.size());
        ctx.cls.usedCombos[comboIndex] = 1;
        ctx.stats.promotedGroupFollow += hasGroup(Follows);
        ctx.stats.promotedSharedMotion += sharedMotion;
        ctx.stats.promotedFollowY += sampleFollowY;
        ctx.stats.promotedKeyframe += replayKeyframe;
        ctx.stats.promotedKeyframeEnter += keyframeEnterReplay;
        ctx.stats.promotedDynamicRotate += sampleNativePose;
        ctx.stats.sampledAreaAffines += sampleAreaAffine;
        ctx.stats.promotedCompositeBasicGlow += replayBasicGlow && attachedBasicGlowDetail;
        if (sharedMotion) {
            ctx.cls.detachedMotionArrays.insert(motionArray);
            ctx.cls.detachedMotionObjects.insert(obj);
        }

        if (glowSprite && !obj->m_hasNoGlow) {
            const uint32_t mainSprites = subIdx;
            auto child = glowChildren.begin();
            auto emitGlowChild = [&](CCSprite* sprite) {
                const auto xf = CCAffineTransformConcat(readBuildTransform(sprite, preserveCache), glowXf);
                emitSpriteQuad(sprite, xf, 1.0f, true);
            };
            if (!glowTree.empty()) {
                emitTree(emitTree, glowSprite, glowXf, glowTree, true);
            } else {
                for (; child != glowChildren.end() && (*child)->getZOrder() < 0; ++child) emitGlowChild(*child);
                emitSpriteQuad(glowSprite, glowXf, 1.0f, true);
                for (; child != glowChildren.end(); ++child) emitGlowChild(*child);
            }
            if (subIdx > mainSprites) {
                ++ctx.stats.promotedGlow;
                if (detailSprite) ++ctx.stats.promotedGlowAndDetail;
                if (nestedGlow) ++ctx.stats.promotedNestedGlow;
                if (customGlow) ++ctx.stats.promotedCustomGlow;
            }
        }
        retain();
        const bool tracksScaleBounds = journalAreaScale && !sampleAreaAffine && !customBounds;
        if (journalPosition) {
            auto& combo = renderer.comboCpu_[comboIndex];
            if (!combo.journalsPosition && hasGroup(HasAreaSideHistory)) {
                for (auto group : std::span(key.ids).first(key.count)) {
                    const auto sides = ctx.graph.areaSideTriggers.find(group);
                    if (sides == ctx.graph.areaSideTriggers.end()) continue;
                    for (auto* effect : sides->second)
                        renderer.areaSideRoutes_[effect].try_emplace(comboIndex, 0);
                }
            }
            combo.journalsPosition = true;
            combo.tracksAreaMove = false;
            renderer.areaJournalModes_ |= combo.areaModes & kAreaGeometry;
        }
        if (tracksAreaVisits || tracksScaleBounds) {
            auto& combo = renderer.comboCpu_[comboIndex];
            combo.tracksAreaVisits |= tracksAreaVisits;
            combo.tracksScaleBounds |= tracksScaleBounds;
            renderer.areaJournalModes_ |= combo.areaModes & kAreaGeometry;
        }
        if (journalAreaScale && !sampleAreaAffine) {
            renderer.comboCpu_[comboIndex].journalsAreaScale = true;
            ++ctx.stats.journaledAreaScale;
        }
        if (journalAreaRotate && !sampleAreaAffine) {
            renderer.comboCpu_[comboIndex].journalsAreaRotate = true;
            ++ctx.stats.journaledAreaRotate;
        }
        if (rotatingDecoration) ++ctx.stats.rotatingDecorations;
        else if (syncedDecoration) ++ctx.stats.syncedDecorations;
        else if (disabledRotation) ++ctx.stats.disabledRotations;
        else if (enhanced && !pendingHeldFrame) ++ctx.stats.fixedFramesPromoted;
        if (obj->m_isUIObject) renderer.hasScreenSprites_ = true;
        if (audioScale) ++ctx.stats.replayedAudio;
        if (shadedDetail) ++ctx.stats.replayedShadedDetails;
        if (!mainTree.empty() || detailHasTree || (!glowTree.empty() && !obj->m_hasNoGlow)) ++ctx.stats.promotedSpriteTrees;
        if (areaFadeChannel) {
            renderer.areaFadeChannel_ = true;
            ctx.stats.usedEnterChannels[enterChannel] = true;
        }
        if (usesEnter) {
            ++ctx.stats.promotedEnter;
            if (usesScale && ctx.graph.classicScaleHandoff[enterChannel]) ctx.stats.classicScaleHandoff = true;
            ctx.stats.usedEnterChannels[enterChannel] = true;
            if (ctx.graph.randomEnterChannels[enterChannel]) {
                renderer.hasRandomEnter_ = true;
                for (size_t i = firstSpriteEntry; i < ctx.cls.entries.size(); ++i) ctx.cls.entries[i].randomEnterObject = obj;
            }
        }
        if (usesAreaVariance) ++ctx.stats.promotedAreaVariance;
        if (usesAreaVariance || (usesEnter && usesEnterVariance)) {
            ctx.stats.varianceSpriteCount += ctx.cls.entries.size() - firstSpriteEntry;
            for (size_t i = firstSpriteEntry; i < ctx.cls.entries.size(); ++i) ctx.cls.entries[i].varianceObject = obj;
        }
        if (renderer.replayTransforms_ && key.count > 0) {
            for (size_t i = firstSpriteEntry; i < ctx.cls.entries.size(); ++i)
                ctx.cls.entries[i].checkpointBaseAngles = {obj->m_startRotationX, obj->m_startRotationY};
        }
        if (linkedTintTarget) ++ctx.stats.promotedLinkedTint;
        else if (linkedTargets) ++ctx.stats.promotedLinkedArea;
        if (selfPivotMoveRotate) renderer.movingSelfPivot_ = true;
        if (!renderer.overlappingRotations_ && groups.rotationCount > 1 && obj->m_canRotateFree) {
            uint8_t directions = 0;
            for (const auto group : std::span(key.ids).first(key.count)) {
                const auto route = ctx.graph.rotatingGroups.find(group);
                if (route != ctx.graph.rotatingGroups.end()) directions |= route->second;
            }
            renderer.overlappingRotations_ = directions == EitherTurn;
        }
        if (usesScale && syncedDecoration) renderer.scaledAnimation_ = true;
        if (usesRotatedScale && areaTint) renderer.tintPivotScale_ = true;
        if (areaTint && detailSprite && detailBlending) renderer.tintDetailState_ = true;
        if (usesRotatedScale) ++ctx.stats.promotedRotatedScale;
        if (usesScaleRotate) ++ctx.stats.promotedScaleRotate;
        if (extendedScale && asymmetric) ++ctx.stats.promotedAsymmetricScale;
        if (usesExactSkew && usesScale) ++ctx.stats.promotedSkewScale;
        if (usesExactSkew && composite) ++ctx.stats.promotedSkewComposites;
        if (extendedScale && customBounds) ++ctx.stats.promotedCustomScaleBounds;
        if (usesOffsetBounds && !pendingBounds) ++ctx.stats.promotedOffsetBounds;
        if (usesOrientedBounds && !pendingBounds) ++ctx.stats.promotedOrientedBounds;
        if (exactEdgeFade) ++ctx.stats.promotedEdgeFade;
        ctx.stats.promotedRotatedChildren += hasRotatedChild;
        if (detailSprite) ++ctx.stats.promotedColorSprites;
        if (splitDetailBatch && !splitNormalDetail) ++ctx.stats.promotedAdditiveDetails;
        if (parentMode > 0 && parentMode != cachedParentMode) ++ctx.stats.promotedAlternateAtlas;
    } else if constexpr (Observe) {
        audit->row().skip("no emitted quad", family("NoVisual"));
    }
}

template void GpuStaticRenderer::ClassificationPass<false>::emit();
template void GpuStaticRenderer::ClassificationPass<true>::emit();

}
#endif
