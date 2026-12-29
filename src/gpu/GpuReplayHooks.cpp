#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRendererInternal.hpp"
#include <Geode/Geode.hpp>
#include <Geode/binding/PulseEffectAction.hpp>
#include <Geode/binding/EnterEffectInstance.hpp>
#include <Geode/binding/OpacityEffectAction.hpp>
using namespace geode::prelude;
namespace gdopti::gpu {

namespace {

ccColor3B pulseHsv(ccColor3B src, const ccHSVValue& adj) {
#pragma clang fp contract(off)
    if (adj.h == 0 && adj.s == 1 && adj.v == 1 && !adj.absoluteSaturation && !adj.absoluteBrightness) return src;
    constexpr float unit = 1.f / 255.f;
    const double r = src.r * unit, g = src.g * unit, b = src.b * unit;
    const double value = std::max({r, g, b});
    const double delta = value - std::min({r, g, b});
    const double saturation = value ? delta / value : 0;
    double hue = value ? 0 : -1;
    if (delta) {
        if (value == r) hue = (g - b) / delta;
        else if (value == g) hue = (b - r) / delta + 2;
        else hue = (r - g) / delta + 4;
        hue *= 60;
        if (hue < 0) hue += 360;
    }
    if (adj.h) {
        hue += adj.h;
        if (hue < 0) hue += 360;
        else if (hue > 360) hue = int(hue) % 360;
    }
    constexpr double minimum = 0.0001f;
    const double s = std::clamp(adj.absoluteSaturation ? saturation + adj.s : saturation * adj.s, minimum, 1.);
    const double v = std::clamp(adj.absoluteBrightness ? value + adj.v : value * adj.v, minimum, 1.);
    const double position = (hue >= 360 ? 0 : hue) * 0.01666666753590107;
    const int sector = int(position);
    const double f = position - sector;
    const auto byte = [](double x) { return uint8_t(int(x * 255.)); };
    const auto high = byte(v), low = byte(v * (1 - s));
    const auto down = byte(v * (1 - s * f)), up = byte(v * (1 - s * (1 - f)));
    switch (sector) {
        case 0: return {high, up, low};
        case 1: return {down, high, low};
        case 2: return {low, high, up};
        case 3: return {low, down, high};
        case 4: return {up, low, high};
        default: return {high, low, down};
    }
}

ccColor3B channelRgb(int id, const ColorActionSprite* action) {
    return id == 1010 ? ccBLACK : action && id != 1011 ? action->m_copyColor : ccWHITE;
}

bool applyPulse(const GJEffectManager& effects, const PulseEffectAction& pulse, bool main, ccColor3B& rgb) {
#pragma clang fp contract(off)
    if (pulse.m_disabled || pulse.m_currentValue <= 0 ||
        (main && pulse.m_detailOnly && !pulse.m_mainOnly) || (!main && pulse.m_mainOnly && !pulse.m_detailOnly))
        return true;
    if (!std::isfinite(pulse.m_currentValue)) return false;
    const float t = std::min(1.f, pulse.m_currentValue);
    auto target = pulse.m_color;
    if (pulse.m_pulseEffectType == PulseEffectType::Hsv) {
        const int id = pulse.m_colorIndex;
        const auto src = id ? channelRgb(id, replayColorSprite(&effects, id)) : rgb;
        auto hsv = pulse.m_hsv;
        if (!(std::abs(hsv.h) <= 360.f) || !std::isfinite(hsv.s) || !std::isfinite(hsv.v)) return false;

        if (pulse.m_isDynamicHsv && t < 1.f) {
            hsv.h *= t;
            hsv.s = hsv.s * t + (hsv.absoluteSaturation ? 0.f : 1.f - t);
            hsv.v = hsv.v * t + (hsv.absoluteBrightness ? 0.f : 1.f - t);
        }
        target = pulseHsv(src, hsv);
    } else if (pulse.m_pulseEffectType != PulseEffectType::Color) {
        return pulse.m_pulseEffectType == PulseEffectType::Default;
    }
    const auto blend = [t](int a, int b) { return uint8_t(a + (b - a) * t); };
    rgb = {blend(rgb.r, target.r), blend(rgb.g, target.g), blend(rgb.b, target.b)};
    return true;
}
}

bool GpuStaticRenderer::packEffect(const EnterEffectInstance& e, int kind, const CCPoint* center, Effect& out) const {
    auto* t = e.m_gameObject;
    if (!t || kind < 0 || kind > 4 || !(e.m_length >= 1.f && e.m_length <= 16777216.f) ||
        !(e.m_deadzone >= 0.f && e.m_deadzone < 1.f) || e.m_length - std::abs(e.m_lengthVariance) < 1.f ||
        e.m_length + std::abs(e.m_lengthVariance) > 16777216.f) return false;
    auto& [range, value, shape, variance] = out;
    variance = {e.m_lengthVariance, e.m_offsetVariance};
    range = {e.m_offset, e.m_offsetY, e.m_length, e.m_deadzone};
    int flags = kind;
    if (center) {
        range[0] = center->x;
        range[1] = center->y;
        flags |= (t->m_directionType << 4) | (t->m_inbound ? 64 : 0);
    }
    int easing = -1;
    if (kind < 3 || (!center && kind == 3)) {
        easing = t->m_easingInBuffer;
        if (easing >= 0 && size_t(easing) + 101 > layer_->m_enterEasingValues.size()) return false;
        if (easing < -2 || (easing == -2 && (int(t->m_easingInType) != 3 || t->m_easingInRate != 2.f)))
            return false;
    }
    if (kind == 0) {
        if (t->m_xyMode) {
            value = {e.m_moveX, e.m_moveY};
            variance[2] = e.m_moveXVariance;
            variance[3] = e.m_moveYVariance;
        } else {
            flags |= 8;
            const float angle = (e.m_moveAngle - 90.f) * 0.01745329238474369f;
            value = {e.m_moveAngleVariance ? e.m_moveAngle : std::cos(angle), std::sin(angle), e.m_moveDistance};
            variance[2] = e.m_moveDistanceVariance;
            variance[3] = e.m_moveAngleVariance;
        }
    } else if (kind == 1) {
        value = {e.m_rotation};
        variance[2] = e.m_rotationVariance;
    } else if (kind == 2) {
        value = {e.m_scaleX, e.m_scaleY};
        variance[2] = e.m_scaleXVariance;
        variance[3] = e.m_scaleYVariance;
    } else if (kind == 3) value = {e.m_fromOpacity, e.m_toOpacity - e.m_fromOpacity};
    else {
        if (t->m_hsvEnabled) {
            const auto& h = e.m_hsvValue;
            if (!(std::abs(h.h) <= 360.f)) return false;
            value = {h.h, h.s, h.v};
            flags |= 512 | (h.absoluteSaturation ? 1024 : 0) | (h.absoluteBrightness ? 2048 : 0);
        } else {
            const int id = t->m_tintChannelID;
            const auto rgb = channelRgb(id, replayColorSprite(layer_->m_effectManager, id));
            value = {float(rgb.r), float(rgb.g), float(rgb.b), e.m_tint};
        }
        flags |= (t->m_pulseMainOnly ? 128 : 0) | (t->m_pulseDetailOnly ? 256 : 0);
    }

    if (center) (kind == 4 ? variance[2] : value[3]) = e.m_offsetYVariance;
    shape = {e.m_modFront, e.m_modBack, float(easing), float(flags)};
    for (auto& row : out)
        for (float f : row) if (!std::isfinite(f)) return false;
    return true;
}

void GpuStaticRenderer::beginArea(const GJBaseGameLayer* layer, GJAreaActionType type) {
    if (layer == layer_ && size_t(type) < dispatches_.size()) dispatches_[size_t(type)].clear();
}

void GpuStaticRenderer::recordFade(const GJBaseGameLayer* layer, const std::vector<EnterEffectInstance>& effects) {
    if (layer != layer_ || areaTargets_.empty()) return;
    const auto& state = layer_->m_gameState;
    for (const auto& e : effects) {
        if (e.m_paused || !e.m_gameObject || !areaTargets_.contains(e.m_targetID)) continue;
        const int id = e.m_gameObject->m_specialTarget ? e.m_gameObject->m_specialTarget : e.m_centerID;
        CCPoint p{};
        if (id == -1 || id == -2) {
            auto* player = id == -2 && state.m_isDualMode ? layer_->m_player2 : layer_->m_player1;
            if (!player) continue;
            p = player->getPosition();
        } else if (id == -3) {
            const auto size = CCDirector::get()->getWinSize();
            p = state.m_cameraPosition + CCPoint{(size.width / state.m_cameraZoom) * .5f,
                                                (size.height / state.m_cameraZoom) * .5f};
        } else if (id >= 0) {
            if (auto* obj = layer_->tryGetMainObject(id)) p = obj->getRealPosition();
        } else continue;
        recordArea(layer, &e, {p.x + e.m_offset, p.y + e.m_offsetY}, false);
    }
}

void GpuStaticRenderer::recordArea(const GJBaseGameLayer* layer, const EnterEffectInstance* e, CCPoint center, bool linked,
                                   std::array<int, 4> sections) {
    if (layer != layer_ || linked || !e || !e->m_gameObject || e->m_targetGroupIndex > 0 ||
        !areaTargets_.contains(e->m_targetID)) return;
    const int kind = e->m_gameObject->m_objectID - 3006;
    Effect effect{};
    if (!packEffect(*e, kind, &center, effect) || dispatches_[kind].size() >= 8192) {
        areaValid_ = false;
        return;
    }
    Color bounds{};
    std::copy(sections.begin(), sections.end(), bounds.begin());
    dispatches_[kind].push_back({e->m_targetID, {effect[0], effect[1], effect[2], effect[3], bounds}});
}

bool GpuStaticRenderer::sampleEffects() {
    const auto& state = layer_->m_gameState;
    constexpr size_t limit = (2u << 20) / sizeof(Color);
    effectData_.assign(enterChannels_.empty() ? 1 : 2 * kEnterChannelCount, {});

    for (unsigned channel : enterChannels_) {
        for (unsigned side : {0u, 1u}) {
            const auto& modes = side ? state.m_exitChannelMap : state.m_enterChannelMap;
            const auto& lists = side ? state.m_exitEffectInstanceVectors : state.m_enterEffectInstanceVectors;
            const int mode = channel < modes.size() ? modes[channel] : -2;
            const auto first = effectData_.size();
            if (mode == -15) {
                if (auto it = lists.find(channel); it != lists.end()) {
                    for (const auto& e : it->second) {
                        Effect effect{};
                        if (!e.m_gameObject || effectData_.size() + effect.size() > limit ||
                            !packEffect(e, e.m_gameObject->m_objectID - 3017, nullptr, effect)) return false;
                        effectData_.insert(effectData_.end(), effect.begin(), effect.end());
                    }
                }
            } else if (mode < -15) return false;
            effectData_[2 * channel + side] = {float(first), float(effectData_.size()), float(mode)};
        }
    }
    if (areaTargets_.empty()) return true;
    if (!areaValid_) return false;

    const auto visit = [&](auto emit) {
        for (auto type : kAreaOrder)
            for (const auto& dispatch : dispatches_[size_t(type)])
                for (auto index : areaTargets_.at(dispatch.group))
                    emit(offsets_[index], dispatch.effect);
    };
    visit([](MobileCombo& c, const AreaEffect& effect) { c.areaEnd += uint32_t(effect.size()); });
    size_t rows = effectData_.size();
    for (auto index : areaCombos_) {
        auto& c = offsets_[index];
        const auto count = c.areaEnd;
        c.areaBegin = c.areaEnd = uint32_t(rows);
        if ((rows += count) > limit) return false;
    }
    effectData_.resize(rows);
    visit([&](MobileCombo& c, const AreaEffect& effect) {
        std::copy(effect.begin(), effect.end(), effectData_.begin() + c.areaEnd);
        c.areaEnd += uint32_t(effect.size());
    });
    return true;
}

bool GpuStaticRenderer::sampleInputs() {
    auto* effects = layer_->m_effectManager;
    for (size_t i = 0; i < channels_.size(); ++i) {
        const auto& [id, blend, main, groups, hsv] = channels_[i];
        const auto* action = replayColorSprite(effects, id);
        const bool additive = replayChannelBlends(id, action);
        if (additive != blend && !dynamicChannels_[id]) return false;
        blendStates_[i] = uint32_t(additive);

        auto rgb = channelRgb(id, action);
        if (groups.count && !effects) return false;
        if (groups.count && !effects->m_pulseEffectMap.empty()) {
            const auto& active = effects->m_pulseEffectMap;
            for (unsigned g = 0; g < groups.count; ++g) {
                auto it = active.find(groups.ids[g]);
                if (it == active.end()) continue;
                for (const auto& pulse : it->second)
                    if (!applyPulse(*effects, pulse, main, rgb)) return false;
            }
        }

        rgb = pulseHsv(rgb, {hsv.h, hsv.s, hsv.v, hsv.absoluteSaturation, hsv.absoluteBrightness});
        const float opacityByte = action ? action->m_opacity : 255.0f;
        const auto byte = std::abs(opacityByte) < 2147483648.0f
            ? static_cast<uint8_t>(static_cast<int32_t>(opacityByte)) : uint8_t{0};
        const float opacity = byte >= 250 ? 1.0f : static_cast<float>(byte) * 0.004f;
        palette_[i] = {rgb.r / 255.f, rgb.g / 255.f, rgb.b / 255.f, opacity};
    }
    for (auto& a : anchors_) {
        a.dx = a.object->m_positionX - a.x;
        a.dy = a.object->m_positionY - a.y;
        a.enabled = !(a.object->m_isGroupDisabled || a.object->m_isGroupDisabledTemp);
    }
    for (size_t i = 0; i < combos_.size(); ++i) {
        double x = 0, y = 0;
        bool enabled = true;
        const auto& combo = combos_[i];
        for (auto id : combo.anchors) {
            const auto& a = anchors_[id];
            x += a.dx;
            y += a.dy;
            enabled &= a.enabled;
        }
        if (!std::isfinite(x) || !std::isfinite(y)) return false;
        float opacity = 1.f;
        if (enabled && combo.opacity.count) {
            if (!effects) return false;
            const auto& actions = effects->m_opacityEffectMap;
            for (unsigned g = 0; g < combo.opacity.count; ++g) {
                auto it = actions.find(combo.opacity.ids[g]);
                if (it == actions.end() || it->second.m_disabled) continue;
                const float value = it->second.m_currentValue;
                if (!std::isfinite(value)) return false;
                opacity *= std::clamp(value, 0.f, 1.f);
                if (opacity == 0.f) break;
            }
        }
        offsets_[i] = {ReplayScalar::pack(x), ReplayScalar::pack(y), uint32_t(enabled), opacity, 0, 0};
    }
    if (!sampleEffects()) return false;

    if (liveParts_.empty()) return true;
    poses_.clear();
    std::fill(poseIndices_.begin(), poseIndices_.end(), 0u);

    size_t write = 0;
    for (uint32_t first : activeRoots_) {
        auto* obj = liveParts_[first].root;
        if (!obj->m_isActivated) {
            tracked_[first] = 0;
            continue;
        }
        activeRoots_[write++] = first;
        for (size_t i = first; i < liveParts_.size() && liveParts_[i].root == obj; ++i) {
            auto* sprite = liveParts_[i].sprite;
            auto* top = liveParts_[i].top;
            if (!top->isVisible()) continue;
            std::array<Sprite*, 16> path;
            size_t depth = 0;
            bool visible = true;
            for (auto* node = sprite; node != top; node = typeinfo_cast<Sprite*>(node->getParent())) {
                if (!node || depth == path.size() || !node->getParent()) return false;
                visible &= node->isVisible();
                path[depth++] = node;
            }
            if (!visible) continue;
            auto xf = top->nodeToParentTransform();
            while (depth) {
                const auto local = path[--depth]->nodeToParentTransform();
                const auto parent = xf;
                xf.a  = parent.a * local.a  + parent.c * local.b;
                xf.b  = parent.b * local.a  + parent.d * local.b;
                xf.c  = parent.a * local.c  + parent.c * local.d;
                xf.d  = parent.b * local.c  + parent.d * local.d;
                xf.tx = parent.a * local.tx + parent.c * local.ty + parent.tx;
                xf.ty = parent.b * local.tx + parent.d * local.ty + parent.ty;
            }
            if (!std::isfinite(xf.a + xf.b + xf.c + xf.d + xf.tx + xf.ty)) return false;
            const auto color = sprite->m_sQuad.tl.colors;
            const uint32_t rgba = uint32_t(color.r) | uint32_t(color.g) << 8 |
                uint32_t(color.b) << 16 | uint32_t(color.a) << 24;
            if (poses_.size() >= visibleCap_) return false;
            poses_.push_back({xf.a, xf.b, xf.c, xf.d, xf.tx, xf.ty, rgba,
                    uint32_t(color.a && (xf.a || xf.b) && (xf.c || xf.d))});
            poseIndices_[i] = uint32_t(poses_.size());
        }
    }
    activeRoots_.resize(write);
    return true;
}

}
#else
#include "WorkerFp.hpp"
#include "Prefetch.hpp"
#include "GpuStaticRendererInternal.hpp"
#include "../FrameExtrapolation.hpp"
#include "../MovementOptimization.hpp"
#include "SpritePacker.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/CCMoveCNode.hpp>
#include <Geode/binding/EnterEffectObject.hpp>
#include <Geode/binding/EnhancedGameObject.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/binding/GJEffectManager.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/cocos/support/CCPointExtension.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

using namespace geode::prelude;

namespace gdopti::gpu {

void GpuStaticRenderer::checkFontVisibility() {
    const auto& state = layer_->m_gameState;
    auto camera = state.m_cameraLastPosition;
    float width = layer_->m_cameraWidth, height = layer_->m_cameraHeight;
    if (state.m_cameraAngle != 0.0f && layer_->m_cameraWidthOffset != 0.0f) {
        const float dx = layer_->m_cameraWidthOffset / state.m_cameraZoom;
        const float dy = layer_->m_cameraHeightOffset / state.m_cameraZoom;
        camera.x -= dx * 0.5f;
        camera.y -= dy * 0.5f;
        width += dx;
        height += dy;
    }
    const CCRect view{camera.x, camera.y, width, height};
    for (auto& guard : fontGuards_) {
        if (guard.roots.empty() || width < guard.safeWidth) continue;
        size_t outside = 0;
        for (const auto& root : guard.roots) {
            if (!view.intersectsRect(root.rect)) outside += root.quads;
            if (outside >= guard.budget) break;
        }
        if (outside >= guard.budget) continue;
        log::info("Restoring {} static text roots for potential native atlas overflow", guard.roots.size());
        for (const auto& root : guard.roots) {
            if (root.object->m_outerSectionIndex < 0) layer_->addToSection(root.object);
        }
        guard.roots.clear();
    }
}

void GpuStaticRenderer::orderEmitterSections() {
    for (const auto& stack : emitterStacks_) {
        for (size_t i = 0; i + 1 < stack.size(); ++i) {
            auto* a = stack[i];
            const int x = a->m_outerSectionIndex, y = a->m_middleSectionIndex;
            if (x < 0 || y < 0 || a->m_isActivated) continue;
            for (size_t j = i + 1; j < stack.size(); ++j) {
                auto* b = stack[j];
                if (b->m_outerSectionIndex != x || b->m_middleSectionIndex != y || b->m_isActivated ||
                    a->m_someOtherIndex <= b->m_someOtherIndex) continue;
                auto* cell = (*layer_->m_sections[x])[y];
                const int count = (*layer_->m_sectionSizes[x])[y];
                auto& left = a->m_someOtherIndex;
                auto& right = b->m_someOtherIndex;
                if (!cell || right < 0 || left >= count || (*cell)[left] != a || (*cell)[right] != b) continue;
                std::swap((*cell)[left], (*cell)[right]);
                std::swap(left, right);
            }
        }
    }
}

void GpuStaticRenderer::onVisibility(const PlayLayer* layer) {
    if (layer_ != layer) return;
    invalidateReplay();
    GpuStageTimer timer(stageProfile(), GpuStage::visHooks);

    const bool repeatedFade = hasAreaFadeState_ && visibilityPending_ &&
        lastAreaFadeCounter_ == layer->m_gameState.m_commandIndex;
    if (rotationStep_ || syncedClock_ || repeatedFade) ensureFrameComputed(true);

    finishReset();
    if (!orderFollowers_.empty()) updateFollowerSections();
    if (!emitterStacks_.empty()) orderEmitterSections();
    if (!fontGuards_.empty()) checkFontVisibility();
#ifdef GEODE_IS_WINDOWS

    if (uScreenFlipLoc_ >= 0) mirrorReset_ = reinterpret_cast<const uint8_t*>(layer)[kPlayLayerMirrorResetOffset] != 0;
#endif
    previousSections_ = {layer->m_leftSectionIndex, layer->m_bottomSectionIndex,
                         layer->m_rightSectionIndex, layer->m_topSectionIndex};
    if (enterChannels_.empty() && !ordinaryEdgeFade_ && !hasRotatingDecorations_ && !syncedFramesSsbo_) return;
    const auto warp = layer->m_gameState.m_timeWarp;
    visibilityWarpChanged_ = warp != std::exchange(visibilityWarp_, warp);
    enterPreparedFrame_ = UINT32_MAX;

    enterRight_ = layer->m_gameState.m_cameraLastPosition.x + layer->m_cameraWidth;
}

void GpuStaticRenderer::finishVisibility(PlayLayer* layer, float dt) {
    if (!active_ || layer_ != layer) return;
    GpuStageTimer timer(stageProfile(), GpuStage::visHooks);
    if (pendingPracticeSpills_) completePracticeSpills();
    visibilityPending_ = true;

    const auto& gs = layer->m_gameState;
    visSnapshot_ = {
        true,
        {layer->m_leftSectionIndex, layer->m_bottomSectionIndex,
         layer->m_rightSectionIndex, layer->m_topSectionIndex},
        gs.m_cameraLastPosition,
        gs.m_cameraPosition,
        layer->m_player1 ? layer->m_player1->m_position : CCPoint{},
        layer->m_cameraWidth,
        layer->m_cameraHeight,
        layer->m_halfCameraWidth,
        layer->m_cameraWidthOffset,
        layer->m_cameraHeightOffset,
        gs.m_cameraZoom,
        gs.m_cameraAngle,
    };
    visAnchorsCaptured_ = false;
    if ((externalExtrapolation_ || featherExtrapCompiled_) && replayTransforms_) {
        sampleReplayAnchors(AnchorVisit::Visibility);
        visAnchorsCaptured_ = true;
    }
    if (hasRotatingDecorations_) rotationStep_ = dt;
    if (syncedFramesSsbo_) {
        syncedClock_ = static_cast<float>(layer->m_gameState.m_totalTime);
        syncedVisit_ = syncedVisit_ == 0x0fffffffu ? 1u : syncedVisit_ + 1u;
    }
    if (uAudioPulseLoc_ >= 0) {

        if (layer->m_isSilent || (layer->m_isPracticeMode && !layer->m_practiceMusicSync)) {
            audioPulse_ = 0.5f;
        } else {
            audioPulse_ = layer->m_skipAudioStep || !layer->m_audioEffectsLayer ?
                FMODAudioEngine::get()->m_pulse1 : layer->m_audioEffectsLayer->m_audioScale;
        }
    }

    if (std::exchange(visibilityWarpChanged_, false) &&
        (hasEnter_ || ordinaryEdgeFade_ || rotationStep_ || syncedClock_ || hasArrivalSort_)) ensureFrameComputed(true);
    if (!readyHeldFrames_.empty()) resolveHeldFrames(layer);

    if (!heldFramesToDetach_.empty() && (++heldDetachAge_ >= 12 || heldFramesToDetach_.size() >= 64) &&
        heldCenterSamples_.empty()) detachResolvedHeldFrames(layer);
    if (pendingBounds_.empty()) return;

    auto& ready = boundsReady_;
    auto& detachedReady = boundsDetachedReady_;
    auto& affectedGroups = boundsAffectedGroups_;
    ready.clear();
    detachedReady.clear();
    affectedGroups.clear();
    std::erase_if(pendingBounds_, [&](const PendingBounds& pending) {
        auto* obj = pending.object;
        if (obj->m_boxOffsetCalculated) return false;
        ready.insert(obj);
        auto& sprite = cpuSprites_[pending.spriteIndex];
        sprite.radius = sprite.radius == kPendingOrientedBounds ? kOrientedBounds :
            (sprite.radius == kPendingOffsetAlignedBounds ? kOffsetAlignedBounds : kOffsetBounds);
        sprite.childCross[0] = obj->m_boxOffset.x;
        sprite.childCross[1] = obj->m_boxOffset.y;
        const auto base = pending.spriteIndex * static_cast<uint32_t>(sizeof(GpuSprite) / sizeof(uint32_t));
        const uint32_t radius = base + offsetof(GpuSprite, radius) / sizeof(uint32_t);
        const uint32_t offset = base + offsetof(GpuSprite, childCross) / sizeof(uint32_t);
        boundsPatches_.push_back({radius, std::bit_cast<uint32_t>(sprite.radius)});
        boundsPatches_.push_back({offset, std::bit_cast<uint32_t>(sprite.childCross[0])});
        boundsPatches_.push_back({offset + 1u, std::bit_cast<uint32_t>(sprite.childCross[1])});

        addPromotedRoot(obj);
        if (!keepNativeDecorations_ && !sectionOrderResidents_.contains(obj)) {
            detachedReady.insert(obj);
            if (obj->m_hasDynamicallySaved) {
                detachedSectionObjects_.insert(obj);
                detachedGroupObjects_.insert(obj);
            }
            detachPromotedDecoration(layer, obj);
            for (auto* groups : {&layer->m_groups, &layer->m_staticGroups, &layer->m_optimizedGroups}) {
                for (uint8_t i = 0; i < obj->m_groupCount; ++i) {
                    const auto group = (*obj->m_groups)[i];
                    if (group >= 0 && static_cast<size_t>(group) < groups->size() && (*groups)[group]) {
                        affectedGroups.insert((*groups)[group]);
                    }
                }
            }
        }
        return true;
    });
    if (ready.empty()) return;
    for (auto* group : affectedGroups) removePromotedFromGroup(group, detachedReady);
    flushBoundsPatches();
    promotedCount_ += ready.size();
    lastComputedFrame_ = 0xFFFFFFFFu;
}

void GpuStaticRenderer::onEffectUpdate(const GJEffectManager* effects) {
    if (!active_ || !layer_ || layer_->m_effectManager != effects) return;

    anchorLevelTime_ = -1.0;
    invalidateReplay();
}

void GpuStaticRenderer::noteResolvedHeldFrame(EnhancedGameObject* object) {
    if (pendingHeldFrames_.empty() || object->m_singleFrame <= 0 ||
        object->m_maybeAnimationVariableXInt != object->m_singleFrame) return;
    if (!pendingHeldById_.empty()) {
        const auto index = object->m_uID - firstPendingHeldId_;
        if (index >= pendingHeldById_.size() || pendingHeldById_[index] != object) return;
        pendingHeldById_[index] = nullptr;
    } else if (!pendingHeldFrames_.contains(object)) {
        return;
    }
    readyHeldFrames_.push_back(object);
}

void GpuStaticRenderer::resolveHeldFrames(PlayLayer* layer, bool atDraw) {
    const auto oldPatchCount = heldFramePatches_.size();
    size_t deferred = 0;
    std::optional<ComputeBuffer> previousTreeBuffer;
    for (auto* object : readyHeldFrames_) {
        auto found = pendingHeldFrames_.find(object);
        if (found == pendingHeldFrames_.end()) continue;
        const auto areaModes = comboCpu_[cpuSprites_[found->second.front().index].comboIndex].areaModes;
        const bool transfersArea = areaModes != 0u;
        if (!object->m_isActivated || object->m_maybeAnimationVariableXInt != object->m_singleFrame) {
            if (!pendingHeldById_.empty()) pendingHeldById_[object->m_uID - firstPendingHeldId_] = object;
            continue;
        }
        const auto sizeEqual = [](const CCSize& a, const CCSize& b) {
            return a.width == b.width && a.height == b.height;
        };
        const auto pointEqual = [](const CCPoint& a, const CCPoint& b) { return a.x == b.x && a.y == b.y; };
        const auto needsLeafReframe = [&](const HeldReplayQuad& quad) {
            return !sizeEqual(quad.content, quad.sprite->getContentSize()) ||
                !pointEqual(quad.anchor, quad.sprite->getAnchorPointInPoints());
        };
        const bool reframesLeaf = std::ranges::any_of(found->second, needsLeafReframe);

        if ((transfersArea || reframesLeaf) != atDraw) {
            readyHeldFrames_[deferred++] = object;
            continue;
        }
        const bool compatible = std::ranges::all_of(found->second, [&](const HeldReplayQuad& quad) {
            auto* sprite = quad.sprite;
            const bool knownChild = sprite == object->m_colorSprite ||
                (quad.parent && quad.parent == sprite->getParent());
            const bool unchangedTrim = sizeEqual(quad.size, sprite->getTextureRect().size) &&
                pointEqual(quad.offset, sprite->getOffsetPosition());
            const auto& replay = cpuSprites_[quad.index];
            const auto* children = sprite->getChildren();

            const bool patchableLeaf = spriteTreeSsbo_ && !object->m_useObjectRect &&
                sprite != object && sprite != object->m_colorSprite && sprite->isVisible() &&
                (!children || children->count() == 0) &&
                (replay.flags & (kSpriteAffineReplay | kAffineChild | 128u)) ==
                    (kSpriteAffineReplay | kAffineChild) && replay.childTransform[1] > 0.0f;
            return (sprite == object || knownChild) && !sprite->getDontDraw() &&
                quad.texture == sprite->getTexture() && (!object->m_useObjectRect || unchangedTrim) &&
                (!needsLeafReframe(quad) || patchableLeaf);
        });
        if (!compatible) {
            ++incompatibleHeldFrames_;
            pendingHeldFrames_.erase(found);
            continue;
        }
        const auto handoffFlags = cpuSprites_[found->second.front().index].flags;
        const bool transfersEnter = ((handoffFlags >> 16u) & 127u) != 0u;
        const bool transfersPose = transfersEnter || transfersArea || reframesLeaf;
        const bool areaMove = (areaModes & areaModeBit(GJAreaActionType::Move)) != 0u &&
            !comboCpu_[cpuSprites_[found->second.front().index].comboIndex].journalsPosition;
        std::array<CCSprite*, 2> atlasRoots{};
        size_t atlasRootCount = 0;

        const bool complete = std::ranges::all_of(found->second, [&](const HeldReplayQuad& quad) {
            auto* batch = quad.sprite->getBatchNode();
            if (!batch) return !transfersPose;
            CCNode* nativeRoot = quad.sprite;
            while (nativeRoot && nativeRoot->getParent() != batch) nativeRoot = nativeRoot->getParent();
            if (nativeRoot != object && nativeRoot != object->m_colorSprite) return !transfersPose;
            auto* root = static_cast<CCSprite*>(nativeRoot);
            if (!root) return !transfersPose;
            if (!transfersPose && !root->getDontDraw()) return true;

            if (!transfersPose && root != object) return false;
            if (std::ranges::find(atlasRoots, root) != atlasRoots.end()) return true;
            const auto covered = [&](auto&& self, CCNode* node) -> bool {

                if (!node->isVisible() && transfersPose) return true;
                auto* sprite = typeinfo_cast<CCSprite*>(node);
                if (!sprite || sprite->getBatchNode() != batch) return false;
                if (!sprite->getDontDraw() && !std::ranges::any_of(found->second,
                    [sprite](const HeldReplayQuad& q) { return q.sprite == sprite; })) return false;
                if (auto* children = node->getChildren()) {
                    for (auto* child : CCArrayExt<CCNode*>(children))
                        if (!self(self, child)) return false;
                }
                return true;
            };
            if (!covered(covered, root)) return false;
            atlasRoots[atlasRootCount++] = root;
            return true;
        });
        if (!complete) {
            ++incompatibleHeldFrames_;
            pendingHeldFrames_.erase(found);
            continue;
        }
        const bool transferAtlasAffine = transfersPose &&
            (handoffFlags & kSpriteAffineReplay) != 0u && object->getBatchNode();

        if (transferAtlasAffine && transfersEnter && !reframesLeaf) object->updateTransform();
        if (transfersArea || reframesLeaf) {

            const auto updateDirty = [&](auto&& self, CCSprite* sprite) -> void {
                if (sprite->m_bDirty || sprite->m_bRecursiveDirty) sprite->updateTransform();
                else if (auto* children = sprite->getChildren()) {
                    for (auto* child : CCArrayExt<CCSprite*>(children)) self(self, child);
                }
            };
            for (size_t i = 0; i < atlasRootCount; ++i) updateDirty(updateDirty, atlasRoots[i]);
        }
        for (const auto& entry : found->second) {
            auto& sprite = cpuSprites_[entry.index];
            if (needsLeafReframe(entry)) {
                const SpriteTreeTransform step{entry.sprite->m_sTransform};
                const auto last = static_cast<GLintptr>(sprite.childTransform[0] + sprite.childTransform[1]) - 1;
                if (!previousTreeBuffer) {
                    previousTreeBuffer = ComputeBackend::uploadBinding();
                    ComputeBackend::bindUpload(spriteTreeSsbo_);
                }
                ComputeBackend::uploadSubData(last * sizeof(step), sizeof(step), &step);
            }
            const auto quad = entry.sprite->getQuad();
            const std::array uv{quad.bl.texCoords, quad.br.texCoords, quad.tr.texCoords, quad.tl.texCoords};
            std::memcpy(sprite.uv, uv.data(), sizeof(sprite.uv));
            sprite.colorChannel &= ~kPendingHeldFrame;
            const uint32_t base = entry.index * static_cast<uint32_t>(sizeof(GpuSprite) / sizeof(uint32_t));
            const auto queueWords = [&](size_t offset, size_t length, const void* data) {
                for (size_t i = 0; i < length; i += sizeof(uint32_t)) {
                    uint32_t word;
                    std::memcpy(&word, static_cast<const std::byte*>(data) + i, sizeof(word));
                    heldFramePatches_.push_back({base + static_cast<uint32_t>((offset + i) / sizeof(word)), word});
                }
            };
            if (transfersPose) {

                sprite.flags &= ~(kEnterRightSide | kEnterLeftSide);
                sprite.latchedEnterMode = 0;
                if (object->m_enterType != -1) {
                    sprite.flags |= kEnterRightSide;
                    sprite.latchedEnterMode = object->m_enterType;
                } else if (object->m_exitType != -1) {
                    sprite.flags |= kEnterLeftSide;
                    sprite.latchedEnterMode = object->m_exitType;
                }
                if ((sprite.baseColorAndVariance & kSpriteClassicEnter) && !object->m_unk3E8)
                    sprite.latchedEnterMode += kClassicScaleSettled;
                sprite.baseColorAndVariance |= kSpriteWasActive;
                if (transfersEnter || (sprite.flags & kExactEdgeFade)) sprite.positionOffset[0] = object->m_fadeMargin;
                sprite.cachedColor = std::bit_cast<uint32_t>(quad.tl.colors);
                if (sprite.flags & 16u) {

                    sprite.liveCenter[0] = object->m_positionX - (areaMove ? object->m_positionXOffset : 0.0f);
                    sprite.liveCenter[1] = object->m_positionY - (areaMove ? object->m_positionYOffset : 0.0f);
                    heldCenterSamples_.push_back({object, entry.index, heldFramePatches_.size()});
                    queueWords(offsetof(GpuSprite, liveCenter), sizeof(sprite.liveCenter), sprite.liveCenter);
                }
                if (sprite.flags & kSpriteAffineReplay) {
                    const auto position = object->getPosition();

                    const auto transform = transferAtlasAffine ? object->m_transformToBatch :
                        committedBatchTransform(*object);
                    sprite.cachedPosition[0] = position.x;
                    sprite.cachedPosition[1] = position.y;
                    sprite.cachedTranslation[0] = transform.tx;
                    sprite.cachedTranslation[1] = transform.ty;

                    sprite.cachedScale[0] = object->getScaleX();
                    sprite.cachedScale[1] = object->getScaleY();
                    sprite.cachedAngle = object->getRotationX();
                    queueWords(offsetof(GpuSprite, cachedScale), sizeof(sprite.cachedScale), sprite.cachedScale);
                    queueWords(offsetof(GpuSprite, cachedAngle), sizeof(sprite.cachedAngle), &sprite.cachedAngle);
                    if (sprite.flags & kSpriteIndependentAngles) {
                        sprite.boundsFactorOrAngles[1] = object->getRotationY();
                        queueWords(offsetof(GpuSprite, boundsFactorOrAngles) + sizeof(float),
                                   sizeof(float), &sprite.boundsFactorOrAngles[1]);
                    }
                }
                if (sprite.baseColorAndVariance & kSpriteTracksBlackOpacity) {

                    const int prior = (sprite.flags & kDetailSprite)
                        ? object->m_childColorType - 1 : object->m_colorType;
                    sprite.blendAndOpacity = (sprite.blendAndOpacity & ~3u) | std::clamp(prior, 0, 2);
                }
                queueWords(offsetof(GpuSprite, flags), sizeof(sprite.flags), &sprite.flags);
                queueWords(offsetof(GpuSprite, latchedEnterMode), sizeof(sprite.latchedEnterMode), &sprite.latchedEnterMode);
                queueWords(offsetof(GpuSprite, baseColorAndVariance), sizeof(sprite.baseColorAndVariance), &sprite.baseColorAndVariance);
                queueWords(offsetof(GpuSprite, positionOffset), sizeof(sprite.positionOffset), sprite.positionOffset);
                queueWords(offsetof(GpuSprite, cachedColor), sizeof(sprite.cachedColor), &sprite.cachedColor);
                queueWords(offsetof(GpuSprite, cachedPosition), sizeof(sprite.cachedPosition), sprite.cachedPosition);
                queueWords(offsetof(GpuSprite, cachedTranslation), sizeof(sprite.cachedTranslation), sprite.cachedTranslation);
                queueWords(offsetof(GpuSprite, blendAndOpacity), sizeof(sprite.blendAndOpacity), &sprite.blendAndOpacity);
            }
            const auto currentRect = entry.sprite->getTextureRect().size;
            const auto currentOffset = entry.sprite->getOffsetPosition();
            const bool changedTrim = !sizeEqual(entry.size, currentRect) || !pointEqual(entry.offset, currentOffset);
            if (changedTrim) {
                const float l = currentOffset.x, b = currentOffset.y;
                const float r = l + currentRect.width, t = b + currentRect.height;
                const auto& xf = entry.transform;
                const bool grouped = sprite.comboIndex != 0;
                const bool affine = (sprite.flags & kSpriteAffineReplay) != 0;
                const float cx = !grouped ? 0.0f :
                    affine ? static_cast<float>(sprite.liveCenter[0]) : sprite.startCenter[0];
                const float cy = !grouped ? 0.0f :
                    affine ? static_cast<float>(sprite.liveCenter[1]) : sprite.startCenter[1];
                if (affine) {
                    sprite.localP[0] = l; sprite.localP[1] = b;
                    sprite.localP[2] = r; sprite.localP[3] = b;
                    sprite.localP[4] = t;
                }
                if (!affine || entry.radius) {
                    float radius = 0.0f;
                    const std::array corners{std::array{l,b}, std::array{r,b}, std::array{r,t}, std::array{l,t}};
                    for (size_t i = 0; i < corners.size(); ++i) {
                        const auto [u,v] = corners[i];
                        const float x = (xf.a * u + xf.c * v + xf.tx) - cx;
                        const float y = (xf.b * u + xf.d * v + xf.ty) - cy;
                        if (!affine) {
                            sprite.localP[i*2] = x;
                            sprite.localP[i*2+1] = y;
                        }
                        if (entry.radius) radius = std::max(radius, std::hypot(x,y));
                    }
                    if (entry.radius) {
                        sprite.radius = radius + 1.0f;
                        queueWords(offsetof(GpuSprite,radius),sizeof(sprite.radius),&sprite.radius);
                    }
                }
                const auto bounds = object->getObjectTextureRect();
                sprite.stockTextureSize[0] = bounds.size.width;
                sprite.stockTextureSize[1] = bounds.size.height;
                if (!grouped) {
                    sprite.stockUnrotatedSize[0] = bounds.origin.x;
                    sprite.stockUnrotatedSize[1] = bounds.origin.y;
                    queueWords(offsetof(GpuSprite,stockUnrotatedSize),sizeof(sprite.stockUnrotatedSize),sprite.stockUnrotatedSize);
                }
                queueWords(offsetof(GpuSprite,stockTextureSize),sizeof(sprite.stockTextureSize),sprite.stockTextureSize);

                queueWords(offsetof(GpuSprite,localP), affine ? 5 * sizeof(float) : sizeof(sprite.localP), sprite.localP);
            }
            queueWords(offsetof(GpuSprite,uv),sizeof(sprite.uv),sprite.uv);

            heldFramePatches_.push_back({(base + static_cast<uint32_t>(offsetof(GpuSprite,colorChannel) / sizeof(uint32_t))) | 0x80000000u,
                                         ~kPendingHeldFrame});
            addPromotedRoot(entry.sprite);
        }
        for (size_t i = 0; i < atlasRootCount; ++i) addPromotedRoot(atlasRoots[i]);
        if (!keepNativeDecorations_ && !sectionOrderResidents_.contains(object)) heldFramesToDetach_.push_back(object);
        resolvedAreaHeldFrames_ += transfersArea;
        ++resolvedHeldFrames_;
        ++promotedCount_;
        pendingHeldFrames_.erase(found);
    }
    if (previousTreeBuffer) ComputeBackend::bindUpload(*previousTreeBuffer);
    readyHeldFrames_.resize(deferred);
    if (heldFramePatches_.size() != oldPatchCount) lastComputedFrame_ = UINT32_MAX;
}

void GpuStaticRenderer::detachResolvedHeldFrames(PlayLayer* layer) {
    std::unordered_set<GameObject*> detached;
    std::unordered_set<CCArray*> affectedGroups;
    detached.reserve(heldFramesToDetach_.size());
    for (auto* object : heldFramesToDetach_) {
        if (object->m_hasDynamicallySaved) {
            detachedSectionObjects_.insert(object);
            detachedGroupObjects_.insert(object);
        }
        detachPromotedDecoration(layer, object);
        detached.insert(object);
        if (!object->m_groupCount) continue;
        for (const auto group : std::span(*object->m_groups).first(object->m_groupCount)) {
            for (const auto* groups : {&layer->m_groups, &layer->m_staticGroups, &layer->m_optimizedGroups}) {
                if (group >= 0 && static_cast<size_t>(group) < groups->size() && (*groups)[group])
                    affectedGroups.insert((*groups)[group]);
            }
        }
    }
    for (auto* group : affectedGroups) removePromotedFromGroup(group, detached);
    heldFramesToDetach_.clear();
    heldDetachAge_ = 0;
}

void GpuStaticRenderer::prepareEnter(GJEffectManager* effects) {
    const auto& state = layer_->m_gameState;
    enterBuffer_.assign(kEnterChannelCount * 2, {});
    if (hasClassicEnter_) {

        static constexpr std::array angles{
            std::array{45.0f, 135.0f}, std::array{-45.0f, -135.0f},
            std::array{0.0f, 180.0f}, std::array{180.0f, 360.0f},
        };
        static const auto directions = [] {
            std::array<std::array<float, 4>, angles.size()> values{};
            for (size_t i = 0; i < angles.size(); ++i) {
                const auto lower = ccpForAngle((angles[i][0] - 90.0f) * 0.01745329238474369f);
                const auto upper = ccpForAngle((angles[i][1] - 90.0f) * 0.01745329238474369f);
                values[i] = {lower.x, lower.y, upper.x, upper.y};
            }
            return values;
        }();
        enterBuffer_.insert(enterBuffer_.end(), directions.begin(), directions.end());
    }
    const auto& easing = layer_->m_enterEasingValues;
    for (const auto offset : enterEasingBuffers_) enterEasingIndex_[offset] = UINT32_MAX;
    enterEasingBuffers_.clear();
    bool hasVariance = false;
    for (const auto channel : enterChannels_) {
        for (bool right : {true, false}) {
            const auto& instances = right ? state.m_enterEffectInstanceVectors : state.m_exitEffectInstanceVectors;
            const auto& modes = right ? state.m_enterChannelMap : state.m_exitChannelMap;
            const auto side = channel * 2 + !right;
            const auto mode = static_cast<size_t>(channel) < modes.size() ? modes[channel] : -2;
            const auto first = enterBuffer_.size();
            if (mode == kCustomEnterEffect) {
                if (const auto found = instances.find(channel); found != instances.end()) {
                    for (const auto& effect : found->second) {
                        const auto& trigger = *effect.m_gameObject;
                        const auto kind = static_cast<EnterMode>(trigger.m_objectID - 3017);
                        auto flags = static_cast<int>(kind);
                        float polarRate = 0.0f;
                        std::array<float, 4> values{0.0f, 0.0f, -1.0f, 0.0f};
                        std::array<float, 4> variance{effect.m_lengthVariance, effect.m_offsetVariance, 0.0f, 0.0f};
                        if (kind == EnterMode::Tint) {
                            flags |= (trigger.m_hsvEnabled ? 8 : 0) | (trigger.m_pulseDetailOnly ? 16 : 0) |
                                (trigger.m_pulseMainOnly ? 32 : 0);
                            if (trigger.m_hsvEnabled) {
                                const auto& hsv = effect.m_hsvValue;
                                values = {hsv.h, hsv.s, hsv.v,
                                    static_cast<float>(hsv.absoluteSaturation + 2 * hsv.absoluteBrightness)};
                            } else {
                                const auto tintChannel = trigger.m_tintChannelID;
                                const auto* channelColor = !effects || tintChannel == 0 || tintChannel == 1011
                                    ? nullptr : findColorSprite(*effects, tintChannel);
                                const auto color = tintChannel == 1010 ? ccc3(0, 0, 0)
                                    : channelColor ? channelColor->m_copyColor : ccc3(255, 255, 255);
                                values = {static_cast<float>(color.r), static_cast<float>(color.g),
                                    static_cast<float>(color.b), effect.m_tint};
                            }
                        } else {
                            const auto buffer = trigger.m_easingInBuffer;
                            if (buffer >= 0 && static_cast<size_t>(buffer) + kEnterEasingSampleCount <= easing.size()) {
                                if (enterEasingIndex_.size() < easing.size())
                                    enterEasingIndex_.resize(easing.size(), UINT32_MAX);
                                auto& index = enterEasingIndex_[buffer];
                                if (index == UINT32_MAX) {
                                    index = static_cast<uint32_t>(enterEasingBuffers_.size());
                                    enterEasingBuffers_.push_back(buffer);
                                }
                                values[2] = static_cast<float>(index * kEnterEasingSampleCount);
                            } else if (buffer == -2) {
                                values[2] = -static_cast<float>(trigger.m_easingInType);
                                values[3] = trigger.m_easingInRate;
                            }
                            if (kind == EnterMode::Move) {
                                if (trigger.m_xyMode) {
                                    values[0] = effect.m_moveX;
                                    values[1] = effect.m_moveY;
                                    variance[2] = effect.m_moveXVariance;
                                    variance[3] = effect.m_moveYVariance;
                                } else {
                                    const auto direction = CCPoint::forAngle((effect.m_moveAngle - 90.0f) *
                                        0.01745329238474369f);
                                    values[0] = effect.m_moveAngleVariance != 0.0f ? effect.m_moveAngle : direction.x;
                                    values[1] = direction.y;
                                    polarRate = -std::max(0.0f, values[3]);
                                    values[3] = effect.m_moveDistance;
                                    variance[2] = effect.m_moveDistanceVariance;
                                    variance[3] = effect.m_moveAngleVariance;
                                    flags = -8;
                                }
                            } else if (kind == EnterMode::Rotate) {
                                values[0] = effect.m_rotation;
                                variance[2] = effect.m_rotationVariance;
                            } else if (kind == EnterMode::Scale) {
                                values[0] = effect.m_scaleX;
                                values[1] = effect.m_scaleY;
                                variance[2] = effect.m_scaleXVariance;
                                variance[3] = effect.m_scaleYVariance;
                            }
                        }
                        enterBuffer_.push_back({effect.m_length, effect.m_offset, effect.m_deadzone,
                                               flags < 0 ? polarRate : static_cast<float>(flags)});
                        enterBuffer_.push_back(values);
                        enterBuffer_.push_back(variance);
                        hasVariance |= std::ranges::any_of(variance, [](float amount) { return amount != 0.0f; });
                    }
                }
            }
            enterBuffer_[side] = {static_cast<float>(first), static_cast<float>(enterBuffer_.size()),
                                  static_cast<float>(mode), 0.0f};
        }
    }
    if (!enterEasingBuffers_.empty()) {
        const auto offset = enterBuffer_.size();
        enterBuffer_[0][3] = static_cast<float>(offset * 4);
        const auto sampleCount = enterEasingBuffers_.size() * kEnterEasingSampleCount;
        enterBuffer_.resize(offset + (sampleCount + 3) / 4);

        auto bytes = std::as_writable_bytes(std::span(enterBuffer_).subspan(offset));
        constexpr size_t curveBytes = kEnterEasingSampleCount * sizeof(float);
        for (const auto buffer : enterEasingBuffers_) {
            std::memcpy(bytes.data(), easing.data() + buffer, curveBytes);
            bytes = bytes.subspan(curveBytes);
        }
    }
    if (hasVariance) {
        const auto offset = enterBuffer_.size();
        const auto& variance = layer_->m_varianceValues;
        enterBuffer_[1][3] = static_cast<float>(offset * 4);
        enterBuffer_.resize(offset + (variance.size() + 3) / 4);
        std::memcpy(enterBuffer_.data() + offset, variance.data(), variance.size() * sizeof(float));
    }
    if (hasRandomEnter_) {
        if (keepNativeDecorations_) {
            const auto offset = enterBuffer_.size();
            enterBuffer_[2][3] = static_cast<float>(offset);
            for (auto* object : randomEnterAngleSources_) {

                const auto direction = ccpForAngle((object->m_unk3D8 - 90.0f) * 0.01745329238474369f);
                enterBuffer_.push_back({direction.x, direction.y, 0.0f, 0.0f});
            }
        } else {
            randomEnterSeed_ += 0x9e3779b9u;

            enterBuffer_[2][3] = static_cast<float>(randomEnterSeed_ & 0xffffu);
            enterBuffer_[3][3] = static_cast<float>(randomEnterSeed_ >> 16u);
        }
    }
}

static constexpr uint8_t kVisitedGeometry = 1u << 7;
void GpuStaticRenderer::clearAreaResets() {
    areaAxesDeferred_ = false;
    for (const auto combo : areaVisits_) areaResetModes_[combo] = 0;
    areaVisits_.clear();
    previousAreaVisits_.clear();
    for (const auto combo : areaScaleJournalCombos_) areaResetModes_[combo] = 0;
    for (const auto combo : areaRotateJournalCombos_) areaResetModes_[combo] = 0;
    areaScaleJournalCombos_.clear();
    areaRotateJournalCombos_.clear();
}

void GpuStaticRenderer::finishAreaGeometry(const GJBaseGameLayer* layer, bool visibleFrame) {
    if (layer_ != layer) return;

    areaAxesDeferred_ = !visibleFrame;
    if (previousAreaVisits_.empty() && areaVisits_.empty()) return;
    TransformStep finish{};
    finish.operation = TransformOperation::FinishAreaGeometry;
    finish.angle = visibleFrame ? 1.0f : 0.0f;

    const auto queueFinish = [&](uint32_t combo) {
        const auto& state = comboCpu_[combo];
        if (state.journalsPosition && state.rep) {

            auto& base = replayCenters_[combo];
            base.x = state.rep->m_positionX - state.rep->m_positionXOffset;
            base.y = state.rep->m_positionY - state.rep->m_positionYOffset;
        }
        finish.affine[0] = comboCpu_[combo].tracksAreaVisits ? 1.0f : 0.0f;
        queueTransformStep(combo, finish);
    };
    for (const auto combo : previousAreaVisits_) {
        if (areaResetModes_[combo] & kVisitedGeometry) continue;

        if (comboCpu_[combo].journalsPosition) syncReplayAnchor(combo);
        queueFinish(combo);
    }
    for (const auto combo : areaVisits_) {
        queueFinish(combo);
        areaResetModes_[combo] &= ~kVisitedGeometry;
    }
    previousAreaVisits_.swap(areaVisits_);
    areaVisits_.clear();
}

void GpuStaticRenderer::beginArea(const GJBaseGameLayer* layer, GJAreaActionType type) {
    if (layer_ != layer || !hasArea_) return;
    invalidateReplay();

    if (type == GJAreaActionType::Scale || type == GJAreaActionType::Rotate) {
        const bool scale = type == GJAreaActionType::Scale;
        auto& touched = scale ? areaScaleJournalCombos_ : areaRotateJournalCombos_;
        if (!touched.empty()) {
            TransformStep reset{};
            reset.operation = scale ? TransformOperation::ResetAreaScale : TransformOperation::ResetAreaRotate;
            for (const auto combo : touched) {
                queueTransformStep(combo, reset);
                areaResetModes_[combo] &= ~areaModeBit(type);
            }
            touched.clear();
        }
    }
    const auto mode = static_cast<size_t>(type);
    auto& dispatches = areaDispatches_[mode];
    if (dispatches.empty()) return;
    dispatches.clear();
    changedAreaDispatches_ |= static_cast<uint8_t>(1u << mode);
}

void GpuStaticRenderer::onArea(const GJBaseGameLayer* layer, const EnterEffectInstance& instance, CCPoint center,
                              GJAreaActionType type, bool targetGroups, std::optional<std::array<int32_t, 4>> sections) {

    if (layer_ != layer || pendingAreas_.empty()) return;
    if (targetGroups) return;
    const auto group = areaGroupToCombos_.find(instance.m_targetGroupIndex > 0
        ? -instance.m_targetGroupIndex : instance.m_targetID);
    if (group == areaGroupToCombos_.end() || !instance.m_gameObject) return;
    recordAreaDispatch(instance, center, type, group->second, sections);
}

void GpuStaticRenderer::recordAreaDispatch(const EnterEffectInstance& instance, CCPoint center,
                                           GJAreaActionType type, std::span<const uint32_t> combos,
                                           std::optional<std::array<int32_t, 4>> sections,
                                           std::optional<float> linkedProgress) {
    const auto& effect = *instance.m_gameObject;
    if (!supportsArea(effect)) return;
    const auto mode = static_cast<size_t>(type);
    AreaStep step{
        {center.x, center.y, instance.m_length, instance.m_deadzone},
        {instance.m_modFront, instance.m_modBack, instance.m_tint, static_cast<float>(effect.m_directionType)},
        {}, (static_cast<uint32_t>(mode) << 8u) | (effect.m_inbound ? 1u : 0u),
        {instance.m_lengthVariance, instance.m_offsetVariance, instance.m_offsetYVariance, 0.0f},
        {-1.0f, 0.0f, 0.0f, 0.0f}, {},
    };
    if (linkedProgress) {
        step.flags |= 64u;
        step.range[2] = *linkedProgress;
    }
    if (sections) {
        step.flags |= 128u;
        step.sections = *sections;
    }
    if ((areaModeBit(type) & kAreaGeometry) != 0u) {
        const auto setEasing = [](float* dst, int buffer, EasingType kind, float rate) {
            dst[0] = buffer == -2 ? -static_cast<float>(kind) : static_cast<float>(buffer);
            dst[1] = rate;
        };
        setEasing(step.easingAndFactorVariance, effect.m_easingInBuffer, effect.m_easingInType, effect.m_easingInRate);
    }
    switch (type) {
        case GJAreaActionType::Move:
            if (effect.m_xyMode) {
                step.flags |= 2u;
                step.values[0] = instance.m_moveX;
                step.values[1] = instance.m_moveY;
                step.easingAndFactorVariance[2] = instance.m_moveXVariance;
                step.easingAndFactorVariance[3] = instance.m_moveYVariance;
            } else {
                step.values[0] = instance.m_moveDistance;
                step.easingAndFactorVariance[2] = instance.m_moveDistanceVariance;
                if (effect.m_relative) {
                    step.flags |= 4u;
                    step.values[1] = std::max(0.0f, instance.m_relativeFade);
                } else if (instance.m_moveAngleVariance != 0.0f) {
                    step.flags |= 8u;
                    step.values[1] = instance.m_moveAngle;
                    step.easingAndFactorVariance[3] = instance.m_moveAngleVariance;
                } else {
                    const auto direction = CCPoint::forAngle((instance.m_moveAngle - 90.0f) * 0.01745329238474369f);
                    step.values[1] = direction.x;
                    step.values[2] = direction.y;
                }
            }
            break;
        case GJAreaActionType::Rotate:
            step.values[0] = instance.m_rotation;
            step.easingAndFactorVariance[2] = instance.m_rotationVariance;
            break;
        case GJAreaActionType::Scale:
            step.values[0] = instance.m_scaleX;
            step.values[1] = instance.m_scaleY;
            step.easingAndFactorVariance[2] = instance.m_scaleXVariance;
            step.easingAndFactorVariance[3] = instance.m_scaleYVariance;
            break;
        case GJAreaActionType::Fade:
            step.values[0] = instance.m_fromOpacity;
            step.values[1] = instance.m_toOpacity - instance.m_fromOpacity;
            break;
        case GJAreaActionType::Tint:
            if (effect.m_pulseMainOnly) step.flags |= 16u;
            if (effect.m_pulseDetailOnly) step.flags |= 32u;
            if (effect.m_hsvEnabled) {
                const auto& hsv = instance.m_hsvValue;
                step.values[0] = hsv.h;
                step.values[1] = hsv.s;
                step.values[2] = hsv.v;
                step.flags |= 2u | (hsv.absoluteSaturation ? 4u : 0u) | (hsv.absoluteBrightness ? 8u : 0u);
            } else {
                const int channel = effect.m_tintChannelID;
                const auto* sprite = channel == 0 || channel == 1010 || channel == 1011
                    ? nullptr : findColorSprite(*layer_->m_effectManager, channel);

                const auto color = channel == 1010 ? ccBLACK : sprite ? sprite->m_copyColor : ccWHITE;
                step.values[0] = color.r;
                step.values[1] = color.g;
                step.values[2] = color.b;
            }
            break;
    }
    areaUsesEasing_ |= step.easingAndFactorVariance[0] >= 0.0f;
    areaDispatches_[mode].push_back({step, combos, linkedProgress ? 0 : instance.m_targetID});
    changedAreaDispatches_ |= static_cast<uint8_t>(1u << mode);
    if (areaJournalModes_ & areaModeBit(type)) {
        const bool side = !linkedProgress && separateAreaEasing(effect);
        journalAreaStep(type, areaDispatches_[mode].back(), side ? &instance : nullptr);
    }
}

void GpuStaticRenderer::journalAreaStep(GJAreaActionType type, const AreaDispatch& dispatch,
                                        const EnterEffectInstance* side) {
    const auto& [step, combos, targetGroup] = dispatch;
    const bool journalScale = type == GJAreaActionType::Scale;
    const auto first = areaJournalSteps_.size();
    TransformStep transform{};
    transform.operation = journalScale ? TransformOperation::ApplyAreaScale : TransformOperation::ApplyAreaRotate;
    transform.move[0] = static_cast<double>(first);
    const AreaSideRoutes* routes = nullptr;
    if (side) {
        const auto& effect = *side->m_gameObject;
        auto found = areaSideRoutes_.find(&effect);
        if (found == areaSideRoutes_.end()) return;
        routes = &found->second;
        transform.angle = side->m_reversed ? -1.0f : 1.0f;
        transform.pivot[0] = std::bit_cast<float>(side->m_startOrder);
        transform.pivot[1] = std::bit_cast<float>(side->m_easeIndex);
        transform.affine[2] = effect.m_easingOutBuffer == -2
            ? -static_cast<float>(effect.m_easingOutType) : static_cast<float>(effect.m_easingOutBuffer);
        transform.affine[3] = effect.m_easingOutRate;
        areaUsesEasing_ |= effect.m_easingOutBuffer >= 0;
    }
    for (const auto combo : combos) {
        if (routes) {
            const auto route = routes->find(combo);
            if (route == routes->end()) continue;
            transform.move[1] = static_cast<double>(route->second);
        }
        const auto& state = comboCpu_[combo];

        const bool combined = type == GJAreaActionType::Rotate && state.journalsAreaScale &&
            ((step.flags & 64u) || state.journalsPosition);
        const bool apply = combined || (journalScale ? state.journalsAreaScale :
            type == GJAreaActionType::Rotate && state.journalsAreaRotate);
        const bool trackVisit = state.tracksAreaVisits || state.tracksScaleBounds || state.tracksAreaMove || state.journalsPosition;
        if (!trackVisit && !apply) continue;
        if (areaJournalSteps_.size() == first) areaJournalSteps_.push_back(step);

        if (!state.journalsPosition || !(areaResetModes_[combo] & kVisitedGeometry)) syncReplayAnchor(combo);

        const auto repeats = groupVisitCount(state, targetGroup);
        for (uint16_t r = 0; r < repeats; ++r) {
            if (trackVisit) {
                auto visit = transform;
                visit.operation = TransformOperation::VisitAreaGeometry;
                visit.affine[0] = state.tracksAreaMove ? 1.0f : 0.0f;
                queueTransformStep(combo, visit);
            }
            if (apply) {
                auto action = transform;
                if (combined) action.operation = TransformOperation::ApplyAreaScale;
                queueTransformStep(combo, action);
            }
        }
        if (trackVisit && !(areaResetModes_[combo] & kVisitedGeometry)) {
            areaResetModes_[combo] |= kVisitedGeometry;
            areaVisits_.push_back(combo);
        }
        if (!apply) continue;
        const auto reset = combined ? GJAreaActionType::Scale : type;
        if (!(areaResetModes_[combo] & areaModeBit(reset))) {
            areaResetModes_[combo] |= areaModeBit(reset);
            (reset == GJAreaActionType::Scale ? areaScaleJournalCombos_ : areaRotateJournalCombos_).push_back(combo);
        }
    }
}

void GpuStaticRenderer::onLinkedMove(CCArray* targets, float dx, float dy) {
    const auto found = linkedAreaCombos_.find(targets);
    if (found == linkedAreaCombos_.end()) return;
    AreaStep step{};
    step.range[0] = dx;
    step.range[1] = dy;
    step.flags = 64u;
    constexpr auto type = GJAreaActionType::Move;
    if (areaJournalModes_ & areaModeBit(type)) journalAreaStep(type, {step, found->second});
    if (dx == 0.0f && dy == 0.0f) return;
    areaDispatches_[static_cast<size_t>(type)].push_back({step, found->second});
    changedAreaDispatches_ |= areaModeBit(type);
}

void GpuStaticRenderer::onLinkedArea(const GJBaseGameLayer* layer, CCArray* targets, GJAreaActionType type,
                                     float angle) {
    if (layer_ != layer || pendingAreas_.empty()) return;
    const auto found = linkedAreaCombos_.find(targets);
    if (found == linkedAreaCombos_.end()) return;

    const auto affine = layer->m_areaTransformNode->nodeToParentTransform();
    const auto mode = static_cast<size_t>(type);
    const AreaStep step{
        {affine.tx, affine.ty, 0.0f, 0.0f},
        {affine.a, affine.b, affine.c, affine.d},
        {angle, 0.0f, 0.0f}, (static_cast<uint32_t>(mode) << 8u) | 64u,
        {}, {}, {},
    };
    areaDispatches_[mode].push_back({step, found->second});
    if (areaJournalModes_ & areaModeBit(type)) journalAreaStep(type, areaDispatches_[mode].back());
    changedAreaDispatches_ |= static_cast<uint8_t>(1u << mode);
}

void GpuStaticRenderer::prepareAreaCombos() {
    const auto changed = std::exchange(changedAreaDispatches_, 0);
    const auto refreshLinked = [&](uint32_t combo) {
        if (sectionTiles_.empty() || !comboCpu_[combo].linkedArea) return;
        const auto [start, count] = comboBoundRanges_[combo];
        for (uint32_t i = start, end = start + count; i < end; ++i) markSectionTileDirty(sectionBounds_[i].tile);
    };
    for (size_t mode = 0; mode < areaDispatches_.size(); ++mode) {
        const auto bit = static_cast<uint8_t>(1u << mode);
        if (!(changed & bit)) continue;
        auto& active = activeAreaCombos_[mode];
        for (const auto combo : active) {
            if (bit & kAreaGeometry) refreshLinked(combo);
            pendingAreas_[combo][mode].clear();
            activeAreaModes_[combo] &= ~bit;
        }
        active.clear();

        for (const auto& dispatch : areaDispatches_[mode]) {
            for (const auto combo : dispatch.combos) {
                auto& steps = pendingAreas_[combo][mode];
                if (steps.empty()) {
                    if (bit & kAreaGeometry) refreshLinked(combo);
                    active.push_back(combo);
                    activeAreaModes_[combo] |= bit;
                }
                const auto repeats = groupVisitCount(comboCpu_[combo], dispatch.targetGroup);
                if (repeats == 1) steps.push_back(dispatch.step);
                else steps.insert(steps.end(), repeats, dispatch.step);
                if (mode == static_cast<size_t>(GJAreaActionType::Move) && comboCpu_[combo].tracksAreaMove)
                    steps.back().flags |= 16u;
            }
        }
    }
}

void GpuStaticRenderer::onLinkedVisual(const GJBaseGameLayer* layer, EnterEffectInstance& instance,
                                       CCPoint center, GJAreaActionType type) {
    if (layer_ != layer || linkedVisuals_.empty() || !instance.m_gameObject) return;
    const auto found = linkedVisuals_.find(instance.m_targetGroupIndex);
    if (found == linkedVisuals_.end()) return;
    for (const auto& sample : found->second) {
        if (!sample.pivot->m_isActivated) continue;
        bool show = false;
        const float progress = layer_->getAreaObjectValue(&instance, sample.pivot, center, show);
        if (type == GJAreaActionType::Fade || progress < 1.0f)
            recordAreaDispatch(instance, center, type, sample.combos, std::nullopt, progress);
    }
}

void GpuStaticRenderer::onAreaFade(const GJBaseGameLayer* layer, std::vector<EnterEffectInstance>& effects) {
    if (layer_ != layer || !hasArea_) return;

    const uint32_t areaCounter = layer_->m_gameState.m_commandIndex;
    if (!hasAreaFadeState_ && areaCounter != 0 && areaCounter == lastAreaFadeCounter_) return;
    lastAreaFadeCounter_ = areaCounter;

    std::optional<CCPoint> screenCenter;
    for (auto& instance : effects) {
        if (instance.m_paused || !instance.m_gameObject) continue;
        const auto group = areaGroupToCombos_.find(instance.m_targetGroupIndex > 0
            ? -instance.m_targetGroupIndex : instance.m_targetID);
        if (group == areaGroupToCombos_.end() && !linkedVisuals_.contains(instance.m_targetGroupIndex)) continue;
        const int centerId = instance.m_gameObject->m_specialTarget != 0
            ? instance.m_gameObject->m_specialTarget : instance.m_centerID;
        CCPoint center;
        if (centerId == -1 || centerId == -2) {
            auto* player = centerId == -2 && layer_->m_gameState.m_isDualMode ? layer_->m_player2 : layer_->m_player1;
            center = player->getPosition();
        } else if (centerId == -3) {

            if (!screenCenter) {
                const auto size = CCDirector::sharedDirector()->getWinSize();
                const auto& state = layer_->m_gameState;
                screenCenter = state.m_cameraPosition + CCPoint{
                    (size.width / state.m_cameraZoom) * 0.5f,
                    (size.height / state.m_cameraZoom) * 0.5f,
                };
            }
            center = *screenCenter;
        } else if (centerId >= 0) {
            if (auto* object = layer_->tryGetMainObject(centerId)) center = object->getRealPosition();
        } else {
            continue;
        }
        center.x += instance.m_offset;
        center.y += instance.m_offsetY;
        if (group != areaGroupToCombos_.end())
            recordAreaDispatch(instance, center, GJAreaActionType::Fade, group->second);
        onLinkedVisual(layer, instance, center, GJAreaActionType::Fade);
    }
}

void GpuStaticRenderer::queueTransformStep(uint32_t index, const TransformStep& step) {
    auto& commands = pendingTransforms_[index];
    if (commands.empty()) pendingTransformCombos_.push_back(index);
    commands.push_back(step);
    const auto op = step.operation;
    uint8_t flags = 0;
    if (movesSectionBounds(op)) flags |= kJournalMovesBounds;
    if (op != TransformOperation::Move && op != TransformOperation::SampleAnchorPosition &&
        op != TransformOperation::FollowPlayerY) {
        flags |= kJournalRefreshesMargin;
    }
    pendingComboBoundsFlags_[index] |= flags;
}

void GpuStaticRenderer::buildSectionBounds(std::span<const GpuSprite> sprites,
                                            std::span<const setup::SortedBatch> batches) {
    if (!buildSectionBounds_) return;
    chunkSectionsValid_ = false;
    staticSectionFactors_ = {layer_->m_sectionXFactor, layer_->m_sectionYFactor};
    sectionBounds_.clear();
    sectionTiles_.clear();
    activationCombos_.clear();
    affineTilesByCombo_.clear();
    sectionTilesDirty_ = true;
    comboBoundRanges_.assign(comboCpu_.size(), {});
    tileBoundIndices_.clear();
    comboHasMarginBounds_.assign(comboCpu_.size(), 0);
    scaleMarginEntries_.clear();
    hasUnboundedTiles_ = false;
    std::vector<uint8_t> seenMarginCombo(comboCpu_.size(), 0);
    std::vector<SectionBounds> rawBounds;
    std::vector<uint32_t> rawBoundCombo;
    std::vector<uint32_t> comboCounts(comboCpu_.size(), 0);
    chunkCombos_.clear();
    chunkExtraColors_.clear();
    alwaysActiveExtraColorSlots_.clear();
    retiringColorTiles_.clear();
    comboSeenFrame_.assign(comboCpu_.size(), 0);
    selectedCombos_.reserve(representativeCombos_.size());
    selectedAreaCombos_.reserve(areaCombos_.size());
    if (!extraColorSlots_.empty() && !denseColorRanges_.empty()) {
        std::vector<uint8_t> seenAlways(extraColorSlots_.size(), 0);
        const uint32_t extraEnd = static_cast<uint32_t>(kColorChannelCount + extraColorSlots_.size());
        auto addAlways = [&](auto&& self, uint32_t slot) -> void {
            if (slot < kColorChannelCount || slot >= extraEnd) return;
            const uint32_t idx = slot - static_cast<uint32_t>(kColorChannelCount);
            if (seenAlways[idx]) return;
            seenAlways[idx] = 1;
            const auto& slotEntry = extraColorSlots_[idx];
            self(self, slotEntry.baseSlot);
            if (slotEntry.opacitySlot != UINT32_MAX) self(self, slotEntry.opacitySlot);
            alwaysActiveExtraColorSlots_.push_back(slot);
        };
        for (const auto& range : denseColorRanges_) addAlways(addAlways, range.sourceSlot);
    }
    if (hasArea_) {
        activeAreaMoveBounds_.resize(comboCpu_.size());
        unboundedAreaMoves_.clear();
        areaMoveBoundsDirty_ = true;
    }
    std::vector<uint32_t> lastBound(comboCpu_.size(), UINT32_MAX);
    std::vector<uint32_t> lastTile(comboCpu_.size(), UINT32_MAX);
    std::vector<uint32_t> lastColorTile(extraColorSlots_.size(), UINT32_MAX);

    struct BatchTiles {
        std::vector<SectionTile> tiles;
        size_t unbounded = 0, margin = 0;
    };
    std::vector<BatchTiles> outputs(batches.size());
    std::atomic<size_t> nextBatch = 0;
    const auto workers = setup::initWorkerCount(sprites.size(), 32768);
    const auto fpControl = captureFpControl();
    setup::runInitWorkers(workers, [&](size_t) {
        const WorkerFp workerFp(fpControl);
        for (;;) {
            const auto index = nextBatch.fetch_add(1, std::memory_order_relaxed);
            if (index >= batches.size()) break;
            const auto& batch = batches[index];
            auto& output = outputs[index];
            output.tiles.reserve(batch.count / kSectionTileSize + 1);
            const uint32_t limit = batch.first + batch.count;
            auto depth = std::lower_bound(detailDepths_.begin(), detailDepths_.end(), batch.first,
                [](const auto& range, uint32_t offset) { return range.end <= offset; });
            for (auto first = batch.first; first < limit;) {
                auto last = std::min(first + kSectionTileSize, limit);

                while (depth != detailDepths_.end() && depth->end <= first) ++depth;
                const bool ordered = depth != detailDepths_.end() && depth->first <= first;
                if (depth != detailDepths_.end()) last = std::min(last, ordered ? depth->end : depth->first);
                const bool screen = (sprites[first].flags & kScreenSpace) == kScreenSpace;
                const auto& head = comboCpu_[sprites[first].comboIndex];
                const bool activationOnly = screen || head.linkedVisibility;
                const bool sampled = replayTransforms_ && head.sampleActivation;
                const bool linked = head.linkedArea;
                auto end = first + 1;
                for (; end < last; ++end) {
                    if (((sprites[end].flags & kScreenSpace) == kScreenSpace) != screen) break;
                    if (activationOnly) {
                        if (sprites[end].comboIndex != sprites[first].comboIndex) break;
                        continue;
                    }
                    const auto& next = comboCpu_[sprites[end].comboIndex];
                    if (sampled != (replayTransforms_ && next.sampleActivation)) break;
                    if (next.linkedVisibility || next.linkedArea != linked) break;
                    if ((ordered || end - first >= 8) && std::abs(sprites[end].liveCenter[0] - sprites[end - 1].liveCenter[0]) *
                        staticSectionFactors_[0] >= 2 * kSectionsPerBucket) break;
                }
                auto& entry = output.tiles.emplace_back();
                entry.sprites = {first, end - first};
                entry.sections = kEmptySections;
                if (activationOnly || sampled) {
                    entry.activationOnly = true;
                    first = end;
                    continue;
                }
                for (auto i = first; i < end; ++i) {
                    const auto& sprite = sprites[i];
                    const auto combo = sprite.comboIndex;
                    const auto& state = comboCpu_[combo];
                    const bool exact = (sprite.flags & kSpriteAffineReplay) != 0;
                    const bool edge = (sprite.flags & (kEnterAffine | kExactEdgeFade)) != 0;
                    const bool areaScale = (state.areaModes & areaModeBit(GJAreaActionType::Scale)) != 0;
                    const bool updatesMargin = exact && edge && ((sprite.flags & kSpriteReplayScale) || areaScale);

                    const bool continuousMargin = updatesMargin && (!shaderLevel_ || !state.rep ||
                        (!state.linkedArea && !state.journalsAreaScale && (state.areaModes &
                            (areaModeBit(GJAreaActionType::Scale) | areaModeBit(GJAreaActionType::Rotate)))));
                    const double x = sprite.liveCenter[0];
                    const double y = sprite.liveCenter[1];
                    const auto sections = sectionSpan({x, y, x, y}, staticSectionFactors_);
                    if ((!exact && combo) || continuousMargin || state.sampleActivation ||
                        sections == kUnboundedSections ||
                        (!edge && sprite.radius > kRetainedAreaRect && (!std::isfinite(sprite.positionOffset[0]) || !std::isfinite(sprite.positionOffset[1])))) {
                        entry.sections = kUnboundedSections;
                        ++output.unbounded;
                        output.margin += continuousMargin;
                        break;
                    }
                }
                first = end;
            }
        }
    });
    size_t unboundedTiles = 0, scaleMarginTiles = 0, totalTiles = 0;
    for (const auto& output : outputs) totalTiles += output.tiles.size();
    sectionTiles_.reserve(totalTiles);
    for (const auto& output : outputs) {
        unboundedTiles += output.unbounded;
        scaleMarginTiles += output.margin;
        sectionTiles_.insert(sectionTiles_.end(), output.tiles.begin(), output.tiles.end());
    }
    const auto tileCount = sectionTiles_.size();
    dirtySectionTiles_.clear();
    dirtySectionTiles_.reserve(tileCount);
    sectionTileBuckets_.clear();
    sectionTileWords_.assign((tileCount + kSectionTileWordBits - 1) / kSectionTileWordBits, {});
    std::unordered_map<uint32_t, size_t> activationIndex;
    const uint32_t extraColorEnd = static_cast<uint32_t>(kColorChannelCount + extraColorSlots_.size());
    constexpr uint32_t kColorReplayFlags = kOwnKeyframeAxes | kPendingHeldFrame;
    for (uint32_t tile = 0; tile < tileCount; ++tile) {
        const auto start = static_cast<uint32_t>(rawBounds.size());
        const auto firstCombo = static_cast<uint32_t>(chunkCombos_.size());
        const auto firstColor = static_cast<uint32_t>(chunkExtraColors_.size());
        auto& entry = sectionTiles_[tile];
        entry.bounds.start = start;
        entry.combos.start = firstCombo;
        entry.extraColors.start = firstColor;
        const auto first = entry.sprites.start;
        const auto end = first + entry.sprites.count;
        auto addColorSlot = [&](auto&& self, uint32_t slot) -> void {
            if (slot < kColorChannelCount || slot >= extraColorEnd) return;
            const uint32_t idx = slot - static_cast<uint32_t>(kColorChannelCount);
            if (lastColorTile[idx] == tile) return;
            lastColorTile[idx] = tile;
            const auto& slotEntry = extraColorSlots_[idx];
            self(self, slotEntry.baseSlot);
            if (slotEntry.opacitySlot != UINT32_MAX) self(self, slotEntry.opacitySlot);
            chunkExtraColors_.push_back(slot);
        };
        for (auto i = first; i < end; ++i) {
            const auto& sprite = sprites[i];
            const auto combo = sprite.comboIndex;
            const auto& state = comboCpu_[combo];
            if ((state.rep || comboRepRoutes_[combo].hasArea) && lastTile[combo] != tile) {
                lastTile[combo] = tile;
                chunkCombos_.push_back(combo);
            }
            const uint32_t rawColor = sprite.colorChannel & ~kColorReplayFlags;
            if (rawColor >= kColorChannelCount && rawColor < extraColorEnd) {
                addColorSlot(addColorSlot, rawColor);
            }
        }
        entry.combos.count = static_cast<uint32_t>(chunkCombos_.size()) - firstCombo;
        entry.extraColors.count = static_cast<uint32_t>(chunkExtraColors_.size()) - firstColor;
        if (entry.activationOnly) {
            const auto firstComboIndex = sprites[first].comboIndex;
            const auto& state = comboCpu_[firstComboIndex];
            if ((sprites[first].flags & kScreenSpace) == kScreenSpace || state.linkedVisibility) {
                auto [it, added] = activationIndex.try_emplace(firstComboIndex, activationCombos_.size());
                if (added) activationCombos_.push_back({state.rep, {}, state.linkedVisibility});
                activationCombos_[it->second].tiles.push_back(tile);
            } else {

                if (affineTilesByCombo_.empty()) affineTilesByCombo_.resize(comboCpu_.size());
                for (const auto combo : std::span(chunkCombos_).subspan(firstCombo, entry.combos.count))
                    affineTilesByCombo_[combo].push_back(tile);
            }
            continue;
        }
        if (entry.sections == kUnboundedSections) {
            hasUnboundedTiles_ = true;
            sectionTileWords_[tile / kSectionTileWordBits].wide |= sectionTileBit(tile);
            continue;
        }
        entry.staticSections = kEmptySections;
        for (auto i = first; i < end; ++i) {
            const auto& sprite = sprites[i];
            const bool edge = (sprite.flags & (kEnterAffine | kExactEdgeFade)) != 0;
            const double x = sprite.liveCenter[0];
            const double y = sprite.liveCenter[1];
            const double padding = edge ? 70.0 + std::abs(double(sprite.positionOffset[0])) : 0.0;
            if (sprite.comboIndex == 0) {
                const std::array padded{x - padding, y - padding, x + padding, y + padding};
                includeBounds(entry.staticSections, sectionSpan(padded, staticSectionFactors_));
                continue;
            }
            const std::array center{x, y, x, y};
            const float offsetX = edge || sprite.radius <= kRetainedAreaRect ? 0.0f : sprite.positionOffset[0];
            const float offsetY = edge ? 0.0f : sprite.positionOffset[1];
            const std::array offset{offsetX, offsetY, offsetX, offsetY};
            const auto& state = comboCpu_[sprite.comboIndex];
            const bool scaleJournal = (state.linkedArea || state.journalsAreaScale) &&
                (state.areaModes & areaModeBit(GJAreaActionType::Scale));
            const bool updatesMargin = edge && ((sprite.flags & kSpriteReplayScale) || scaleJournal) &&
                (sprite.flags & kSpriteAffineReplay);
            if (updatesMargin && !seenMarginCombo[sprite.comboIndex]) {
                seenMarginCombo[sprite.comboIndex] = 1;
                comboHasMarginBounds_[sprite.comboIndex] = 1;
                scaleMarginEntries_.push_back({state.rep, sprite.comboIndex, 0});
            }
            const uint8_t flags = ((sprite.flags & kSpriteIgnoreMoveX) ? kFixedX : kMoveX) |
                ((sprite.flags & kSpriteReplayScale) ? kPivotScale : kFixedScale) |
                (updatesMargin ? kRefreshMargin : 0u);
            auto& last = lastBound[sprite.comboIndex];
            if (last == UINT32_MAX || last < start) {
                last = static_cast<uint32_t>(rawBounds.size());
                const auto& moveLimit = state.areaMoveLimit;
                const std::array totalPad{
                    padding + moveLimit[0] + (moveLimit[0] != 0.0 ? 1.0 : 0.0),
                    padding + moveLimit[1] + (moveLimit[1] != 0.0 ? 1.0 : 0.0),
                };
                rawBounds.push_back({center, totalPad, kEmptySections,
                                     tile, state.linkedArea ? sprite.comboIndex : 0u, flags,
                                     offset, padding});
                rawBoundCombo.push_back(sprite.comboIndex);
                ++comboCounts[sprite.comboIndex];
            } else {
                auto& bounds = rawBounds[last];
                includeBounds(bounds.center, center);
                includeBounds(bounds.pivotOffset, offset);
                if (padding > bounds.padding) {
                    const auto& moveLimit = state.areaMoveLimit;
                    bounds.padding = padding;
                    bounds.totalPad[0] = padding + moveLimit[0] + (moveLimit[0] != 0.0 ? 1.0 : 0.0);
                    bounds.totalPad[1] = padding + moveLimit[1] + (moveLimit[1] != 0.0 ? 1.0 : 0.0);
                }
                bounds.motionFlags |= flags;
            }
        }
        entry.bounds.count = static_cast<uint32_t>(rawBounds.size()) - start;
        for (uint32_t bi = start; bi < start + entry.bounds.count; ++bi) {
            auto& bound = rawBounds[bi];
            if (!bound.linkedCombo) {
                const std::array padded{
                    bound.center[0] - bound.totalPad[0], bound.center[1] - bound.totalPad[1],
                    bound.center[2] + bound.totalPad[0], bound.center[3] + bound.totalPad[1],
                };
                bound.cachedSections = sectionSpan(padded, staticSectionFactors_);
            }
        }
        markSectionTileDirty(tile);
    }
    sectionBounds_.resize(rawBounds.size());
    tileBoundIndices_.resize(rawBounds.size());
    uint32_t cursor = 0;
    for (size_t c = 0; c < comboCounts.size(); ++c) {
        comboBoundRanges_[c] = {cursor, comboCounts[c]};
        cursor += comboCounts[c];
    }
    std::vector<uint32_t> writePos(comboCounts.size());
    for (size_t c = 0; c < comboCounts.size(); ++c) writePos[c] = comboBoundRanges_[c].start;
    for (uint32_t oldIdx = 0; oldIdx < rawBounds.size(); ++oldIdx) {
        const uint32_t dst = writePos[rawBoundCombo[oldIdx]]++;
        sectionBounds_[dst] = rawBounds[oldIdx];
        tileBoundIndices_[oldIdx] = dst;
    }
    if (stageProfile()) {
        log::info("GPU section tiles: {} total, {} always dispatched ({} with scale-dependent fade margins)",
                  tileCount, unboundedTiles, scaleMarginTiles);
    }
}

static constexpr uint8_t kRotationDisk = 1u << 5;

void GpuStaticRenderer::saveSectionSnapshot(SectionSnapshot& state) const {
    state.centers.resize(sectionBounds_.size());
    state.disks.resize(sectionBounds_.size());
    for (size_t i = 0; i < sectionBounds_.size(); ++i) {
        state.centers[i] = sectionBounds_[i].center;
        state.disks[i] = sectionBounds_[i].motionFlags & kRotationDisk;
    }
    state.unbounded.clear();
    for (uint32_t i = 0; i < sectionTiles_.size(); ++i)
        if (sectionTiles_[i].sections == kUnboundedSections) state.unbounded.push_back(i);
}

void GpuStaticRenderer::restoreSectionSnapshot(const SectionSnapshot& state) {
    if (sectionTiles_.empty()) return;
    GpuStageTimer timer(stageProfile(), GpuStage::resetBounds);
    for (size_t i = 0; i < sectionBounds_.size(); ++i) {
        auto& bound = sectionBounds_[i];
        bound.center = state.centers[i];
        bound.motionFlags = (bound.motionFlags & ~kRotationDisk) | state.disks[i];
        if (!bound.linkedCombo) {
            const std::array padded{
                bound.center[0] - bound.totalPad[0], bound.center[1] - bound.totalPad[1],
                bound.center[2] + bound.totalPad[0], bound.center[3] + bound.totalPad[1],
            };
            bound.cachedSections = sectionSpan(padded, staticSectionFactors_);
        }
    }
    dirtySectionTiles_.clear();
    sectionTileBuckets_.clear();
    std::ranges::fill(sectionTileWords_, SectionTileWord{});
    for (auto& entry : scaleMarginEntries_) entry.visible = 0;
    hasUnboundedTiles_ = !state.unbounded.empty();
    unboundedAreaMoves_.clear();
    areaMoveBoundsDirty_ = hasArea_;
    sectionTilesDirty_ = true;
    selectedSectionsValid_ = false;
    retiringColorTiles_.clear();
    if (!slotOnScreenCount_.empty()) {
        std::ranges::fill(slotOnScreenCount_, uint32_t{0});
        for (const uint32_t slot : alwaysActiveExtraColorSlots_) {
            slotOnScreenCount_[slot - static_cast<uint32_t>(kColorChannelCount)] = 1;
        }
    }
    for (auto& tile : sectionTiles_) {

        const auto active = tile.activeMembers;
        const bool activationOnly = tile.activationOnly;
        const auto staticSections = tile.staticSections;
        tile = SectionTile{tile.sprites, tile.bounds, tile.combos, tile.extraColors, kEmptySections, staticSections};
        tile.activationOnly = activationOnly;
        tile.activeMembers = active;
    }
    for (const auto i : state.unbounded) {
        sectionTiles_[i].sections = kUnboundedSections;
        sectionTileWords_[i / kSectionTileWordBits].wide |= sectionTileBit(i);
    }
    for (uint32_t i = 0; i < sectionTiles_.size(); ++i)
        if (!sectionTiles_[i].activationOnly && sectionTiles_[i].sections != kUnboundedSections) markSectionTileDirty(i);
}

void GpuStaticRenderer::rebuildSectionBoundsFromCenters(
    std::span<const std::array<double, 2>> centers, std::span<const uint8_t> scaledSprites, SectionSnapshot& out) {
    if (sectionTiles_.empty()) {
        out = {};
        return;
    }
    restoreSectionSnapshot(initialSections_);
    for (uint32_t combo = 1; combo < comboBoundRanges_.size(); ++combo) {
        const auto [bStart, bCount] = comboBoundRanges_[combo];
        for (uint32_t bi = bStart, bEnd = bStart + bCount; bi < bEnd; ++bi) {
            auto& bound = sectionBounds_[bi];
            const auto& tile = sectionTiles_[bound.tile];
            if (tile.activationOnly || tile.sections == kUnboundedSections) continue;
            std::array<double, 4> box{
                std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(),
                -std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
            };
            bool any = false;
            bool scaled = false;
            const auto end = tile.sprites.start + tile.sprites.count;
            for (uint32_t i = tile.sprites.start; i < end; ++i) {
                if (cpuSprites_[i].comboIndex != combo) continue;
                const auto [x, y] = centers[i];
                includeBounds(box, {x, y, x, y});
                any = true;
                scaled |= scaledSprites[i] != 0u;
            }
            if (!any) continue;
            bound.center = box;
            bound.motionFlags &= ~kRotationDisk;
            if (scaled && (bound.motionFlags & kRefreshMargin)) refreshSectionTileMargin(bound.tile);
            if (!bound.linkedCombo) {
                const std::array padded{
                    bound.center[0] - bound.totalPad[0], bound.center[1] - bound.totalPad[1],
                    bound.center[2] + bound.totalPad[0], bound.center[3] + bound.totalPad[1],
                };
                bound.cachedSections = sectionSpan(padded, staticSectionFactors_);
                if (bound.cachedSections == kUnboundedSections) {
                    setSectionTileSections(bound.tile, kUnboundedSections);
                }
            }
            markSectionTileDirty(bound.tile);
        }
    }
    saveSectionSnapshot(out);
    restoreSectionSnapshot(out);
}

void GpuStaticRenderer::markSectionTileDirty(uint32_t index) {
    auto& tile = sectionTiles_[index];
    if (tile.dirty) return;
    tile.dirty = true;
    dirtySectionTiles_.push_back(index);
}

void GpuStaticRenderer::refreshSectionTileMargin(uint32_t index) {
    auto& tile = sectionTiles_[index];
    if (tile.refreshMargin) return;
    tile.refreshMargin = true;
    sectionTileWords_[index / kSectionTileWordBits].refresh |= sectionTileBit(index);
    sectionTilesDirty_ = true;
}

void GpuStaticRenderer::setSectionTileSections(uint32_t index, const std::array<GLint, 4>& sections) {
    auto& tile = sectionTiles_[index];
    const auto oldSections = std::exchange(tile.sections, sections);
    if (oldSections == sections) return;
    if (sections == kUnboundedSections) hasUnboundedTiles_ = true;

    if (!sectionTilesDirty_ && selectedSectionsValid_ &&
        (overlapSections(oldSections, selectedSections_) != overlapSections(sections, selectedSections_) ||
         overlapSections(oldSections, selectedSectionWindow_) != overlapSections(sections, selectedSectionWindow_))) {
        sectionTilesDirty_ = true;
    }
    if (oldSections[0] == sections[0] && oldSections[2] == sections[2]) return;
    const auto [oldFirst, oldLast] = sectionTileBucketSpan(oldSections);
    const auto [first, last] = sectionTileBucketSpan(sections);
    if (oldFirst == first && oldLast == last) return;

    const auto wordIndex = index / kSectionTileWordBits;
    auto& wide = sectionTileWords_[wordIndex].wide;
    const auto bit = sectionTileBit(index);
    if (first < 0) wide |= bit;
    else if (oldFirst < 0) wide &= ~bit;

    for (auto bucket = std::max(oldFirst, 0); bucket <= oldLast; ++bucket) {
        if (bucket >= first && bucket <= last) continue;
        auto entry = sectionTileBuckets_.find(bucket);
        auto& words = entry->second;
        const auto pos = std::ranges::lower_bound(words, wordIndex, {}, &SectionBucketWord::index);
        pos->tiles &= ~bit;
        if (!pos->tiles) words.erase(pos);
        if (words.empty()) sectionTileBuckets_.erase(entry);
    }
    for (auto bucket = std::max(first, 0); bucket <= last; ++bucket) {
        if (bucket >= oldFirst && bucket <= oldLast) continue;
        auto& words = sectionTileBuckets_[bucket];
        const auto pos = std::ranges::lower_bound(words, wordIndex, {}, &SectionBucketWord::index);
        if (pos != words.end() && pos->index == wordIndex) pos->tiles |= bit;
        else words.insert(pos, {wordIndex, bit});
    }
}

struct PreparedDiskStep {
    double a, b, c, d, scale;
    double abs1MinusA, absC, absB, abs1MinusD;
    double pivotX, pivotY;
    double txConst, tyConst;
    double doubleErrScale, doubleErrConst;
    double floatErrScale, floatErrConst;
    bool isScale;
    bool precise;
};

static PreparedDiskStep prepareDiskStep(const TransformStep& step, bool precise) {
    const double a = precise ? step.move[0] : step.affine[0];
    const double b = precise ? step.move[1] : step.affine[1];
    const double c = precise ? -b : step.affine[2];
    const double d = precise ? a : step.affine[3];

    const double scale = (b == 0.0 && c == 0.0) ? std::max(std::abs(a), std::abs(d)) :
        (a == d && b == -c) ? std::sqrt(a * a + b * b) :
        0.5 * (std::sqrt((a + d) * (a + d) + (b - c) * (b - c)) +
               std::sqrt((a - d) * (a - d) + (b + c) * (b + c)));
    const double translation = std::abs(step.translation[0]) + std::abs(step.translation[1]);
    const double output = std::abs(step.returnOffset[0]) + std::abs(step.returnOffset[1]);
    const double pivotAbs = std::abs(step.pivot[0]) + std::abs(step.pivot[1]);
    constexpr double epsD = 16.0 * std::numeric_limits<double>::epsilon();
    constexpr double epsF = std::numeric_limits<float>::epsilon();
    return {
        a, b, c, d, scale,
        std::abs(1.0 - a), std::abs(c), std::abs(b), std::abs(1.0 - d),
        step.pivot[0], step.pivot[1],
        double(step.translation[0]) + double(step.returnOffset[0]),
        double(step.translation[1]) + double(step.returnOffset[1]),
        epsD * (1.0 + scale),
        epsD * ((1.0 + scale) * pivotAbs + translation + output + 1.0),
        precise ? 0.0 : epsF * (8.0 * scale),
        precise ? 0.0 : epsF * (3.0 * translation + output + 1.0),
        step.operation == TransformOperation::ScaleAroundPivot,
        precise,
    };
}

static void transformSectionDisk(std::array<double, 4>& box, const std::array<float, 4>& offsets,
                                 uint8_t& flags, const PreparedDiskStep& ps) {
    const double ox = (double(offsets[0]) + offsets[2]) * 0.5;
    const double oy = (double(offsets[1]) + offsets[3]) * 0.5;
    const double rx = (box[2] - box[0]) * 0.5;
    const double ry = (box[3] - box[1]) * 0.5;
    const double x = ((box[0] + rx) - ox) - ps.pivotX;
    const double y = ((box[1] + ry) - oy) - ps.pivotY;
    double tx = ps.a * x + ps.c * y + ps.txConst + ox;
    double ty = ps.b * x + ps.d * y + ps.tyConst + oy;
    if (ps.isScale) {
        tx = std::clamp(tx, -10000000.0, 10000000.0);
        ty = std::clamp(ty, -10000000.0, 10000000.0);
    }
    const double radius = (flags & kRotationDisk) ? std::max(rx, ry) : std::sqrt(rx * rx + ry * ry);
    const double dx = offsets[2] - ox;
    const double dy = offsets[3] - oy;
    double next = ps.scale * radius;
    if (dx != 0.0 || dy != 0.0) {

        const double ex = ps.abs1MinusA * dx + ps.absC * dy;
        const double ey = ps.absB * dx + ps.abs1MinusD * dy;
        next += std::sqrt(ex * ex + ey * ey);
    }

    const double local = radius + std::abs(x) + std::abs(y) + dx + dy;
    next += ps.doubleErrScale * (local + std::abs(ox) + std::abs(oy)) + ps.doubleErrConst;

    if (!ps.precise) next += ps.floatErrScale * local + ps.floatErrConst;
    box = {tx - next, ty - next, tx + next, ty + next};
    flags |= kRotationDisk;
}

void GpuStaticRenderer::updateSectionBoundsFromJournal() {
    if (sectionTiles_.empty()) return;

    for (auto& entry : scaleMarginEntries_) {
        const uint8_t visible = !(entry.rep->m_isGroupDisabled || entry.rep->m_isGroupDisabledTemp);
        if (std::exchange(entry.visible, visible) || !visible) continue;
        const auto [start, count] = comboBoundRanges_[entry.combo];
        for (uint32_t i = start, end = start + count; i < end; ++i) {
            const auto& bound = sectionBounds_[i];
            if (!(bound.motionFlags & kRefreshMargin)) continue;
            refreshSectionTileMargin(bound.tile);
        }
    }
    const auto factors = staticSectionFactors_;
    for (const auto combo : pendingTransformCombos_) {
        const auto [bStart, bCount] = comboBoundRanges_[combo];
        if (!bCount) continue;
        const uint32_t bEnd = bStart + bCount;
        const uint8_t flags = pendingComboBoundsFlags_[combo];
        if ((flags & kJournalRefreshesMargin) && comboHasMarginBounds_[combo]) {
            for (uint32_t bi = bStart; bi < bEnd; ++bi) {
                const auto& bound = sectionBounds_[bi];
                if (!(bound.motionFlags & kRefreshMargin)) continue;
                refreshSectionTileMargin(bound.tile);
            }
        }
        if (!(flags & kJournalMovesBounds)) continue;
        const auto& steps = pendingTransforms_[combo];
        for (size_t stepIdx = 0; stepIdx < steps.size(); ++stepIdx) {
            const auto& step = steps[stepIdx];
            const auto op = step.operation;
            if (!movesSectionBounds(op)) continue;
            if (op == TransformOperation::Move) {
                const auto firstMove = stepIdx;
                double sumDx = 0.0, sumDy = 0.0;
                double minDx = 0.0, maxDx = 0.0;
                double absSumX = 0.0, absSumY = 0.0;
                bool allFinite = true;
                while (true) {
                    const auto [dx, dy] = steps[stepIdx].move;
                    if (!std::isfinite(dx) || !std::isfinite(dy)) allFinite = false;
                    sumDx += dx;
                    sumDy += dy;
                    minDx += std::min(dx, 0.0);
                    maxDx += std::max(dx, 0.0);
                    absSumX += std::abs(dx);
                    absSumY += std::abs(dy);
                    if (stepIdx + 1 >= steps.size() || steps[stepIdx + 1].operation != TransformOperation::Move) break;
                    ++stepIdx;
                }
                const bool multiStep = stepIdx > firstMove;
                const double epsX = multiStep ? 4.0 * std::numeric_limits<double>::epsilon() * absSumX : 0.0;
                const double epsY = multiStep ? 4.0 * std::numeric_limits<double>::epsilon() * absSumY : 0.0;
                const bool checkUnbounded = hasUnboundedTiles_;
                for (uint32_t bi = bStart; bi < bEnd; ++bi) {
                    auto& bounds = sectionBounds_[bi];
                    if (checkUnbounded && sectionTiles_[bounds.tile].sections == kUnboundedSections) continue;
                    if (!allFinite) {
                        setSectionTileSections(bounds.tile, kUnboundedSections);
                        continue;
                    }
                    auto& center = bounds.center;
                    const bool mixed = (bounds.motionFlags & kFixedX) != 0;
                    if (bounds.motionFlags & kMoveX) {
                        if (mixed) {
                            bounds.motionFlags &= ~kRotationDisk;
                            center[0] += minDx - epsX;
                            center[2] += maxDx + epsX;
                        } else {
                            center[0] += sumDx - epsX;
                            center[2] += sumDx + epsX;
                        }
                    }
                    center[1] += sumDy - epsY;
                    center[3] += sumDy + epsY;
                    if (!std::isfinite(center[0] + center[1] + center[2] + center[3])) {
                        setSectionTileSections(bounds.tile, kUnboundedSections);
                        continue;
                    }
                    if (!bounds.linkedCombo) {
                        const std::array padded{
                            center[0] - bounds.totalPad[0], center[1] - bounds.totalPad[1],
                            center[2] + bounds.totalPad[0], center[3] + bounds.totalPad[1],
                        };
                        const auto nextSec = sectionSpan(padded, factors);
                        if (nextSec != bounds.cachedSections) {
                            bounds.cachedSections = nextSec;
                            markSectionTileDirty(bounds.tile);
                        }
                    } else {
                        markSectionTileDirty(bounds.tile);
                    }
                }
                continue;
            }
            const bool checkUnbounded = hasUnboundedTiles_;
            auto updateBoundTile = [&](SectionBounds& bounds) {
                const auto& center = bounds.center;
                if (!std::isfinite(center[0] + center[1] + center[2] + center[3])) {
                    setSectionTileSections(bounds.tile, kUnboundedSections);
                    return;
                }
                if (!bounds.linkedCombo) {
                    const std::array padded{
                        center[0] - bounds.totalPad[0], center[1] - bounds.totalPad[1],
                        center[2] + bounds.totalPad[0], center[3] + bounds.totalPad[1],
                    };
                    const auto nextSec = sectionSpan(padded, factors);
                    if (nextSec != bounds.cachedSections) {
                        bounds.cachedSections = nextSec;
                        markSectionTileDirty(bounds.tile);
                    }
                } else {
                    markSectionTileDirty(bounds.tile);
                }
            };
            if (op == TransformOperation::FollowPlayerY) {

                const double weight = step.affine[0];
                const double target = step.affine[1];
                const double errFactor = 4.0 * std::numeric_limits<float>::epsilon() * weight;
                const double targetAbs = std::abs(target) + 1.0;
                const double oneMinusWeight = 1.0 - weight;
                for (uint32_t bi = bStart; bi < bEnd; ++bi) {
                    auto& bounds = sectionBounds_[bi];
                    if (checkUnbounded && sectionTiles_[bounds.tile].sections == kUnboundedSections) continue;
                    auto& center = bounds.center;
                    const double low = center[1], high = center[3];
                    const double error = errFactor * (std::max(std::abs(low), std::abs(high)) + targetAbs);
                    const double middle = (low + high) * 0.5;
                    const double y = middle + (target - middle) * weight;
                    const double radius = (high - low) * 0.5 *
                        ((bounds.motionFlags & kRotationDisk) ? 1.0 : oneMinusWeight) + error;
                    center[1] = y - radius;
                    center[3] = y + radius;
                    updateBoundTile(bounds);
                }
            } else if (op == TransformOperation::SampleAnchorPoseAndPosition || op == TransformOperation::SampleAnchorPosition) {
                const std::array nextCenter{step.move[0], step.move[1], step.move[0], step.move[1]};
                for (uint32_t bi = bStart; bi < bEnd; ++bi) {
                    auto& bounds = sectionBounds_[bi];
                    if (checkUnbounded && sectionTiles_[bounds.tile].sections == kUnboundedSections) continue;
                    bounds.motionFlags &= ~kRotationDisk;
                    bounds.center = nextCenter;
                    updateBoundTile(bounds);
                }
            } else {
                const bool scale = op == TransformOperation::ScaleAroundPivot;
                const bool precise = !scale && (step.move[0] != 0.0 || step.move[1] != 0.0);
                const PreparedDiskStep prepared = prepareDiskStep(step, precise);
                for (uint32_t bi = bStart; bi < bEnd; ++bi) {
                    auto& bounds = sectionBounds_[bi];
                    if (checkUnbounded && sectionTiles_[bounds.tile].sections == kUnboundedSections) continue;
                    if (scale && !(bounds.motionFlags & kPivotScale)) continue;
                    auto& center = bounds.center;
                    const auto& offset = bounds.pivotOffset;
                    if (!scale || ((bounds.motionFlags & (kRotationDisk | kFixedScale)) == kRotationDisk)) {
                        transformSectionDisk(center, offset, bounds.motionFlags, prepared);
                        updateBoundTile(bounds);
                        continue;
                    }
                    bounds.motionFlags &= ~kRotationDisk;

                    const std::array local{
                        static_cast<float>((center[0] - offset[2]) - step.pivot[0]),
                        static_cast<float>((center[1] - offset[3]) - step.pivot[1]),
                        static_cast<float>((center[2] - offset[0]) - step.pivot[0]),
                        static_cast<float>((center[3] - offset[1]) - step.pivot[1]),
                    };
                    const double magnitude = std::max({std::abs(center[0]), std::abs(center[1]),
                                                       std::abs(center[2]), std::abs(center[3])});
                    std::array<double, 4> next;
                    for (size_t i = 0; i < next.size(); ++i) {
                        const auto axis = i % 2;
                        const bool upper = i >= 2;
                        const float a = step.affine[axis];
                        const float b = step.affine[axis + 2];
                        const float x = local[(upper == (a >= 0.0f)) ? 2 : 0];
                        const float y = local[(upper == (b >= 0.0f)) ? 3 : 1];
                        const float position = ((a * x + b * y) + step.translation[axis]) + step.returnOffset[axis];

                        const double error = (magnitude + std::abs(double(position)) +
                            std::abs(double(offset[i])) + 1.0) * (16.0 * std::numeric_limits<double>::epsilon());
                        next[i] = (double(position) + offset[i]) + (upper ? error : -error);
                        next[i] = std::clamp(next[i], -10000000.0, 10000000.0);
                    }
                    if (bounds.motionFlags & kFixedScale) includeBounds(next, center);
                    center = next;
                    updateBoundTile(bounds);
                }
            }
        }
    }
}

void GpuStaticRenderer::updateAreaMoveBounds() {
    if (activeAreaMoveBounds_.empty()) return;
    areaMoveEasings_.clear();

    for (const auto combo : activeAreaCombos_[static_cast<size_t>(GJAreaActionType::Move)])
        activeAreaMoveBounds_[combo] = {};

    if (!areaUsesVariance_) areaVarianceLimit_.reset();
    auto& varianceLimit = areaVarianceLimit_;
    for (const auto& dispatch : areaDispatches_[static_cast<size_t>(GJAreaActionType::Move)]) {
        const auto& step = dispatch.step;
        const auto easing = step.easingAndFactorVariance[0];
        const bool linked = (step.flags & 64u) != 0;
        bool bounded = linked || std::isfinite(easing);
        if (!linked && bounded && easing >= 0.0f) {
            const auto& samples = layer_->m_enterEasingValues;
            bounded = double(easing) + kEnterEasingSampleCount <= samples.size();
            if (bounded) {
                const auto offset = static_cast<size_t>(easing);
                auto known = std::ranges::find(areaMoveEasings_, offset, &std::pair<size_t, bool>::first);
                if (known == areaMoveEasings_.end()) {
                    const auto values = std::span(samples).subspan(offset, kEnterEasingSampleCount);

                    bounded = std::ranges::all_of(values, [](float value) {
                        return std::abs(1.0f - value) <= 1.99f;
                    });
                    areaMoveEasings_.emplace_back(offset, bounded);
                } else {
                    bounded = known->second;
                }
            }
        }
        const auto* variance = step.easingAndFactorVariance + 2;
        if (!varianceLimit && (variance[0] != 0.0f || variance[1] != 0.0f)) {
            varianceLimit = 0.0f;
            const auto& values = layer_->m_varianceValues;
            if (values.size() >= kEffectVarianceCount) {
                for (const auto value : std::span(values).first(kEffectVarianceCount)) {
                    if (!std::isfinite(value)) {
                        *varianceLimit = std::numeric_limits<float>::infinity();
                        break;
                    }
                    *varianceLimit = std::max(*varianceLimit, std::abs(value));
                }
            } else {
                *varianceLimit = std::numeric_limits<float>::infinity();
            }
        }
        const auto amplitude = [&](size_t axis) {
            return 2.0 * (std::abs(double(step.values[axis])) +
                (variance[axis] != 0.0f ? std::abs(double(variance[axis])) * varianceLimit.value_or(0.0f) : 0.0));
        };
        const auto x = amplitude(0);
        std::array displacement{x, x};
        if (linked) {
            displacement = {std::abs(double(step.range[0])), std::abs(double(step.range[1]))};
        } else if (step.flags & 2u) {
            displacement[1] = amplitude(1);
        } else if (step.flags & 4u) {

            displacement = {2.0 * x, 2.0 * x};
            bounded = bounded && std::isfinite(step.values[1]) &&
                std::isfinite(step.range[0]) && std::isfinite(step.range[1]);
        } else if (!(step.flags & 8u)) {
            displacement = {x * std::abs(step.values[1]), x * std::abs(step.values[2])};
        } else {
            bounded = bounded && std::isfinite(step.values[1]) && std::isfinite(varianceLimit.value_or(0.0f));
        }
        bounded = bounded && std::ranges::all_of(displacement, [](double amount) { return std::isfinite(amount); });
        for (const auto combo : dispatch.combos) {
            if (!comboBoundRanges_[combo].count) continue;
            auto& bounds = activeAreaMoveBounds_[combo];
            const auto repeats = groupVisitCount(comboCpu_[combo], dispatch.targetGroup);
            bounds[0] += bounded ? displacement[0] * repeats : std::numeric_limits<double>::infinity();
            bounds[1] += displacement[1] * repeats;
        }
    }
    nextUnboundedAreaMoves_.clear();
    for (const auto combo : activeAreaCombos_[static_cast<size_t>(GJAreaActionType::Move)]) {
        if (!comboBoundRanges_[combo].count) continue;
        const auto& current = activeAreaMoveBounds_[combo];
        const auto& limit = comboCpu_[combo].areaMoveLimit;
        if (comboCpu_[combo].linkedArea || (current[0] <= limit[0] && current[1] <= limit[1])) continue;
        nextUnboundedAreaMoves_.push_back(combo);
    }
    if (nextUnboundedAreaMoves_ == unboundedAreaMoves_) return;
    sectionTilesDirty_ = true;
    const auto updateUnbounded = [this](uint32_t combo, bool add) {
        const auto [start, count] = comboBoundRanges_[combo];
        for (uint32_t i = start, end = start + count; i < end; ++i) {
            const auto tile = sectionBounds_[i].tile;
            auto& count = sectionTiles_[tile].unboundedAreaMoves;
            auto& areaUnbounded = sectionTileWords_[tile / kSectionTileWordBits].areaUnbounded;
            if (add) {
                if (count++ == 0) areaUnbounded |= sectionTileBit(tile);
            } else if (--count == 0) {
                areaUnbounded &= ~sectionTileBit(tile);
            }
        }
    };
    for (const auto combo : unboundedAreaMoves_) updateUnbounded(combo, false);
    unboundedAreaMoves_.swap(nextUnboundedAreaMoves_);
    for (const auto combo : unboundedAreaMoves_) updateUnbounded(combo, true);
}

std::array<double, 2> GpuStaticRenderer::linkedAreaPadding(
    uint32_t combo, const std::array<double, 4>& center) const {
    std::array<double, 2> radius{};
    const auto active = activeAreaModes_[combo];
    for (const auto type : {GJAreaActionType::Scale, GJAreaActionType::Rotate}) {
        if (!(active & areaModeBit(type))) continue;
        for (const auto& step : pendingAreas_[combo][static_cast<size_t>(type)]) {
            if (!(step.flags & 64u)) continue;
            const auto extent = [&](size_t axis) {
                const double pivot = step.range[axis];
                return std::max(std::abs(center[axis] - pivot), std::abs(center[axis + 2] - pivot)) + radius[axis];
            };
            const auto x = extent(0), y = extent(1);
            for (size_t axis = 0; axis < 2; ++axis) {
                const double a = step.shape[axis], b = step.shape[axis + 2];

                const double error = 16.0 * std::numeric_limits<float>::epsilon() *
                    ((1.0 + std::abs(a)) * (x + std::abs(step.range[0])) +
                     (1.0 + std::abs(b)) * (y + std::abs(step.range[1])) + 1.0);
                radius[axis] += std::abs(a - (axis == 0)) * x + std::abs(b - (axis == 1)) * y + error;
            }
        }
    }
    if (active & areaModeBit(GJAreaActionType::Move)) {
        for (size_t axis = 0; axis < 2; ++axis) radius[axis] += activeAreaMoveBounds_[combo][axis];
    }
    return radius;
}

void GpuStaticRenderer::updateDirtySectionTiles() {
    for (const auto index : dirtySectionTiles_) {
        auto& tile = sectionTiles_[index];
        tile.dirty = false;
        if (tile.sections == kUnboundedSections) continue;
        auto sections = tile.staticSections;
        if (sections != kUnboundedSections) {
            const auto indices = std::span(tileBoundIndices_).subspan(tile.bounds.start, tile.bounds.count);
            for (const uint32_t bi : indices) {
                const auto& bound = sectionBounds_[bi];
                if (!bound.linkedCombo) {
                    includeBounds(sections, bound.cachedSections);
                } else {
                    auto padded = bound.center;
                    const auto expansion = linkedAreaPadding(bound.linkedCombo, padded);
                    for (size_t i = 0; i < padded.size(); ++i) {
                        const auto move = expansion[i % 2];
                        const auto pad = bound.padding + move + (move != 0.0 ? 1.0 : 0.0);
                        padded[i] += i < 2 ? -pad : pad;
                    }
                    includeBounds(sections, sectionSpan(padded, staticSectionFactors_));
                }
                if (sections == kUnboundedSections) break;
            }
        }
        setSectionTileSections(index, sections);
    }
    dirtySectionTiles_.clear();
}

void GpuStaticRenderer::updateTileActivation(std::span<const uint32_t> tiles, bool enabled) {
    for (auto index : tiles) {
        auto& count = sectionTiles_[index].activeMembers;
        const bool wasActive = count != 0;
        if (enabled) ++count;
        else --count;
        if (wasActive == (count != 0)) continue;
        sectionTilesDirty_ = true;
        sectionTileWords_[index / kSectionTileWordBits].refresh |= sectionTileBit(index);
    }
}

void GpuStaticRenderer::selectSectionTiles() {
    const auto current = visSnapshot_.valid ? visSnapshot_.sections : playLayerSections(*layer_);
    auto sections = current;
    includeBounds(sections, previousSections_);
    includeBounds(sections, lastChunkSections_);
    const bool sameFactors = staticSectionFactors_ == std::array{layer_->m_sectionXFactor, layer_->m_sectionYFactor};
    const bool canCull = chunkSectionsValid_ && sameFactors;
    updateDirtySectionTiles();

    for (auto& combo : activationCombos_) {
        const bool enabled = comboEnabled(combo.representative, combo.linkedVisibility);
        if (std::exchange(combo.enabled, enabled) == enabled) continue;
        updateTileActivation(combo.tiles, enabled);
    }
    if (canCull && selectedSectionsValid_ && !sectionTilesDirty_ && retiringColorTiles_.empty() &&
        selectedSections_ == current && selectedSectionWindow_ == sections) return;
    if (!retiringColorTiles_.empty()) {
        for (const uint32_t tileIdx : retiringColorTiles_) deactivateTileColors(tileIdx);
        retiringColorTiles_.clear();
    }
    selectedSections_ = current;
    selectedSectionWindow_ = sections;
    selectedSectionsValid_ = canCull;
    sectionTilesDirty_ = false;
    keptSectionRanges_.clear();
    selectedCombos_.clear();
    selectedAffineCombos_.clear();
    selectedAreaCombos_.clear();
    if (++comboSelection_ == 0) {
        std::ranges::fill(comboSeenFrame_, 0);
        ++comboSelection_;
    }
    const auto select = [&](uint32_t index) {
        auto& tile = sectionTiles_[index];
        auto& word = sectionTileWords_[index / kSectionTileWordBits];
        const bool unbounded = tile.unboundedAreaMoves != 0;
        const bool active = tile.activationOnly ? tile.activeMembers != 0 :
            !sameFactors || unbounded || overlapSections(tile.sections, current);
        const bool forceMargin = std::exchange(tile.refreshMargin, false);

        const bool inWindow = tile.activationOnly ? active : unbounded || overlapSections(tile.sections, sections);
        const bool kept = canCull && (forceMargin || tile.wasInSections || inWindow);
        if (kept) {
            if (!tile.colorSelected) activateTileColors(index);
            if (!active) retiringColorTiles_.push_back(index);
            for (const auto combo : std::span(chunkCombos_).subspan(tile.combos.start, tile.combos.count)) {
                if (comboSeenFrame_[combo] == comboSelection_) continue;
                comboSeenFrame_[combo] = comboSelection_;
                const auto& route = comboRepRoutes_[combo];
                if (route.rep) {
                    selectedCombos_.push_back(combo);
                    if (route.anchorPose == AnchorPose::Affine) selectedAffineCombos_.push_back(combo);
                }
                if (route.hasArea) selectedAreaCombos_.push_back(combo);
            }
            const auto [start, count] = tile.sprites;
            if (!keptSectionRanges_.empty() &&
                keptSectionRanges_.back().start + keptSectionRanges_.back().count == start) {
                keptSectionRanges_.back().count += count;
            } else {
                keptSectionRanges_.push_back(tile.sprites);
            }
        } else if (tile.colorSelected) {
            deactivateTileColors(index);
        }
        const bool changedActivity = std::exchange(tile.wasInSections, active) != active;
        if (changedActivity) word.active ^= sectionTileBit(index);
        sectionTilesDirty_ |= forceMargin || changedActivity;
    };

    const auto firstBucket = std::max(sections[0], 0) / kSectionsPerBucket;
    const auto lastBucket = std::max(sections[2], 0) / kSectionsPerBucket;
    if (!canCull || sections[0] > sections[2] || lastBucket - firstBucket >= kMaxTileBuckets) {
        for (uint32_t index = 0; index < sectionTiles_.size(); ++index) select(index);
        for (auto& word : sectionTileWords_) word.refresh = 0;
        return;
    }

    for (auto& word : sectionTileWords_) {
        word.candidates = word.wide | word.areaUnbounded | word.active | std::exchange(word.refresh, 0);
    }
    if (sections[2] >= 0) {
        for (auto bucket = firstBucket; bucket <= lastBucket; ++bucket) {
            const auto entry = sectionTileBuckets_.find(bucket);
            if (entry == sectionTileBuckets_.end()) continue;
            for (const auto& word : entry->second) {
                sectionTileWords_[word.index].candidates |= word.tiles;
            }
        }
    }

    for (uint32_t wordIndex = 0; wordIndex < sectionTileWords_.size(); ++wordIndex) {
        auto candidates = sectionTileWords_[wordIndex].candidates;
        while (candidates) {
            const auto bit = static_cast<uint32_t>(std::countr_zero(candidates));
            select(wordIndex * kSectionTileWordBits + bit);
            candidates &= candidates - 1;
        }
    }
}

void GpuStaticRenderer::clearTransformJournal() {
    for (uint32_t index : pendingTransformCombos_) {
        pendingTransforms_[index].clear();
        pendingComboBoundsFlags_[index] = 0;
    }
    pendingTransformCombos_.clear();
    areaJournalSteps_.clear();
}

void GpuStaticRenderer::syncReplayAnchor(uint32_t index) {
    auto& combo = comboCpu_[index];
    if (!combo.rep || combo.anchorPose == AnchorPose::Full ||
        combo.anchorPose == AnchorPose::Position || combo.anchorPose == AnchorPose::Affine) return;
    const bool areaMoved = combo.linkedArea || (combo.areaModes & areaModeBit(GJAreaActionType::Move)) != 0u;
    const double x = combo.rep->m_positionX - (areaMoved ? combo.rep->m_positionXOffset : 0.0f);
    const double y = combo.rep->m_positionY - (areaMoved ? combo.rep->m_positionYOffset : 0.0f);
    auto& center = replayCenters_[index];
    const double dx = x - center.x;
    const double dy = y - center.y;
    if (!std::isfinite(dx) || !std::isfinite(dy) || (dx == 0 && dy == 0)) return;
    TransformStep step{};
    step.move[0] = dx;
    step.move[1] = dy;
    queueTransformStep(index, step);
    center.x = x;
    center.y = y;
}

void GpuStaticRenderer::recordTransformStep(uint32_t index, const TransformStep& step, unsigned repeats) {
    const auto& combo = comboCpu_[index];
    if (!combo.rep || combo.anchorPose == AnchorPose::Full ||
        combo.anchorPose == AnchorPose::Position || combo.anchorPose == AnchorPose::Affine) return;

    syncReplayAnchor(index);
    auto& center = replayCenters_[index];
    for (unsigned repeat = 0; repeat < repeats; ++repeat) {
        queueTransformStep(index, step);
        if (step.operation == TransformOperation::Move) {
            if (!combo.rep->m_tempOffsetXRelated) center.x += step.move[0];
            center.y += step.move[1];
            continue;
        }
        if (step.operation == TransformOperation::RotateInPlace || step.operation == TransformOperation::ScaleInPlace)
            continue;

        const bool areaMoved = combo.linkedArea || (combo.areaModes & areaModeBit(GJAreaActionType::Move)) != 0u;
        const double offX = areaMoved ? 0.0f : combo.rep->m_positionXOffset;
        const double offY = areaMoved ? 0.0f : combo.rep->m_positionYOffset;
        const double oldX = center.x;
        const double oldY = center.y;
        const float x = static_cast<float>((oldX - offX) - step.pivot[0]);
        const float y = static_cast<float>((oldY - offY) - step.pivot[1]);
        if (step.operation == TransformOperation::ScaleAroundPivot) {
            const CCAffineTransform local{1, 0, 0, 1, x, y};
            const CCAffineTransform affine{
                step.affine[0], step.affine[1], step.affine[2], step.affine[3],
                step.translation[0], step.translation[1],
            };
            const auto result = CCAffineTransformConcat(local, affine);
            const float finalX = result.tx + step.returnOffset[0];
            const float finalY = result.ty + step.returnOffset[1];
            center.x = std::clamp((finalX - (oldX - offX)) + oldX, -10000000.0, 10000000.0);
            center.y = std::clamp((finalY - (oldY - offY)) + oldY, -10000000.0, 10000000.0);
            continue;
        }
        const auto resultX = static_cast<float>(double(x) * step.affine[0] + double(y) * step.affine[2] + step.translation[0]);
        const auto resultY = static_cast<float>(double(x) * step.affine[1] + double(y) * step.affine[3] + step.translation[1]);
        const double finalX = resultX + step.returnOffset[0];
        const double finalY = resultY + step.returnOffset[1];
        center.x = ((finalX - oldX) + offX) + oldX;
        center.y = ((finalY - oldY) + offY) + oldY;
    }
}

void GpuStaticRenderer::journalPlayerFollow(float dt) {
    if (followYCombos_.empty() || !active_ || !layer_->m_effectManager || !layer_->m_player1) return;

#ifdef GEODE_IS_WINDOWS
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
    static_assert(offsetof(GJEffectManager, m_unkVector6f0) == 0x7c8);
    static_assert(offsetof(CCMoveCNode, m_unk0a8) == 0xa8);
#pragma clang diagnostic pop
#endif
    const float y = layer_->m_player1->getPositionY();
    if (!std::isfinite(y) || y == 0.f || !std::isfinite(dt)) return;
    for (auto* node : layer_->m_effectManager->m_unkVector6f0) {
        const auto route = followYCombos_.find(std::clamp(node->getTag(), 0, 9999));
        if (route == followYCombos_.end()) continue;
        TransformStep step{};
        step.operation = TransformOperation::FollowPlayerY;
        const double amount = node->m_unk0a8 * static_cast<double>(dt * 60.f);
        if (!std::isfinite(amount) || amount <= 0.0) continue;
        const float weight = static_cast<float>(std::min(1.0, amount));
        invalidateReplay();
        step.affine[0] = weight;
        step.affine[1] = y;
        for (uint32_t index : route->second) {
            syncReplayAnchor(index);
            queueTransformStep(index, step);
            auto& center = replayCenters_[index];
            center.y += (y - static_cast<float>(center.y)) * weight;
        }
    }
}

void GpuStaticRenderer::onGroupMoved(CCArray* objects, double dx, double dy) {
    if (!active_ || (dx == 0.0 && dy == 0.0)) return;
    const auto* route = flatMoveRoutes_.find(objects);
    if (!route) return;
    invalidateReplay();

    TransformStep step{};
    step.move[0] = dx;
    step.move[1] = dy;
    const bool fastReplay = replayTransforms_ && !trackCpuTransforms_;
    if (fastReplay) {
        const bool canSkipSync = moveJournalActive();
        auto applyFast = [&](uint32_t start, uint32_t count) {
            const auto* refs = flatMoveCombos_.data() + start;
            for (uint32_t i = 0; i < count; ++i) {
                const auto ref = refs[i];
                if (ref.flags & kPackedSkipAnchor) {
                    if (ref.flags & kPackedDirtyAbsAnchor) markComboPositionAnchorDirty(ref.comboIdx);
                    continue;
                }
                if (!(ref.flags & kPackedJournaledTranslation) || !canSkipSync) {
                    syncReplayAnchor(ref.comboIdx);
                }
                auto& center = replayCenters_[ref.comboIdx];
                const bool moveX = !(ref.flags & kPackedFixedX);
                auto& commands = pendingTransforms_[ref.comboIdx];
                if (commands.empty()) pendingTransformCombos_.push_back(ref.comboIdx);
                pendingComboBoundsFlags_[ref.comboIdx] |= kJournalMovesBounds;
                if (ref.repeats == 1u) {
                    commands.push_back(step);
                    if (moveX) center.x += dx;
                    center.y += dy;
                } else {
                    for (uint16_t r = 0; r < ref.repeats; ++r) {
                        commands.push_back(step);
                        if (moveX) center.x += dx;
                        center.y += dy;
                    }
                }
            }
        };
        if (route->lnkCount) applyFast(route->lnkStart, route->lnkCount);
        if (!route->ordCount) return;
        ++moveCallCount_;
        applyFast(route->ordStart, route->ordCount);
        return;
    }

    if (route->lnkCount) {
        const auto* refs = flatMoveCombos_.data() + route->lnkStart;
        for (uint32_t i = 0; i < route->lnkCount; ++i) {
            if (refs[i].flags & kPackedDirtyAbsAnchor) markComboPositionAnchorDirty(refs[i].comboIdx);
            recordTransformStep(refs[i].comboIdx, step, refs[i].repeats);
        }
    }
    if (!route->ordCount) return;
    ++moveCallCount_;
    const auto* refs = flatMoveCombos_.data() + route->ordStart;
    for (uint32_t i = 0; i < route->ordCount; ++i) {
        const auto ref = refs[i];
        if (replayTransforms_) {
            if (ref.flags & kPackedDirtyAbsAnchor) markComboPositionAnchorDirty(ref.comboIdx);
            recordTransformStep(ref.comboIdx, step, ref.repeats);
        }
        if (trackCpuTransforms_) {
            auto& combo = comboCpu_[ref.comboIdx];
            combo.tx += dx * ref.repeats;
            combo.ty += dy * ref.repeats;
        }
    }
}

void GpuStaticRenderer::onGroupMovedById(int groupId, double dx, double dy) {
    if (!active_ || (dx == 0.0 && dy == 0.0)) return;
    const auto grpIt = groupToCombos_.find(static_cast<int16_t>(groupId));
    if (grpIt == groupToCombos_.end()) return;
    invalidateReplay();
    ++moveCallCount_;
    TransformStep step{};
    step.move[0] = dx;
    step.move[1] = dy;
    for (uint32_t comboIdx : grpIt->second) {
        auto& combo = comboCpu_[comboIdx];
        const auto repeats = groupVisitCount(combo, groupId);
        if (replayTransforms_) {
            recordTransformStep(comboIdx, step, repeats);
            markComboPositionAnchorDirty(comboIdx);
        }
        if (trackCpuTransforms_) {
            combo.tx += dx * repeats;
            combo.ty += dy * repeats;
        }
    }
}

void GpuStaticRenderer::markComboPositionAnchorDirty(uint32_t comboIdx) {
    if (comboIdx < positionAnchorByCombo_.size()) {
        const uint32_t ri = positionAnchorByCombo_[comboIdx];
        if (ri != UINT32_MAX && ri >= pollAlwaysAnchorCount_ && !positionAnchorDirty_[ri]) {
            positionAnchorDirty_[ri] = 1;
            dirtyPositionAnchors_.push_back(ri);
        }
    }
    if (comboIdx < absoluteAnchorByCombo_.size()) {
        const uint32_t ai = absoluteAnchorByCombo_[comboIdx];
        if (ai != UINT32_MAX && ai >= pollAlwaysAbsAnchorCount_ && !absoluteAnchorDirty_[ai]) {
            absoluteAnchorDirty_[ai] = 1;
            dirtyAbsoluteAnchors_.push_back(ai);
        }
    }
}

void GpuStaticRenderer::markGroupPositionAnchorsDirty(int groupId) {
    if (!active_ || !replayTransforms_) return;
    const auto grpIt = groupToCombos_.find(static_cast<int16_t>(groupId));
    if (grpIt == groupToCombos_.end()) return;
    invalidateReplay();
    for (const uint32_t comboIdx : grpIt->second) markComboPositionAnchorDirty(comboIdx);
}

void GpuStaticRenderer::onGroupRotated(CCArray* objects, const float* affine, const float* params) {
    if (!active_) return;
    const auto* range = flatRotRoutes_.find(objects);
    if (!range) return;
    invalidateReplay();
    ++rotCallCount_;
    const auto refs = std::span(flatRotCombos_).subspan(range->start, range->count);

    const double a = affine[0];
    const double b = affine[1];
    if (replayTransforms_) {
        TransformStep step{};
        std::copy_n(affine, 4, step.affine);
        std::copy_n(affine + 4, 2, step.translation);
        std::copy_n(params + 2, 2, step.pivot);
        std::copy_n(params + 4, 2, step.returnOffset);
        step.angle = params[0];
        step.operation = TransformOperation::RotateAroundPivot;
        TransformStep visualStep = step;
        bool hasVisualStep = false;
        for (const auto ref : refs) {
            if (ref.flags & kPackedSkipAnchor) continue;
            const bool precise = (ref.flags & kPackedPrecisePivot) != 0;
            if (precise && !hasVisualStep) {

                const double length = std::sqrt(a * a + b * b);
                if (length > 0.0 && std::isfinite(length)) {
                    visualStep.move[0] = a / length;
                    visualStep.move[1] = b / length;
                }
                hasVisualStep = true;
            }
            recordTransformStep(ref.comboIdx, precise ? visualStep : step, ref.repeats);
            markComboPositionAnchorDirty(ref.comboIdx);
            if (featherExtrapCompiled_) {
                const float orbitRad = static_cast<float>(std::atan2(b, a));
                recordComboExtrapRot(ref, params[0], orbitRad, params[2], params[3]);
            }
        }
    }
    if (!trackCpuTransforms_) return;

    const double c = affine[2];
    const double d = affine[3];
    const double tx = affine[4];
    const double ty = affine[5];
    const double rotDelta = params[0];
    const double px = params[2];
    const double py = params[3];
    const double ox = params[4];
    const double oy = params[5];

    const double stx = tx + ox - a * px - c * py;
    const double sty = ty + oy - b * px - d * py;

    for (const auto ref : refs) {
        auto& st = comboCpu_[ref.comboIdx];
        for (uint16_t r = 0; r < ref.repeats; ++r) {
            const double m00 = a * st.m00 + c * st.m10;
            const double m01 = a * st.m01 + c * st.m11;
            const double m10 = b * st.m00 + d * st.m10;
            const double m11 = b * st.m01 + d * st.m11;
            const double ntx = a * st.tx + c * st.ty + stx;
            const double nty = b * st.tx + d * st.ty + sty;
            st.m00 = m00; st.m01 = m01;
            st.m10 = m10; st.m11 = m11;
            st.tx = ntx;  st.ty = nty;
            st.rotDeg += rotDelta;
        }
        st.hasRotated = true;
    }
}

void GpuStaticRenderer::onGroupRotatedInPlace(CCArray* objects, float angle) {
    if (!active_) return;
    const auto* range = flatRotRoutes_.find(objects);
    if (!range) return;
    invalidateReplay();
    const auto refs = std::span(flatRotCombos_).subspan(range->start, range->count);

    ++rotCallCount_;
    TransformStep step{};
    step.operation = TransformOperation::RotateInPlace;
    step.angle = angle;
    for (const auto ref : refs) {
        if (replayTransforms_ && !(ref.flags & kPackedSkipAnchor)) {
            recordTransformStep(ref.comboIdx, step, ref.repeats);
            markComboPositionAnchorDirty(ref.comboIdx);
            if (featherExtrapCompiled_) {
                recordComboExtrapRot(ref, angle, 0.0f, 0.0f, 0.0f);
            }
        }
        if (trackCpuTransforms_) comboCpu_[ref.comboIdx].rotDeg += double(angle) * ref.repeats;
    }
}

bool GpuStaticRenderer::detachedMultiTarget(const GJBaseGameLayer* layer, int group) const {
    return layer == layer_ && !multiTargetGroups_.empty() && multiTargetGroups_.contains(group);
}

void GpuStaticRenderer::onGroupScaled(CCArray* objects, const TransformStep& step) {
    if (!active_) return;
    const auto* route = flatScaleRoutes_.find(objects);
    if (!route) return;
    invalidateReplay();
    ++scaleCallCount_;
    const auto refs = std::span(flatScaleCombos_).subspan(route->start, route->count);
    for (const auto ref : refs) {
        recordTransformStep(ref.comboIdx, step, ref.repeats);
        markComboPositionAnchorDirty(ref.comboIdx);
        if (featherExtrapCompiled_) {
            if (step.operation == TransformOperation::ScaleAroundPivot) {
                if (step.move[0] == 0.0) {
                    const float sx = std::hypot(step.affine[0], step.affine[1]);
                    const float sy = std::hypot(step.affine[2], step.affine[3]);
                    recordComboExtrapScale(ref, sx, sy, true, step.pivot[0], step.pivot[1]);
                } else if (step.angle != 0.0f) {
                    recordComboExtrapRot(ref, step.angle, 0.0f, 0.0f, 0.0f);
                }
            } else if (step.operation == TransformOperation::ScaleInPlace) {
                recordComboExtrapScale(ref, static_cast<float>(step.move[0]), static_cast<float>(step.move[1]),
                                       false, 0.0f, 0.0f);
            }
        }
    }
}

void GpuStaticRenderer::sampleReplayAnchors(AnchorVisit visit) {
    const bool checkpoint = visit == AnchorVisit::Checkpoint;

    constexpr size_t lookahead = 16;
    const bool fullPoll = checkpoint || !moveJournalActive() || std::exchange(pollAllPositionAnchorsNext_, false);

    const auto& state = layer_->m_gameState;
    const std::array<float, 4> anchorPose{
        state.m_cameraPosition.x, state.m_cameraPosition.y,
        layer_->m_player1 ? layer_->m_player1->m_position.x : 0.0f,
        layer_->m_player1 ? layer_->m_player1->m_position.y : 0.0f,
    };
    const bool idle = !fullPoll && visit != AnchorVisit::Visibility && chunkSectionsValid_ &&
        pendingTransformCombos_.empty() && dirtyPositionAnchors_.empty() && dirtyAbsoluteAnchors_.empty() &&
        !changedAreaDispatches_ &&
        state.m_levelTime == anchorLevelTime_ && state.m_commandIndex == anchorCommand_ &&
        anchorPose == anchorPose_;
    anchorLevelTime_ = state.m_levelTime;
    anchorCommand_ = state.m_commandIndex;
    anchorPose_ = anchorPose;
    auto samplePositionRoute = [&](const PositionAnchorRoute& route) {
        auto& center = replayCenters_[route.comboIndex];
        const auto* rep = route.rep;
        const double x = rep->m_positionX - (route.areaMoved ? rep->m_positionXOffset : 0.0f);
        const double y = rep->m_positionY - (route.areaMoved ? rep->m_positionYOffset : 0.0f);
        const double dx = x - center.x;
        const double dy = y - center.y;
        if (!std::isfinite(dx) || !std::isfinite(dy) || (dx == 0 && dy == 0)) return;
        TransformStep step{};
        step.move[0] = dx;
        step.move[1] = dy;
        queueTransformStep(route.comboIndex, step);
        center.x = x;
        center.y = y;
    };
    const size_t routeCount = idle ? 0u : (fullPoll ? positionAnchorRoutes_.size() : pollAlwaysAnchorCount_);
    for (size_t next = 0; next < routeCount; ++next) {
        if (next + lookahead < routeCount) {
            const auto& ahead = positionAnchorRoutes_[next + lookahead];
            prefetchRead(&ahead.rep->m_positionX);
            if (ahead.areaMoved) prefetchRead(&ahead.rep->m_positionXOffset);
            prefetchRead(&replayCenters_[ahead.comboIndex]);
        }
        samplePositionRoute(positionAnchorRoutes_[next]);
    }
    if (!dirtyPositionAnchors_.empty()) {
        if (!fullPoll && !idle) {
            const size_t dirtyCount = dirtyPositionAnchors_.size();
            for (size_t i = 0; i < dirtyCount; ++i) {
                if (i + lookahead < dirtyCount) {
                    const auto& ahead = positionAnchorRoutes_[dirtyPositionAnchors_[i + lookahead]];
                    prefetchRead(&ahead.rep->m_positionX);
                    if (ahead.areaMoved) prefetchRead(&ahead.rep->m_positionXOffset);
                    prefetchRead(&replayCenters_[ahead.comboIndex]);
                }
                const uint32_t ri = dirtyPositionAnchors_[i];
                positionAnchorDirty_[ri] = 0;
                samplePositionRoute(positionAnchorRoutes_[ri]);
            }
            dirtyPositionAnchors_.clear();
        } else if (fullPoll) {
            for (const uint32_t ri : dirtyPositionAnchors_) positionAnchorDirty_[ri] = 0;
            dirtyPositionAnchors_.clear();
        }
    }

    auto sampleAbsolutePosition = [&](AbsoluteAnchorRoute& route) {
        const double x = route.rep->m_positionX;
        const double y = route.rep->m_positionY;
        if (!std::isfinite(x) || !std::isfinite(y) || (x == route.x && y == route.y)) return;
        TransformStep step{};
        step.operation = TransformOperation::SampleAnchorPosition;
        step.move[0] = route.x = x;
        step.move[1] = route.y = y;
        queueTransformStep(route.comboIndex, step);
    };
    const size_t actCount = sampleActivationAbsAnchorCount_;
    for (size_t i = 0; i < actCount; ++i) {
        if (i + lookahead < actCount) {
            const auto& ahead = absoluteAnchorRoutes_[i + lookahead];
            prefetchRead(&ahead.rep->m_isActivated);
            if (ahead.active || checkpoint) prefetchRead(&ahead.rep->m_positionX);
        }
        auto& route = absoluteAnchorRoutes_[i];
        const bool active = route.rep->m_isActivated;
        const bool changed = route.active != active;
        if (changed) {
            route.active = active;
            comboRepRoutes_[route.comboIndex].nativeActive = active;
            if (!affineTilesByCombo_.empty()) updateTileActivation(affineTilesByCombo_[route.comboIndex], active);
        }
        if (!active && !changed && !checkpoint) continue;

        if (active && visit == AnchorVisit::Draw && batchCommitsTransform(*route.rep))
            (void)route.rep->nodeToParentTransform();
        sampleAbsolutePosition(route);
    }
    const size_t absPollEnd = idle ? actCount : (fullPoll ? absoluteAnchorRoutes_.size() : pollAlwaysAbsAnchorCount_);
    for (size_t i = actCount; i < absPollEnd; ++i) {
        if (i + lookahead < absPollEnd) {
            prefetchRead(&absoluteAnchorRoutes_[i + lookahead].rep->m_positionX);
        }
        sampleAbsolutePosition(absoluteAnchorRoutes_[i]);
    }
    if (!dirtyAbsoluteAnchors_.empty()) {
        if (!fullPoll && !idle) {
            const size_t dirtyCount = dirtyAbsoluteAnchors_.size();
            for (size_t i = 0; i < dirtyCount; ++i) {
                if (i + lookahead < dirtyCount) {
                    prefetchRead(&absoluteAnchorRoutes_[dirtyAbsoluteAnchors_[i + lookahead]].rep->m_positionX);
                }
                const uint32_t ai = dirtyAbsoluteAnchors_[i];
                absoluteAnchorDirty_[ai] = 0;
                sampleAbsolutePosition(absoluteAnchorRoutes_[ai]);
            }
            dirtyAbsoluteAnchors_.clear();
        } else if (fullPoll) {
            for (const uint32_t ai : dirtyAbsoluteAnchors_) absoluteAnchorDirty_[ai] = 0;
            dirtyAbsoluteAnchors_.clear();
        }
    }
    const auto poseCount = poseAnchorRoutes_.size();
    for (size_t next = 0; next < poseCount; ++next) {
        if (next + lookahead < poseCount) {
            const auto& ahead = poseAnchorRoutes_[next + lookahead];
            prefetchRead(&ahead.rep->m_positionX);
            prefetchRead(&ahead.rep->m_fRotationX);
        }
        auto& route = poseAnchorRoutes_[next];
        auto* rep = route.rep;
        const auto index = route.comboIndex;
        const std::array pose{rep->m_fRotationX, rep->m_fRotationY,
                              route.sampleCenter ? rep->m_fScaleX : rep->m_scaleX,
                              route.sampleCenter ? rep->m_fScaleY : rep->m_scaleY,
                              rep->m_unk2A8, rep->m_unk2B0};
        auto& center = replayCenters_[index];
        if (route.sampleCenter && (!std::isfinite(rep->m_positionX) || !std::isfinite(rep->m_positionY))) continue;
        if (pose == route.pose && pendingTransforms_[index].empty() &&
            (!route.sampleCenter || (rep->m_positionX == center.x && rep->m_positionY == center.y))) continue;

        TransformStep step{};
        step.operation = route.sampleCenter ? TransformOperation::SampleAnchorPoseAndPosition
                                            : TransformOperation::SampleAnchorPose;
        if (route.sampleCenter) {
            step.move[0] = center.x = rep->m_positionX;
            step.move[1] = center.y = rep->m_positionY;
        }
        std::copy_n(pose.begin(), 4, step.affine);
        std::copy_n(pose.begin() + 4, 2, step.translation);
        route.pose = pose;
        queueTransformStep(index, step);
    }
}

void GpuStaticRenderer::clearExtrapOffsets() {
    if (extrapOffsetCombos_.empty()) return;
    for (const uint32_t c : extrapOffsetCombos_) {
        auto& dst = comboGpu_[c];
        bool changed = false;
        if (dst.posOffset[0] != 0.0f || dst.posOffset[1] != 0.0f) {
            dst.posOffset[0] = 0.0f;
            dst.posOffset[1] = 0.0f;
            changed = true;
        }
        if ((dst.areaModes & (kComboExtrapTransform | kComboExtrapScalePivot)) != 0u) {
            dst.areaModes &= ~(kComboExtrapTransform | kComboExtrapScalePivot);
            std::fill_n(dst.rotMat, 4, 0.0f);
            std::fill_n(dst.posMat, 4, 0.0f);
            changed = true;
        }
        if (changed && !comboDirty_[c]) {
            comboDirty_[c] = 1;
            dirtyCombos_.push_back(c);
        }
    }
    extrapOffsetCombos_.clear();
}

void GpuStaticRenderer::reportFeatherExtrapDiag() const {
    if (!featherExtrapCompiled_ || !Mod::get()->getLaunchFlag("frame-extrapolation-diag")) return;
    log::info("GPU Frame Extrapolation diag: draws={}, comboOffsets={}, rotScaleCombos={}, colors={}, opacities={}, hasRotatingDeco={}",
              diagGpuExtrapDraws_, diagGpuExtrapCombos_, diagGpuExtrapRotScale_,
              diagGpuExtrapColors_, diagGpuExtrapOpacities_, hasRotatingDecorations_);
}

void GpuStaticRenderer::clearFeatherExtrapHistory() {
    restoreFeatherExtrapCpuMirrors();
    featherExtrapHistoryValid_ = false;
    extrapComboVels_.clear();
    extrapColorDeltas_.clear();
    extrapOpacityDeltas_.clear();
    for (const uint32_t c : extrapMovedCombos_) {
        if (c < extrapMovedFlags_.size()) extrapMovedFlags_[c] = 0;
    }
    extrapMovedCombos_.clear();
    for (const uint32_t s : extrapTouchedColorSlots_) {
        if (s < extrapTouchedColorFlags_.size()) extrapTouchedColorFlags_[s] = 0;
    }
    extrapTouchedColorSlots_.clear();
    for (const uint32_t c : touchedTickComboDeltas_) {
        if (c < tickComboDeltas_.size()) tickComboDeltas_[c] = {};
        if (c < touchedTickComboFlags_.size()) touchedTickComboFlags_[c] = 0;
    }
    touchedTickComboDeltas_.clear();
}

void GpuStaticRenderer::recordComboExtrapRot(PackedComboRef ref, float dAngleDeg, float orbitRad,
                                             float pivotX, float pivotY) {
    const auto comboIdx = ref.comboIdx;
    if (comboIdx >= comboCpu_.size() || comboRepRoutes_[comboIdx].anchorPose == AnchorPose::Affine) return;
    if (tickComboDeltas_.size() < comboCpu_.size()) {
        tickComboDeltas_.resize(comboCpu_.size());
        touchedTickComboFlags_.resize(comboCpu_.size(), 0);
    }
    auto& d = tickComboDeltas_[comboIdx];
    for (uint16_t r = 0; r < ref.repeats; ++r) {
        d.dAngleDeg += dAngleDeg;
        d.orbitRad += orbitRad;
    }
    if (orbitRad != 0.0f) {
        d.rotPivotX = pivotX;
        d.rotPivotY = pivotY;
    }
    if (!touchedTickComboFlags_[comboIdx]) {
        touchedTickComboFlags_[comboIdx] = 1;
        touchedTickComboDeltas_.push_back(comboIdx);
    }
}

void GpuStaticRenderer::recordComboExtrapScale(PackedComboRef ref, float sx, float sy,
                                               bool hasPivot, float pivotX, float pivotY) {
    const auto comboIdx = ref.comboIdx;
    if (comboIdx >= comboCpu_.size() || comboRepRoutes_[comboIdx].anchorPose == AnchorPose::Affine) return;
    if (!std::isfinite(sx) || !std::isfinite(sy) || sx <= 0.0f || sy <= 0.0f) return;
    if (tickComboDeltas_.size() < comboCpu_.size()) {
        tickComboDeltas_.resize(comboCpu_.size());
        touchedTickComboFlags_.resize(comboCpu_.size(), 0);
    }
    auto& d = tickComboDeltas_[comboIdx];
    for (uint16_t r = 0; r < ref.repeats; ++r) {
        d.scaleMulX *= sx;
        d.scaleMulY *= sy;
    }
    d.hasScale = true;
    if (hasPivot) {
        d.hasScalePivot = true;
        d.scalePivotX = pivotX;
        d.scalePivotY = pivotY;
    }
    if (!touchedTickComboFlags_[comboIdx]) {
        touchedTickComboFlags_[comboIdx] = 1;
        touchedTickComboDeltas_.push_back(comboIdx);
    }
}

void GpuStaticRenderer::onFeatherExtrapTick(int ticksRan, bool snapped) {
    if (!active_ || !layer_ || !featherExtrapCompiled_) return;
    restoreFeatherExtrapCpuMirrors();
    clearExtrapOffsets();

    const size_t comboCount = comboCpu_.size();
    const bool firstInit = extrapCurrCenters_.size() != comboCount;
    if (firstInit) {
        extrapCurrCenters_.assign(comboCount, {0.0, 0.0});
        extrapMovedFlags_.assign(comboCount, 0);
        if (replayTransforms_) {
            for (size_t c = 0; c < comboCount; ++c) {
                extrapCurrCenters_[c] = replayCenters_[c];
            }
        }
    }
    if (!extrapOpacityCombosBuilt_) {
        extrapOpacityCombosBuilt_ = true;
        extrapOpacityCombos_.clear();
        for (const uint32_t c : representativeCombos_) {
            const auto* rep = comboRepRoutes_[c].rep;
            if (rep && rep->m_opacityGroupCount > 0) extrapOpacityCombos_.push_back(c);
        }
        extrapCurrOpacities_.assign(extrapOpacityCombos_.size(), 1.0f);
    }

    auto markMoved = [&](uint32_t c) {
        if (c < extrapMovedFlags_.size() && !extrapMovedFlags_[c]) {
            extrapMovedFlags_[c] = 1;
            extrapMovedCombos_.push_back(c);
        }
    };

    const bool journalMoves = moveJournalActive();
    if (replayTransforms_) {
        for (const uint32_t c : pendingTransformCombos_) markMoved(c);
        for (const auto& route : positionAnchorRoutes_) {
            if ((route.journaledTranslation && journalMoves) || extrapMovedFlags_[route.comboIndex]) continue;
            const auto* rep = route.rep;
            const double x = rep->m_positionX - (route.areaMoved ? rep->m_positionXOffset : 0.0f);
            const double y = rep->m_positionY - (route.areaMoved ? rep->m_positionYOffset : 0.0f);
            const uint32_t c = route.comboIndex;
            if (std::isfinite(x) && std::isfinite(y) &&
                (x != extrapCurrCenters_[c].x || y != extrapCurrCenters_[c].y)) {
                markMoved(c);
            }
        }
        for (const auto& route : std::span(absoluteAnchorRoutes_).subspan(sampleActivationAbsAnchorCount_)) {
            if (extrapMovedFlags_[route.comboIndex]) continue;
            const double x = route.rep->m_positionX;
            const double y = route.rep->m_positionY;
            const uint32_t c = route.comboIndex;
            if (std::isfinite(x) && std::isfinite(y) &&
                (x != extrapCurrCenters_[c].x || y != extrapCurrCenters_[c].y)) {
                markMoved(c);
            }
        }
        for (const uint32_t c : touchedTickComboDeltas_) markMoved(c);
    }

    auto* em = layer_->m_effectManager;
    if (em) updateColors(*em);
    const bool firstColors = extrapCurrColors_.size() != colorBuffer_.size();
    if (firstColors) {
        extrapCurrColors_ = colorBuffer_;
    }

    extrapComboVels_.clear();
    extrapColorDeltas_.clear();
    extrapOpacityDeltas_.clear();

    const bool canCompute = !snapped && !firstInit && featherExtrapHistoryValid_;
    featherExtrapHistoryValid_ = !snapped;
    const double invTicks = 1.0 / static_cast<double>(std::max(1, ticksRan));
    const float fInvTicks = static_cast<float>(invTicks);

    if (replayTransforms_ && !extrapMovedCombos_.empty()) {
        constexpr double kGpuPosSnap = 80.0;
        constexpr float kGpuRotSnapDeg = 45.0f;
        constexpr float kGpuOrbitSnapRad = 0.78539816f;
        constexpr float kGpuScaleSnap = 0.5f;

        for (const uint32_t c : extrapMovedCombos_) {
            extrapMovedFlags_[c] = 0;
            if (c == 0 || c >= comboCount || comboRepRoutes_[c].anchorPose == AnchorPose::Affine) continue;
            ReplayCenter nextCenter = replayCenters_[c];
            const auto* rep = comboRepRoutes_[c].rep;
            if (rep && (!journalMoves || (!comboCpu_[c].journalsPosition &&
                                          comboCpu_[c].anchorPose == AnchorPose::Position))) {
                nextCenter = {rep->m_positionX, rep->m_positionY};
            }
            const ReplayCenter prevCenter = extrapCurrCenters_[c];
            extrapCurrCenters_[c] = nextCenter;
            if (!canCompute) continue;

            const double dx = (nextCenter.x - prevCenter.x) * invTicks;
            const double dy = (nextCenter.y - prevCenter.y) * invTicks;
            const bool posMoved = (dx != 0.0 || dy != 0.0) &&
                std::isfinite(dx) && std::isfinite(dy) &&
                std::fabs(dx) <= kGpuPosSnap && std::fabs(dy) <= kGpuPosSnap;

            const bool touchedRotScale = c < touchedTickComboFlags_.size() && touchedTickComboFlags_[c] != 0;
            if (!posMoved && !touchedRotScale) continue;

            ComboExtrapVel vel;
            vel.combo = c;
            if (posMoved) {
                vel.vx = static_cast<float>(dx);
                vel.vy = static_cast<float>(dy);
            }
            if (touchedRotScale) {
                const auto& d = tickComboDeltas_[c];
                const float dAng = d.dAngleDeg * fInvTicks;
                if (dAng != 0.0f && std::fabs(dAng) <= kGpuRotSnapDeg) {
                    vel.dAngleDeg = dAng;
                    vel.hasTransform = true;
                }
                const float orb = d.orbitRad * fInvTicks;
                if (orb != 0.0f && std::fabs(orb) <= kGpuOrbitSnapRad) {
                    vel.orbitRad = orb;
                    vel.rotPivotX = d.rotPivotX;
                    vel.rotPivotY = d.rotPivotY;
                    vel.hasTransform = true;
                }
                if (d.hasScale) {
                    const float sdx = (d.scaleMulX - 1.0f) * fInvTicks;
                    const float sdy = (d.scaleMulY - 1.0f) * fInvTicks;
                    if ((sdx != 0.0f || sdy != 0.0f) &&
                        std::fabs(sdx) <= kGpuScaleSnap && std::fabs(sdy) <= kGpuScaleSnap) {
                        vel.scaleDeltaX = sdx;
                        vel.scaleDeltaY = sdy;
                        vel.hasScalePivot = d.hasScalePivot;
                        vel.scalePivotX = d.scalePivotX;
                        vel.scalePivotY = d.scalePivotY;
                        vel.hasTransform = true;
                    }
                }
            }
            if (vel.vx != 0.0f || vel.vy != 0.0f || vel.hasTransform) {
                extrapComboVels_.push_back(vel);
            }
        }
        extrapMovedCombos_.clear();
    }

    for (const uint32_t c : touchedTickComboDeltas_) {
        if (c < tickComboDeltas_.size()) tickComboDeltas_[c] = {};
        if (c < touchedTickComboFlags_.size()) touchedTickComboFlags_[c] = 0;
    }
    touchedTickComboDeltas_.clear();

    constexpr float kColorSnap = 0.5f;
    if (!firstColors && !extrapTouchedColorSlots_.empty()) {
        for (const uint32_t slot : extrapTouchedColorSlots_) {
            extrapTouchedColorFlags_[slot] = 0;
            if (slot >= colorBuffer_.size()) continue;
            const ColorValue p = extrapCurrColors_[slot];
            const ColorValue cur = colorBuffer_[slot];
            extrapCurrColors_[slot] = cur;
            if (!canCompute) continue;
            if (std::memcmp(p.data(), cur.data(), sizeof(ColorValue)) == 0) continue;
            ColorValue v{
                (cur[0] - p[0]) * fInvTicks,
                (cur[1] - p[1]) * fInvTicks,
                (cur[2] - p[2]) * fInvTicks,
                (cur[3] - p[3]) * fInvTicks,
            };
            bool anyOk = false;
            for (int ch = 0; ch < 4; ++ch) {
                if (std::fabs(v[ch]) > kColorSnap) v[ch] = 0.0f;
                else if (v[ch] != 0.0f) anyOk = true;
            }
            if (anyOk) extrapColorDeltas_.push_back({slot, cur, v});
        }
        extrapTouchedColorSlots_.clear();
    } else if (firstColors) {
        for (const uint32_t slot : extrapTouchedColorSlots_) extrapTouchedColorFlags_[slot] = 0;
        extrapTouchedColorSlots_.clear();
    }

    if (!extrapOpacityCombos_.empty()) {
        if (++groupOpacityVisit_ == 0) {
            for (auto& sample : groupOpacitySamples_) sample.visit = 0;
            ++groupOpacityVisit_;
        }
        const auto opacityVisit = groupOpacityVisit_;
        for (size_t idx = 0; idx < extrapOpacityCombos_.size(); ++idx) {
            const uint32_t c = extrapOpacityCombos_[idx];
            const auto& repRoute = comboRepRoutes_[c];
            float opacity = 1.0f;
            if (repRoute.rep && comboEnabled(repRoute.rep, repRoute.linkedVisibility)) {
                if (em && repRoute.rep->m_goEffectManager == em) {
                    for (int j = 0; j < repRoute.rep->m_opacityGroupCount; ++j) {
                        const auto id = std::clamp<int>((*repRoute.rep->m_opacityGroups)[j], 0, kOpacityGroupCount - 1);
                        auto& sample = groupOpacitySamples_[id];
                        if (sample.visit != opacityVisit) {
                            sample.value = em->opacityModForGroup(id);
                            sample.visit = opacityVisit;
                        }
                        opacity *= sample.value;
                        if (opacity <= 0.0f) { opacity = 0.0f; break; }
                    }
                } else {
                    opacity = repRoute.rep->groupOpacityMod();
                }
            }
            const float prevOp = extrapCurrOpacities_[idx];
            extrapCurrOpacities_[idx] = opacity;
            if (!canCompute || prevOp == opacity) continue;
            const float v = (opacity - prevOp) * fInvTicks;
            if (std::fabs(v) <= kColorSnap) {
                extrapOpacityDeltas_.push_back({c, opacity, v});
            }
        }
    }
}

void GpuStaticRenderer::beginFeatherExtrapDraw(double alpha, double subTickSec) {
    if (!active_ || !featherExtrapCompiled_) return;
    featherExtrapActive_ = true;
    featherExtrapAlpha_ = alpha;
    featherExtrapSubTickSec_ = subTickSec;
}

void GpuStaticRenderer::restoreFeatherExtrapCpuMirrors() {
    if (!savedExtrapColors_.empty()) {
        for (const auto& s : savedExtrapColors_) {
            if (s.slot < colorBuffer_.size()) {
                colorBuffer_[s.slot] = s.color;
                slotColors_[s.slot] = s.rgb;
                for (auto& buffers : frameBuffers_) buffers.color.markChanged(s.slot);
            }
        }
        savedExtrapColors_.clear();
    }
    if (!savedExtrapOpacities_.empty()) {
        for (const auto& [c, op] : savedExtrapOpacities_) {
            if (c < comboGpu_.size()) {
                comboGpu_[c].opacity = op;
                if (!comboDirty_[c]) {
                    comboDirty_[c] = 1;
                    dirtyCombos_.push_back(c);
                }
            }
        }
        savedExtrapOpacities_.clear();
    }
}

void GpuStaticRenderer::endFeatherExtrapDraw() {
    if (!featherExtrapActive_) return;
    restoreFeatherExtrapCpuMirrors();
    clearExtrapOffsets();
    featherExtrapActive_ = false;
    featherExtrapAlpha_ = 0.0;
    featherExtrapSubTickSec_ = 0.0;
}

void GpuStaticRenderer::applyFeatherExtrapGpuState() {
    const float a = static_cast<float>(featherExtrapAlpha_);
    auto markDirty = [&](uint32_t c) {
        if (!comboDirty_[c]) {
            comboDirty_[c] = 1;
            dirtyCombos_.push_back(c);
        }
    };

    clearExtrapOffsets();
    ++diagGpuExtrapDraws_;
    if (!extrapComboVels_.empty()) {
        extrapOffsetCombos_.reserve(extrapComboVels_.size());
        for (const auto& vel : extrapComboVels_) {
            const uint32_t c = vel.combo;
            auto& dst = comboGpu_[c];
            if ((dst.areaModes & kComboSampledAffine) != 0u) continue;
            const float ex = vel.vx * a;
            const float ey = vel.vy * a;
            dst.posOffset[0] = std::isfinite(ex) ? ex : 0.0f;
            dst.posOffset[1] = std::isfinite(ey) ? ey : 0.0f;
            ++diagGpuExtrapCombos_;
            if (vel.hasTransform) {
                dst.areaModes |= kComboExtrapTransform;
                if (vel.hasScalePivot) dst.areaModes |= kComboExtrapScalePivot;
                dst.rotMat[0] = vel.dAngleDeg * a;
                dst.rotMat[1] = vel.rotPivotX;
                dst.rotMat[2] = vel.rotPivotY;
                dst.rotMat[3] = vel.orbitRad * a;
                dst.posMat[0] = vel.scaleDeltaX * a;
                dst.posMat[1] = vel.scaleDeltaY * a;
                dst.posMat[2] = vel.scalePivotX;
                dst.posMat[3] = vel.scalePivotY;
                ++diagGpuExtrapRotScale_;
            }
            markDirty(c);
            extrapOffsetCombos_.push_back(c);
        }
    }

    restoreFeatherExtrapCpuMirrors();
    if (!extrapColorDeltas_.empty()) {
        diagGpuExtrapColors_ += extrapColorDeltas_.size();
        savedExtrapColors_.reserve(extrapColorDeltas_.size());
        for (const auto& cd : extrapColorDeltas_) {
            if (cd.slot >= colorBuffer_.size()) continue;
            savedExtrapColors_.push_back({cd.slot, colorBuffer_[cd.slot], slotColors_[cd.slot]});
            auto& dst = colorBuffer_[cd.slot];
            for (int ch = 0; ch < 4; ++ch) {
                dst[ch] = std::clamp(cd.curr[ch] + cd.vel[ch] * a, 0.0f, 1.0f);
            }
            slotColors_[cd.slot] = ccc3(
                static_cast<GLubyte>(std::clamp(std::lround(dst[0] * 255.0f), 0l, 255l)),
                static_cast<GLubyte>(std::clamp(std::lround(dst[1] * 255.0f), 0l, 255l)),
                static_cast<GLubyte>(std::clamp(std::lround(dst[2] * 255.0f), 0l, 255l)));
            for (auto& buffers : frameBuffers_) buffers.color.markChanged(cd.slot);
        }
    }

    if (!extrapOpacityDeltas_.empty()) {
        diagGpuExtrapOpacities_ += extrapOpacityDeltas_.size();
        savedExtrapOpacities_.reserve(extrapOpacityDeltas_.size());
        for (const auto& od : extrapOpacityDeltas_) {
            if (od.combo >= comboGpu_.size()) continue;
            const float op = std::clamp(od.curr + od.vel * a, 0.0f, 1.0f);
            savedExtrapOpacities_.push_back({od.combo, comboGpu_[od.combo].opacity});
            comboGpu_[od.combo].opacity = op;
            markDirty(od.combo);
        }
    }
}

void GpuStaticRenderer::sampleExtrapDrawAnchors() {
    auto markDirty = [&](uint32_t c) {
        if (!comboDirty_[c]) {
            comboDirty_[c] = 1;
            dirtyCombos_.push_back(c);
        }
    };
    std::vector<uint32_t> nextNonZero;
    nextNonZero.reserve(extrapOffsetCombos_.size() + 32);
    auto setOffset = [&](uint32_t c, float ex, float ey) {
        if (!std::isfinite(ex) || !std::isfinite(ey)) { ex = 0.0f; ey = 0.0f; }
        auto& dst = comboGpu_[c];
        if (dst.posOffset[0] != ex || dst.posOffset[1] != ey) {
            dst.posOffset[0] = ex;
            dst.posOffset[1] = ey;
            markDirty(c);
        }
        if (ex != 0.0f || ey != 0.0f) nextNonZero.push_back(c);
    };

    for (const auto& route : positionAnchorRoutes_) {
        const uint32_t c = route.comboIndex;
        if (comboRepRoutes_[c].anchorPose == AnchorPose::Affine) continue;
        const auto* rep = route.rep;
        const double x = rep->m_positionX - (route.areaMoved ? rep->m_positionXOffset : 0.0f);
        const double y = rep->m_positionY - (route.areaMoved ? rep->m_positionYOffset : 0.0f);
        const auto& center = replayCenters_[c];
        setOffset(c, static_cast<float>(x - center.x), static_cast<float>(y - center.y));
    }

    for (auto& route : absoluteAnchorRoutes_) {
        if (route.sampleActivation) {
            const bool active = route.rep->m_isActivated;
            const bool changed = route.active != active;
            if (changed) {
                route.active = active;
                comboRepRoutes_[route.comboIndex].nativeActive = active;
                if (!affineTilesByCombo_.empty()) updateTileActivation(affineTilesByCombo_[route.comboIndex], active);
            }
            if (!active && !changed) continue;
            if (active && batchCommitsTransform(*route.rep)) (void)route.rep->nodeToParentTransform();
            const double x = route.rep->m_positionX;
            const double y = route.rep->m_positionY;
            if (std::isfinite(x) && std::isfinite(y) && (x != route.x || y != route.y)) {
                TransformStep step{};
                step.operation = TransformOperation::SampleAnchorPosition;
                step.move[0] = route.x = x;
                step.move[1] = route.y = y;
                queueTransformStep(route.comboIndex, step);
            }
            continue;
        }
        const uint32_t c = route.comboIndex;
        if (comboRepRoutes_[c].anchorPose == AnchorPose::Affine) continue;
        setOffset(c, static_cast<float>(route.rep->m_positionX - route.x),
                  static_cast<float>(route.rep->m_positionY - route.y));
    }

    for (auto& route : poseAnchorRoutes_) {
        auto* rep = route.rep;
        const uint32_t c = route.comboIndex;
        const std::array pose{rep->getRotationX(), rep->getRotationY(),
                              route.sampleCenter ? rep->getScaleX() : rep->m_scaleX,
                              route.sampleCenter ? rep->getScaleY() : rep->m_scaleY,
                              rep->m_unk2A8, rep->m_unk2B0};
        if (pose != route.pose) {
            TransformStep step{};
            step.operation = TransformOperation::SampleAnchorPose;
            std::copy_n(pose.begin(), 4, step.affine);
            std::copy_n(pose.begin() + 4, 2, step.translation);
            route.pose = pose;
            queueTransformStep(c, step);
        }
        if (!route.sampleCenter || comboRepRoutes_[c].anchorPose == AnchorPose::Affine) continue;
        const auto& center = replayCenters_[c];
        setOffset(c, static_cast<float>(rep->m_positionX - center.x),
                  static_cast<float>(rep->m_positionY - center.y));
    }

    if (!nextNonZero.empty()) gdopti::extrap::notifyExternalMovingShift();
    extrapOffsetCombos_ = std::move(nextNonZero);
}

void GpuStaticRenderer::refreshAreaTables() {

    const size_t varianceCount = areaUsesVariance_ ? kEffectVarianceCount : 0u;
    const auto& variance = layer_->m_varianceValues;
    const size_t available = std::min<size_t>(varianceCount, variance.size());
    const auto& easing = layer_->m_enterEasingValues;
    const size_t easingCount = areaUsesEasing_ ? easing.size() : 0;
    const auto easingOffset = 4 + varianceCount;
    const auto size = easingOffset + (easingCount + 3) / 4 * 4;
    const bool layoutChanged = areaTables_.size() != size;
    if (layoutChanged) areaTables_.resize(size);
    const bool varianceChanged = varianceCount && (layoutChanged || available != varianceCount ||
        std::memcmp(areaTables_.data() + 4, variance.data(), available * sizeof(float)) != 0);
    const bool easingChanged = easingCount && (layoutChanged ||
        std::memcmp(areaTables_.data() + easingOffset, easing.data(), easingCount * sizeof(float)) != 0);
    const float deferAxes = (areaJournalModes_ & kAreaAxes) && areaAxesDeferred_ ? 1.0f : 0.0f;
    if (!layoutChanged && !varianceChanged && !easingChanged && areaTables_[2] == deferAxes) return;

    areaTables_[2] = deferAxes;

    areaTables_[0] = static_cast<float>(size / 4);
    areaTables_[1] = static_cast<float>(easingOffset / 4);
    if (varianceChanged) {
        std::copy_n(variance.begin(), available, areaTables_.begin() + 4);
        std::fill_n(areaTables_.begin() + 4 + available, varianceCount - available, 0.0f);
        areaVarianceLimit_.reset();
    }
    if (easingChanged) std::copy(easing.begin(), easing.end(), areaTables_.begin() + easingOffset);
    ++areaTableVersion_;
    areaMoveBoundsDirty_ = true;
}

void GpuStaticRenderer::uploadAreaSteps(AreaInput& input, std::span<const AreaStep> steps, uint32_t frame) {
    const auto tables = std::as_bytes(std::span(areaTables_));
    const auto bytes = std::as_bytes(steps);
    const auto previous = std::exchange(input.lastReadFrame, frame);
    const bool tablesDirty = input.tableVersion != areaTableVersion_;
    if (!tablesDirty && (bytes.empty() || (input.uploaded.size() >= bytes.size() &&
        std::memcmp(input.uploaded.data(), bytes.data(), bytes.size()) == 0))) return;

    ComputeBackend::bindUpload(input.handle);
    const auto size = tables.size() + bytes.size();

    const bool replace = previous == frame || size > input.capacity;
    if (replace) {
        input.capacity = std::max(input.capacity, std::bit_ceil(size));
        ComputeBackend::resize(input.capacity, BufferUsage::Stream);
    }
    if (replace || tablesDirty) {
        ComputeBackend::uploadSubData(0, tables.size(), tables.data());
        input.tableVersion = areaTableVersion_;
        input.uploaded.clear();
    }
    if (bytes.empty()) return;
    ComputeBackend::uploadSubData(tables.size(), bytes.size(), bytes.data());
    if (input.uploaded.size() < bytes.size()) input.uploaded.resize(bytes.size());
    std::memcpy(input.uploaded.data(), bytes.data(), bytes.size());
}

}
#endif
