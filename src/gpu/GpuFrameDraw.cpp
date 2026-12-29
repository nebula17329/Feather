#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRendererInternal.hpp"
#include "../ios/IosGles.hpp"
#include <Geode/Geode.hpp>
#include "../MiniStatsHud.hpp"
using namespace geode::prelude;
namespace gdopti::gpu {

bool GpuStaticRenderer::pollMemory() {
    const auto available = ios::availableMemoryMb();
    const auto pressure = warnings_.poll(ios::memoryWarningCount(), available);
    if (pressure == ios::Pressure::Normal) return true;
    const bool stop = pressure == ios::Pressure::Shutdown;
    if (debug_) trace_.line(fmt::format("visibility: {} avail={}MB memWarn={}",
        stop ? "fallback=memory-pressure" : "trim=staging", available, warnings_.seen));
    if (stop) {
        pendingShutdown_ = true;
        log::warn(FEATHER_REPLAY_NAME " replay returning to native under memory pressure ({} MB available)", available);
        return false;
    }
    mobile::trimStaging();
    for (auto& [_, plan] : batches_) {
        decltype(plan.runs){}.swap(plan.runs);
        decltype(plan.roots){}.swap(plan.roots);
    }
    decltype(poses_){}.swap(poses_);
    decltype(effectData_){}.swap(effectData_);
    frame_ = ~0u;
    return true;
}

bool GpuStaticRenderer::ensureFrameComputed(unsigned frame) {
    using B = ComputeBackend;
    if (frame_ == frame) return true;
    if (debug_ && snapFrame_ && !snapReported_ && frame != snapFrame_) {
        snapReported_ = true;
        const auto* ids = visible_
            ? static_cast<const uint32_t*>(B::mapPersistent(ids_, visible_ * sizeof(uint32_t))) : nullptr;
        if (ids) {
            for (const auto& [batch, plan] : batches_) {
                const auto* first = std::lower_bound(ids, ids + visible_, plan.begin);
                const auto* last = std::lower_bound(first, ids + visible_, plan.begin + plan.keys.size());
                const size_t vis = size_t(last - first);
                if (!vis && plan.snapFrame != snapFrame_) continue;
                auto* par = batch->getParent();
                const char tag = par == layer_->m_objectLayer ? 'O'
                    : par == layer_->m_inShaderObjectLayer ? 'I'
                    : par == layer_->m_aboveShaderObjectLayer ? 'A' : '?';
                trace_.line(fmt::format("snap: b={} slots={} vis={} visited={} drawn={} visFlag={} nat={} runs={} blend={}/{} par={}",
                    plan.name, plan.keys.size(), vis, int(plan.snapFrame == snapFrame_), int(plan.snapDrawn),
                    int(batch->isVisible()), plan.snapNative, plan.snapRuns, plan.src, plan.dst, tag));
            }
        }
    }
    const auto& state = layer_->m_gameState;
    if (!mobile::healthy() || !sampleInputs()) return false;
    const auto p = state.m_cameraLastPosition;
    const float w = layer_->m_cameraWidth, h = layer_->m_cameraHeight, zoom = state.m_cameraZoom;
    if (!(zoom > 0 && w > 0 && h > 0) || !std::isfinite(p.x + p.y + w + h + zoom + state.m_cameraAngle)) return false;

    const bool rotated = state.m_cameraAngle && layer_->m_cameraWidthOffset;
    const float extraX = rotated ? layer_->m_cameraWidthOffset / zoom : 0.f;
    const float extraY = rotated ? layer_->m_cameraHeightOffset / zoom : 0.f;
    const float left = p.x - extraX * 0.5f, bottom = p.y - extraY * 0.5f;
    const float right = left + (w + extraX), top = bottom + (h + extraY);
    const float midY = CCDirector::get()->getWinSize().height * 0.5f + p.y;
    if (!std::isfinite(midY)) return false;

    const float flip = state.m_levelFlipProgress;
    if (!(flipZoom_ > 0) || !std::isfinite(flip + flipZoom_ + flipCameraX_ + enterRight_)) return false;
    const bool normal = layer_->m_cameraFlip == 1.f;
    const float progress = flip == 0.f || flip == 1.f ? 0.f : layer_->m_cameraFlip == -1.f ? 1.f - flip : flip;
    const uint32_t action = !progress ? 2u : progress >= .5f ? 1u :
        state.m_inSecondHalfOfFlipAnimation ? (normal ? 3u : 4u) : 0u;
    const uint32_t modes[]{enterEpoch_, uint32_t(effectData_.size()), action, uint32_t(liveParts_.size())};
    const auto width = CCDirector::get()->getWinSize().width / flipZoom_;
    const uint32_t zero = 0;
    B::storeCopy(counter_, sizeof(zero), &zero);
    if (easingCount_ != layer_->m_enterEasingValues.size()) return false;
    B::storeCopy(effects_, effectData_.size() * sizeof(Color), effectData_.data(), BufferUsage::Stream);
    const auto& variance = layer_->m_varianceValues;
    static_assert(std::tuple_size_v<std::remove_cvref_t<decltype(variance)>> == kEffectVarianceCount);

    for (float value : variance) if (!(std::abs(value) <= 1.f)) return false;
    B::storeCopy(variance_, sizeof(variance), variance.data(), BufferUsage::Stream);
    B::storeCopy(blends_, blendStates_.size() * sizeof(uint32_t), blendStates_.data(), BufferUsage::Stream);
    B::storeCopy(colors_, palette_.size() * sizeof(Color), palette_.data(), BufferUsage::Stream);
    B::storeCopy(groups_, offsets_.size() * sizeof(MobileCombo), offsets_.data(), BufferUsage::Stream);
    B::storeCopy(poseMap_, poseIndices_.size() * sizeof(uint32_t), poseIndices_.data(), BufferUsage::Stream);
    if (!poses_.empty())
        B::storeCopy(livePoses_, poses_.size() * sizeof(LivePose), poses_.data(), BufferUsage::Stream);
    if (!mobile::healthy()) return false;
    const auto previous = B::currentProgram();
    const uint32_t tiles = (slots_ + 127) / 128;
    const uint32_t limits[]{slots_, capacity_, uint32_t(palette_.size()), uint32_t(offsets_.size())};
    auto dispatch = [&](uint32_t program, std::initializer_list<ComputeBuffer> bindings) {
        B::useProgram(program);
        uint32_t i = 0;
        for (auto b : bindings) B::bindStorageBuffer(i++, b);
        B::setProgramUInt4(program, B::location(program, "u_count"), limits);
        B::setFloat4(B::location(program, "u_viewRect"), left, bottom, right, top);
        B::setFloat4(B::location(program, "u_cameraEdges"), p.x, p.x + w, midY, zoom);
        B::setProgramUInt4(program, B::location(program, "u_mode"), modes);
        B::setFloat4(B::location(program, "u_chunkOffset"), progress, flipCameraX_, width, enterRight_);
        B::setFloat4(B::location(program, "u_firstChunk"), layer_->m_sectionXFactor, layer_->m_sectionYFactor,
                     p.x + layer_->m_halfCameraWidth, 0.f);
        B::setFloat4(B::location(program, "u_start"), layer_->m_leftSectionIndex, layer_->m_bottomSectionIndex,
                     layer_->m_rightSectionIndex, layer_->m_topSectionIndex);
        const uint32_t counts[]{uint32_t(easingCount_), uint32_t(poses_.size()), 0, 0};
        B::setProgramUInt4(program, B::location(program, "u_firstGroup"), counts);
        B::dispatchCompute(tiles, 1, 1);
        while (i) B::bindStorageBuffer(--i, {});
        B::barrier(BarrierKind::Storage);
    };
    dispatch(quad_, {sprites_, scratch_, buffers_.commands, colors_, groups_, counter_, scratchIds_, livePoses_, {}, effects_, easing_, variance_, blends_, poseMap_});
    dispatch(stitch_, {scratch_, buffers_.vertices, buffers_.commands, {}, {}, counter_, scratchIds_, ids_,
                       buffers_.stitchedCommands});
    B::useProgram(previous);
    if (!mobile::finishFrame()) return false;
    DrawElementsIndirectCommand command{};
    B::readCopy(buffers_.stitchedCommands, sizeof(command), &command);
    if (debug_ && command.count / 6 > capacity_)
        log::warn(FEATHER_REPLAY_NAME " stitch_commands overflow: {} visible, {} available", command.count / 6, capacity_);
    if (!mobile::healthy() || command.instanceCount != 1 || command.baseVertex || command.firstIndex ||
        command.count % 6 || command.count / 6 > capacity_) return false;
    visible_ = command.count / 6;
    frame_ = frame;
    if (debug_ && std::exchange(firstFrame_, false))
        log::info(FEATHER_REPLAY_NAME " first frame {}: {} visible of {} quads, activeRoots={} poses={} poseSlots={}",
                  frame_, visible_, slots_, activeRoots_.size(), poses_.size(), liveParts_.size());
    if (debug_ && !snapFrame_ && !firstFrame_ && visible_ >= 500 && frame >= traceFrame_ + 60) {
        snapFrame_ = frame;
        trace_.line(fmt::format("snap: capture frame={} vis={} view=({:.1f},{:.1f},{:.1f},{:.1f}) cam=({:.1f},{:.1f},{:.1f},{:.1f},z={:.2f}) gl(cull={} depth={} scis={} blend={})",
            frame, visible_, left, bottom, right, top, p.x, p.y, w, h, zoom,
            int(glIsEnabled(GL_CULL_FACE)), int(glIsEnabled(GL_DEPTH_TEST)),
            int(glIsEnabled(GL_SCISSOR_TEST)), int(glIsEnabled(GL_BLEND))));
    }
    return true;
}

bool GpuStaticRenderer::drawChunks(Batch& batch, Plan& plan, std::span<const uint32_t> ids, size_t first, size_t last,
                                   const ios::MetalTrace* trace) {
    auto* atlas = batch.getTextureAtlas();

    if (!atlas || plan.owner.data() != &batch) return false;
    const unsigned count = atlas->getTotalQuads();
    if (count && (batch.m_bReorderChildDirty || count > atlas->getCapacity() || !atlas->m_pQuads)) return false;

    const auto insert = [&](unsigned at, size_t end) {
        if (end > first) plan.runs.push_back({at, uint32_t(first), uint32_t(end - first)});
        first = end;
    };
    plan.roots.clear();
    if (count) {
        auto* list = batch.getDescendants();
        if (!list || !list->data || !list->data->arr || list->data->num != count ||
            count > list->data->max) return false;
        CCNode* previous = nullptr;
        Order prevKey{};
        for (unsigned i = 0; i < count; ++i) {
            auto* entry = list->data->arr[i];
            auto* sprite = entry ? typeinfo_cast<Sprite*>(entry) : nullptr;
            if (!sprite || sprite->getAtlasIndex() != i || sprite->getBatchNode() != &batch) return false;
            CCNode* root = sprite;
            unsigned depth = 0;
            while (root && root->getParent() != &batch && ++depth < 64) root = root->getParent();
            if (!root || depth >= 64) return false;
            if (root != previous) {
                auto* rootSprite = typeinfo_cast<Sprite*>(root);
                if (!rootSprite) return false;
                const Order key{root->m_nZOrder, uint32_t(root->m_uOrderOfArrival)};
                if (previous && key < prevKey) return false;
                const auto boundary = std::lower_bound(plan.keys.begin(), plan.keys.end(), key);
                const auto slot = plan.begin + uint32_t(boundary - plan.keys.begin());
                insert(i, std::lower_bound(ids.begin() + first, ids.begin() + last, slot) - ids.begin());
                plan.roots.push_back(rootSprite);
                previous = root;
                prevKey = key;
            }
        }

        for (auto* rootSprite : plan.roots) {
            rootSprite->updateTransform();
            if (batch.getTextureAtlas() != atlas || atlas->getTotalQuads() != count ||
                batch.m_bReorderChildDirty || list != batch.getDescendants() || !list->data ||
                !list->data->arr || list->data->num != count || count > list->data->max ||
                !atlas->m_pQuads || count > atlas->getCapacity()) return false;
        }
    }
    insert(count, last);

    auto* shader = batch.getShaderProgram();
    auto* texture = plan.texture.data();
    const auto blend = batch.getBlendFunc();
    if (trace) trace->line(fmt::format("frame1: drawChunks material shader={} tex={} blend={}/{}",
        fmt::ptr(shader), fmt::ptr(texture), blend.src, blend.dst));
    if (!shader || !texture || batch.getTexture() != texture ||
        blend.src != plan.src || blend.dst != plan.dst) return false;
    const auto name = texture->getName();
    const auto program = shader->getProgram();
    if (!name || !program) return false;
    ccGLEnable(batch.m_eGLServerState);
    shader->use();
    if (trace) trace->line(fmt::format("frame1: drawChunks after use program={} name={}", program, name));
    shader->setUniformsForBuiltins();
    if (trace) trace->line("frame1: drawChunks after uniforms");
    ccGLBlendFunc(blend.src, blend.dst);
    ccGLBindTexture2D(name);
    if (!mobile::drawAtlas(buffers_, plan.runs, count ? atlas->m_pQuads : nullptr, count, visible_, trace)) return false;
    if (debug_ && std::exchange(firstDraw_, false))
        log::info(FEATHER_REPLAY_NAME " first stitched draw: {} spans and {} native quads", plan.runs.size(), count);
    return true;
}

bool GpuStaticRenderer::drawBatch(Batch* batch) {
    if (!active_) return false;
    auto it = batches_.find(batch);
    if (it == batches_.end() || !batch->isVisible()) return false;
    auto& plan = it->second;
    plan.runs.clear();
    const unsigned frame = CCDirector::get()->getTotalFrames();
    const bool traceCompute = debug_ && firstFrame_;
    if (traceCompute) traceFrame_ = frame;
    const bool traceDraw = debug_ && traceDraws_ < 3 && frame == traceFrame_;
    const auto breadcrumb = [&](const char* event, const char* result) {
        auto* atlas = batch->getTextureAtlas();
        trace_.line(fmt::format("frame1: drawBatch {} index={} ptr={} atlasQuads={} runs={} result={}",
            event, traceDraws_, fmt::ptr(batch), atlas ? atlas->getTotalQuads() : 0, plan.runs.size(), result));
    };
    if (traceDraw) {
        ++traceDraws_;
        breadcrumb("enter", "pending");
    }
    const auto done = [&](bool drawn) {
        if (traceDraw) breadcrumb("done", drawn ? "drawn" : pendingShutdown_ ? "fail" : "native");
        return drawn;
    };
    const char* stage = "ensureFrameComputed";
    if (traceCompute) trace_.line(fmt::format("frame1: ensureFrameComputed enter visible={} slots={}", visible_, slots_));
    const bool computed = ensureFrameComputed(frame);
    if (traceCompute) trace_.line(fmt::format("frame1: ensureFrameComputed done visible={} slots={} result={}",
        visible_, slots_, computed ? "ok" : "fail"));
    if (computed) {
        if (!visible_) return done(false);
        stage = "map visible IDs";
        const auto* ids = static_cast<const uint32_t*>(ComputeBackend::mapPersistent(ids_, visible_ * sizeof(uint32_t)));
        if (ids) {

            const auto* first = std::lower_bound(ids, ids + visible_, plan.begin);
            const auto* last = std::lower_bound(first, ids + visible_, plan.begin + plan.keys.size());
            const auto* trace = traceDraw && traceDraws_ == 1 ? &trace_ : nullptr;
            if (trace) trace->line(fmt::format("frame1: drawBatch mapped ids first={} last={}", first - ids, last - ids));
            const bool snapNow = debug_ && snapFrame_ && frame == snapFrame_;
            if (snapNow) {
                auto* atlas = batch->getTextureAtlas();
                plan.snapFrame = frame;
                plan.snapNative = atlas ? atlas->getTotalQuads() : 0;
                plan.snapReplay = uint32_t(last - first);
                plan.snapRuns = 0;
                plan.snapDrawn = false;
            }
            if (first == last) return done(false);
            stage = "drawChunks";
            if (drawChunks(*batch, plan, {ids, visible_}, first - ids, last - ids, trace)) {
                if (snapNow) {
                    plan.snapRuns = uint32_t(plan.runs.size());
                    plan.snapDrawn = true;
                }
                return done(true);
            }
        }
    }

    active_ = false;
    pendingShutdown_ = true;
    if (debug_) log::warn(FEATHER_REPLAY_NAME " {} failed, deferring native restoration", stage);
    refreshMiniStatsHud();
    return done(false);
}

}
#else
#include "Prefetch.hpp"
#include "ReplayMatrix.hpp"
#include "GpuStaticRendererInternal.hpp"
#include "ParticleBatch.hpp"
#include "ParticleDrawBarriers.hpp"
#include "PotatoShader.hpp"

#include <Geode/cocos/extensions/GUI/CCControlExtension/CCControlUtils.h>
#include <Geode/Geode.hpp>
#include <Geode/binding/AudioEffectsLayer.hpp>
#include <Geode/binding/ColorAction.hpp>
#include <Geode/binding/GJEffectManager.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/PlayLayer.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

using namespace geode::prelude;

namespace gdopti::gpu {
namespace {

unsigned batchRootSlots(const CCSpriteBatchNode& batch, const ccArray& roots) {
    return batch.m_bUseChildIndex && roots.childIndex != UINT32_MAX ? roots.childIndex : roots.num;
}

unsigned batchTransformCount(const CCSpriteBatchNode& batch, const ccArray& roots) {
    if (batchRootSlots(batch, roots) == roots.num) return roots.num;
    return static_cast<unsigned>(std::find(roots.arr, roots.arr + roots.num, nullptr) - roots.arr);
}

void updateDirtyAtlasSprite(CCSprite* sprite) {
    if (sprite->m_bDirty || sprite->m_bRecursiveDirty) {
        sprite->updateTransform();
    } else if (auto* children = sprite->m_pChildren; children && children->data && children->data->num) {

        for (auto* child : CCArrayExt<CCSprite*>(children)) updateDirtyAtlasSprite(child);
    }
}

auto upperAtlasOrder(auto first, auto last, uint64_t key) {
    if (last[-1] <= key) return last;
    constexpr std::ptrdiff_t shortRun = 4;
    const auto probeEnd = first + std::min(last - first, shortRun);
    for (; first != probeEnd; ++first) {
        if (*first > key) return first;
    }

    auto width = shortRun;
    while (last - first > width) {
        if (first[width - 1] > key) return std::upper_bound(first, first + width - 1, key);
        first += width;
        width *= 2;
    }
    return std::upper_bound(first, last - 1, key);
}

auto lowerAtlasOrder(auto first, auto last, uint64_t key) {
    if (last[-1] < key) return last;
    constexpr std::ptrdiff_t shortRun = 4;
    const auto probeEnd = first + std::min(last - first, shortRun);
    for (; first != probeEnd; ++first) {
        if (*first >= key) return first;
    }
    auto width = shortRun;
    while (last - first > width) {
        if (first[width - 1] >= key) return std::lower_bound(first, first + width - 1, key);
        first += width;
        width *= 2;
    }
    return std::lower_bound(first, last - 1, key);
}

bool invertMat4(const float* m, float* invOut) {
    float inv[16];
    inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];
    inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11] - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10] + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];

    const float det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (std::fabs(det) < 1e-12f) return false;
    const float invDet = 1.0f / det;
    for (int i = 0; i < 16; ++i) invOut[i] = inv[i] * invDet;
    return true;
}

}

void GpuStaticRenderer::updateComboInputs(GJEffectManager* em, bool selectedOnly) {
    GpuStageTimer detail(stageProfile(), GpuStage::comboVisibility);
    auto markDirty = [&](uint32_t i) {
        if (comboDirty_[i]) return;
        comboDirty_[i] = 1;
        dirtyCombos_.push_back(i);
    };
    if (!replayTransforms_) {
        for (uint32_t i = 0; i < comboCpu_.size(); ++i) {
            const auto& src = comboCpu_[i];
            auto& dst = comboGpu_[i];
            updateComboPosition(src, dst);
            const double rad = src.rotDeg * kDegToRad;
            const auto cs = static_cast<float>(std::cos(rad));
            const auto sn = static_cast<float>(std::sin(rad));
            dst.rotMat[0] = cs;
            dst.rotMat[1] = -sn;
            dst.rotMat[2] = sn;
            dst.rotMat[3] = cs;
        }
        initializeGroupBuffer_ = true;
    }

    if (++groupOpacityVisit_ == 0) {
        for (auto& sample : groupOpacitySamples_) sample.visit = 0;
        ++groupOpacityVisit_;
    }
    const auto opacityVisit = groupOpacityVisit_;
    const auto& visibleCombos = selectedOnly ? selectedCombos_ : representativeCombos_;
    constexpr size_t visLookahead = 8;
    const auto visibleCount = visibleCombos.size();
    for (size_t pos = 0; pos < visibleCount; ++pos) {
        if (pos + visLookahead < visibleCount) {
            const auto aheadIdx = visibleCombos[pos + visLookahead];
            const auto& ahead = comboRepRoutes_[aheadIdx];
            if (ahead.sampleActivation && replayTransforms_) {
                if (ahead.nativeActive) prefetchRead(&ahead.rep->m_bTransformDirty);
            } else if (ahead.anchorPose == AnchorPose::Affine) {
                prefetchRead(&ahead.rep->m_isActivated);
            } else {
                prefetchRead(&ahead.rep->m_isGroupDisabled);
                prefetchRead(&ahead.rep->m_opacityGroupCount);
            }
        }
        const auto i = visibleCombos[pos];
        auto& repRoute = comboRepRoutes_[i];
        auto* rep = repRoute.rep;
        if (repRoute.anchorPose == AnchorPose::Affine) {
            const bool active = repRoute.sampleActivation && replayTransforms_ ? repRoute.nativeActive : rep->m_isActivated;
            if (active) {
                auto& dst = comboGpu_[i];
                if (repRoute.sampleActivation) {

                    const auto color = rep->m_sQuad.bl.colors;
                    const std::array rgba{float(color.r), float(color.g), float(color.b), float(color.a)};
                    if (!std::ranges::equal(rgba, dst.rotMat)) {
                        std::ranges::copy(rgba, dst.rotMat);
                        markDirty(i);
                    }
                }

                if (!repRoute.sampleActivation && rep->getBatchNode() &&
                    (rep->m_bDirty || rep->m_bRecursiveDirty)) {
                    rep->updateTransform();
                }

                const auto affine = committedBatchTransform(*rep);
                const std::array axes{affine.a, affine.b, affine.c, affine.d};
                const std::array offset{affine.tx, affine.ty};
                if (!repRoute.affineActive || !std::ranges::equal(axes, dst.posMat) ||
                    !std::ranges::equal(offset, dst.posOffset)) {
                    repRoute.affineActive = true;
                    dst.areaModes |= kComboSampledAffine;
                    std::ranges::copy(axes, dst.posMat);
                    std::ranges::copy(offset, dst.posOffset);
                    markDirty(i);
                }
            } else {
                if (repRoute.affineActive) {
                    repRoute.affineActive = false;
                    comboGpu_[i].areaModes &= ~kComboSampledAffine;
                    markDirty(i);
                }

                if (repRoute.sampleActivation) continue;
            }
        }

        const bool visible = comboEnabled(rep, repRoute.linkedVisibility);
        float opacity = 1.0f;
        if (visible && rep->m_opacityGroupCount > 0) {
            if (em && rep->m_goEffectManager == em) {

                for (int j = 0; j < rep->m_opacityGroupCount; ++j) {
                    const auto id = std::clamp<int>((*rep->m_opacityGroups)[j], 0, kOpacityGroupCount - 1);
                    auto& sample = groupOpacitySamples_[id];
                    if (sample.visit != opacityVisit) {
                        sample.value = em->opacityModForGroup(id);
                        sample.visit = opacityVisit;
                    }
                    opacity *= sample.value;
                    if (opacity <= 0.0f) {
                        opacity = 0.0f;
                        break;
                    }
                }
            } else {
                opacity = rep->groupOpacityMod();
            }
        }
        if (repRoute.visible == visible &&
            std::bit_cast<uint32_t>(repRoute.opacity) == std::bit_cast<uint32_t>(opacity)) continue;
        repRoute.visible = visible;
        repRoute.opacity = opacity;
        auto& dst = comboGpu_[i];
        dst.visible = visible ? (repRoute.linkedVisibility ? 2u : 1u) : 0u;
        dst.opacity = opacity;
        markDirty(i);
    }

    detail.next(GpuStage::comboArea);
    areaSteps_.clear();
    const auto& areaCandidates = selectedOnly ? selectedAreaCombos_ : areaCombos_;
    const auto updateArea = [&](uint32_t i) {
        if (!activeAreaModes_[i]) {
            auto& dst = comboGpu_[i];
            if (dst.areaCount != 0) {
                dst.areaStart = dst.areaCount = dst.areaGeometryCount = 0;
                markDirty(i);
            }
            return;
        }
        const auto start = static_cast<uint32_t>(areaSteps_.size());
        uint32_t geometryCount = 0;
        for (const auto type : kAreaOrder) {
            const auto mode = static_cast<size_t>(type);
            if (type == GJAreaActionType::Fade) geometryCount = static_cast<uint32_t>(areaSteps_.size()) - start;
            if (!(activeAreaModes_[i] & (1u << mode))) continue;
            const auto& steps = pendingAreas_[i][mode];
            areaSteps_.insert(areaSteps_.end(), steps.begin(), steps.end());
        }
        const auto count = static_cast<uint32_t>(areaSteps_.size()) - start;
        auto& dst = comboGpu_[i];
        if (dst.areaStart == start && dst.areaCount == count && dst.areaGeometryCount == geometryCount) return;
        dst.areaStart = start;
        dst.areaCount = count;
        dst.areaGeometryCount = geometryCount;
        markDirty(i);
    };

    for (const auto i : areaCandidates) updateArea(i);
}

void GpuStaticRenderer::uploadComboInputs(bool useCocosProgramCache) {
    if (!initializeGroupBuffer_ && dirtyCombos_.empty()) return;
    if (initializeGroupBuffer_ || !comboPatchProgram_ || dirtyCombos_.size() * 2 >= comboGpu_.size()) {
        ComputeBackend::bindUpload(groupSsbo_);
        ComputeBackend::upload(comboGpu_.size() * sizeof(GroupComboGpuState),
                     comboGpu_.data(), BufferUsage::Dynamic);
        initializeGroupBuffer_ = false;
    } else {

        comboPatches_.clear();
        for (const auto i : dirtyCombos_) comboPatches_.push_back({comboGpu_[i], i});
        ComputeBackend::bindUpload(comboPatchSsbo_);
        ComputeBackend::upload(comboPatches_.size() * sizeof(ComboPatch),
                     comboPatches_.data(), BufferUsage::Stream);
        ComputeBackend::useProgram(comboPatchProgram_, useCocosProgramCache);
        ComputeBackend::bindStorageBuffer(0, groupSsbo_);
        ComputeBackend::bindStorageBuffer(1, comboPatchSsbo_);
        const auto count = static_cast<uint32_t>(comboPatches_.size());
        ComputeBackend::setUInt(uComboPatchCountLoc_, count);
        GpuElapsedScope elapsed(profileGpuElapsed_ ? &elapsedQueries_ : nullptr,
                                frameBufferFrame_, GpuElapsedQueries::Stage::compute);
        ComputeBackend::dispatchCompute((count + kComboPatchSize - 1) / kComboPatchSize, 1, 1);
        ComputeBackend::barrier(BarrierKind::Storage);
    }
    for (const auto i : dirtyCombos_) comboDirty_[i] = 0;
    dirtyCombos_.clear();
}

void GpuStaticRenderer::FrameInput::update(std::span<const std::byte> bytes, uint32_t frame) {
    const auto previousReadFrame = std::exchange(lastReadFrame, frame);
    if (bytes.empty() || (uploaded.size() >= bytes.size() &&
        std::memcmp(uploaded.data(), bytes.data(), bytes.size()) == 0)) return;

    ComputeBackend::bindUpload(handle);

    if (bytes.size() > capacity || previousReadFrame == frame) {
        capacity = std::max(capacity, std::bit_ceil(bytes.size()));
        ComputeBackend::resize(capacity, BufferUsage::Stream);
        uploaded.clear();
    }
    ComputeBackend::uploadSubData(0, bytes.size(), bytes.data());
    if (uploaded.size() < bytes.size()) uploaded.resize(bytes.size());
    std::memcpy(uploaded.data(), bytes.data(), bytes.size());
}

void GpuStaticRenderer::ColorInput::markChanged(uint32_t slot) {
    if (dirty.empty()) return;
    const auto page = slot / kColorPageSlots;
    if (!std::exchange(dirty[page], uint8_t{1})) dirtyPages.push_back(page);
}

size_t GpuStaticRenderer::ColorInput::update(std::span<const ColorValue> colors, size_t denseSlots, uint32_t frame) {
    const auto previousReadFrame = std::exchange(lastReadFrame, frame);
    if (!dirty.empty() && dirtyPages.empty()) return 0;

    ComputeBackend::bindUpload(handle);
    size_t bytes = 0;
    const bool newStore = dirty.empty() || previousReadFrame == frame;
    if (newStore || dirtyPages.size() > dirty.size() / 2) {
        bytes = colors.size_bytes();
        if (denseSlots) {

            if (newStore) {
                ComputeBackend::resize(bytes + denseSlots * sizeof(ColorValue), BufferUsage::Dynamic);
                denseSources.clear();
            }
            ComputeBackend::uploadSubData(0, bytes, colors.data());
        } else {
            ComputeBackend::upload(bytes, colors.data(), BufferUsage::Stream);
        }
        if (dirty.empty()) dirty.resize((colors.size() + kColorPageSlots - 1) / kColorPageSlots);
    } else {
        std::ranges::sort(dirtyPages);
        for (size_t i = 0; i < dirtyPages.size();) {
            const auto first = dirtyPages[i++];
            auto end = first + 1;
            while (i < dirtyPages.size() && dirtyPages[i] == end) {
                ++end;
                ++i;
            }
            const auto start = size_t{first} * kColorPageSlots;
            const auto count = std::min(size_t{end} * kColorPageSlots, colors.size()) - start;
            const auto size = count * sizeof(ColorValue);
            ComputeBackend::uploadSubData(start * sizeof(ColorValue), size, colors.data() + start);
            bytes += size;
        }
    }
    for (const auto page : dirtyPages) dirty[page] = 0;
    dirtyPages.clear();
    return bytes;
}

std::vector<uint32_t> GpuStaticRenderer::packDenseColorSlots() {
    if (!layer_->m_effectManager || extraColorSlots_.size() < kDenseColorMinSlots) return {};

    std::vector<uint8_t> usedAsInput(extraColorSlots_.size(), 0);
    for (const auto& entry : extraColorSlots_) {
        if (entry.baseSlot >= kColorChannelCount) usedAsInput[entry.baseSlot - kColorChannelCount] = 1;
        if (entry.opacitySlot != UINT32_MAX && entry.opacitySlot >= kColorChannelCount) {
            usedAsInput[entry.opacitySlot - kColorChannelCount] = 1;
        }
    }
    std::vector<TransformRange> bySource(kColorChannelCount + extraColorSlots_.size());
    std::vector<uint8_t> eligible(extraColorSlots_.size(), 0);
    for (size_t i = 0; i < extraColorSlots_.size(); ++i) {
        const auto& entry = extraColorSlots_[i];
        if (usedAsInput[i] || entry.isGroupPulse || entry.opacitySlot != UINT32_MAX ||
            !(std::abs(entry.hsv.h) <= 360.0f) ||
            !std::isfinite(entry.hsv.s) || !std::isfinite(entry.hsv.v)) continue;
        eligible[i] = 1;
        ++bySource[entry.baseSlot].count;
    }
    uint32_t denseCount = 0;
    for (auto& range : bySource) {
        if (range.count < kDenseColorMinSlots) continue;
        range.start = denseCount;
        denseCount += range.count;
    }
    if (!denseCount) return {};

    denseColorProgram_ = submitDenseColorProgram();
    if (!denseColorProgram_) return {};
    denseColorSlots_ = denseCount;

    for (uint32_t source = 0; source < bySource.size(); ++source) {
        if (bySource[source].count >= kDenseColorMinSlots) {
            denseColorRanges_.push_back({source, bySource[source]});
        }
    }
    std::vector<ColorValue> adjustments(denseCount);
    const auto cpuCount = extraColorSlots_.size() - denseCount;
    const auto gpuStart = static_cast<uint32_t>(kColorChannelCount + cpuCount);
    std::vector<uint32_t> remap(extraColorSlots_.size());
    std::vector<ExtraColorSlot> cpuSlots;
    cpuSlots.reserve(cpuCount);
    for (size_t i = 0; i < extraColorSlots_.size(); ++i) {
        auto& entry = extraColorSlots_[i];
        if (eligible[i] && bySource[entry.baseSlot].count >= kDenseColorMinSlots) {
            const auto index = bySource[entry.baseSlot].start++;
            const auto& hsv = entry.hsv;
            adjustments[index] = {hsv.h, hsv.s, hsv.v,
                                  static_cast<float>(hsv.absoluteSaturation + 2 * hsv.absoluteBrightness)};
            remap[i] = gpuStart + index;
        } else {
            if (entry.baseSlot >= kColorChannelCount) entry.baseSlot = remap[entry.baseSlot - kColorChannelCount];
            if (entry.opacitySlot != UINT32_MAX && entry.opacitySlot >= kColorChannelCount) {
                entry.opacitySlot = remap[entry.opacitySlot - kColorChannelCount];
            }
            remap[i] = static_cast<uint32_t>(kColorChannelCount + cpuSlots.size());
            cpuSlots.push_back(std::move(entry));
        }
    }
    for (auto& range : denseColorRanges_) {
        if (range.sourceSlot >= kColorChannelCount) range.sourceSlot = remap[range.sourceSlot - kColorChannelCount];
    }
    extraColorSlots_ = std::move(cpuSlots);
    denseColorUpdates_.reserve(denseColorRanges_.size());
    denseColorUpdateSsbo_ = ComputeBackend::createBuffer();
    denseColorSsbo_ = ComputeBackend::createBuffer();
    ComputeBackend::bindUpload(denseColorSsbo_);
    ComputeBackend::upload(adjustments.size() * sizeof(ColorValue), adjustments.data(), BufferUsage::Static);
    ComputeBackend::bindUpload({});
    return remap;
}

void GpuStaticRenderer::buildColorDependencies() {
    const auto extraCount = extraColorSlots_.size();
    const auto count = kColorChannelCount + extraCount;
    colorBuffer_.assign(count, ColorValue{1.0f, 1.0f, 1.0f, 1.0f});
    slotColors_.assign(count, ccc3(255, 255, 255));
    colorBlending_.assign(kColorChannelCount, 0u);
    colorDependents_.resize(count);
    hsvInputs_.assign(extraCount, UINT32_MAX);
    colorSlotState_.assign(extraCount, 1);
    slotOnScreenCount_.assign(extraCount, 0);
    for (const uint32_t slot : alwaysActiveExtraColorSlots_) {
        slotOnScreenCount_[slot - static_cast<uint32_t>(kColorChannelCount)] = 1;
    }
    colorSlotDepth_.resize(extraCount);
    flatColorSlots_.clear();
    flatColorSlots_.reserve(extraCount);
    pulseGroupStorage_.clear();
    const auto nextDepth = [&](uint32_t slot) {
        return slot < kColorChannelCount ? 0u : colorSlotDepth_[slot - kColorChannelCount] + 1;
    };
    for (uint32_t i = 0; i < extraCount; ++i) {
        const auto slot = static_cast<uint32_t>(kColorChannelCount) + i;
        const auto& entry = extraColorSlots_[i];
        colorDependents_[entry.baseSlot].push_back(slot);
        const auto opacitySlot = entry.opacitySlot == UINT32_MAX ? entry.baseSlot : entry.opacitySlot;
        if (opacitySlot != entry.baseSlot) colorDependents_[opacitySlot].push_back(slot);
        const auto pulseFirst = static_cast<uint32_t>(pulseGroupStorage_.size());
        const auto pulseCount = static_cast<uint16_t>(entry.pulseGroups.size());
        if (pulseCount) {
            pulseGroupStorage_.insert(pulseGroupStorage_.end(), entry.pulseGroups.begin(), entry.pulseGroups.end());
            for (const auto group : entry.pulseGroups) pulseColorSlots_[group].push_back(slot);
        }
        flatColorSlots_.push_back({
            entry.baseSlot, entry.opacitySlot, pulseFirst, pulseCount,
            static_cast<uint8_t>(entry.isGroupPulse ? 1 : 0),
            static_cast<uint8_t>(entry.mainColor ? 1 : 0),
            entry.hsv,
        });

        const auto depth = std::max(nextDepth(entry.baseSlot), nextDepth(opacitySlot));
        colorSlotDepth_[i] = depth;
        if (depth >= pendingColorSlots_.size()) pendingColorSlots_.resize(depth + 1);
    }
    extraColorSlots_.clear();
    extraColorSlots_.shrink_to_fit();
    if (!pulseColorSlots_.empty()) {
        activePulseGroups_.assign(size_t{UINT16_MAX} + 1, 0);
        pulseColorSlotsByGroup_.assign(size_t{UINT16_MAX} + 1, nullptr);
        for (const auto& [group, slots] : pulseColorSlots_) {
            if (group >= 0 && static_cast<size_t>(group) < pulseColorSlotsByGroup_.size()) {
                pulseColorSlotsByGroup_[static_cast<size_t>(group)] = &slots;
            }
        }
        pulseOrderBits_.assign((extraCount + 63) / 64, 0);
    }
}

void GpuStaticRenderer::queueColorSlot(uint32_t slot, bool forceQueue) {
    const auto index = slot - static_cast<uint32_t>(kColorChannelCount);
    auto& state = colorSlotState_[index];
    if (forceQueue || slotOnScreenCount_[index] != 0) {
        if (state != 2) {
            state = 2;
            pendingColorSlots_[colorSlotDepth_[index]].push_back(slot);
        }
    } else if (state == 0) {
        state = 1;
    }
}

void GpuStaticRenderer::activateTileColors(uint32_t tileIndex) {
    auto& tile = sectionTiles_[tileIndex];
    if (tile.colorSelected) return;
    tile.colorSelected = true;
    if (!tile.extraColors.count) return;
    for (const uint32_t slot : std::span(chunkExtraColors_).subspan(tile.extraColors.start, tile.extraColors.count)) {
        const uint32_t idx = slot - static_cast<uint32_t>(kColorChannelCount);
        if (slotOnScreenCount_[idx]++ == 0 && colorSlotState_[idx] == 1) {
            colorSlotState_[idx] = 2;
            pendingColorSlots_[colorSlotDepth_[idx]].push_back(slot);
        }
    }
}

void GpuStaticRenderer::deactivateTileColors(uint32_t tileIndex) {
    auto& tile = sectionTiles_[tileIndex];
    if (!tile.colorSelected) return;
    tile.colorSelected = false;
    if (!tile.extraColors.count) return;
    for (const uint32_t slot : std::span(chunkExtraColors_).subspan(tile.extraColors.start, tile.extraColors.count)) {
        const uint32_t idx = slot - static_cast<uint32_t>(kColorChannelCount);
        --slotOnScreenCount_[idx];
    }
}

void GpuStaticRenderer::updateColorSlot(uint32_t slot, ccColor3B rgb, float opacity) {
    auto& color = colorBuffer_[slot];
    const bool rgbChanged = slotColors_[slot] != rgb;
    if (!rgbChanged && std::bit_cast<uint32_t>(color[3]) == std::bit_cast<uint32_t>(opacity)) return;
    if (rgbChanged) {
        slotColors_[slot] = rgb;
        color[0] = static_cast<float>(rgb.r) / 255.0f;
        color[1] = static_cast<float>(rgb.g) / 255.0f;
        color[2] = static_cast<float>(rgb.b) / 255.0f;
    }
    color[3] = opacity;
    for (auto& buffers : frameBuffers_) buffers.color.markChanged(slot);
    if (featherExtrapCompiled_ && !featherExtrapActive_) {
        if (extrapTouchedColorFlags_.size() < colorBuffer_.size()) {
            extrapTouchedColorFlags_.resize(colorBuffer_.size(), 0);
        }
        if (!extrapTouchedColorFlags_[slot]) {
            extrapTouchedColorFlags_[slot] = 1;
            extrapTouchedColorSlots_.push_back(slot);
        }
    }
    const bool forceQueue = forceQueueColors_;
    for (const auto dependent : colorDependents_[slot]) queueColorSlot(dependent, forceQueue);
}

void GpuStaticRenderer::updateColors(GJEffectManager& effects, bool selectedOnly) {
    const bool forceQueue = !selectedOnly;
    forceQueueColors_ = forceQueue;
    if (forceQueue && !colorSlotState_.empty()) {
        for (uint32_t i = 0; i < colorSlotState_.size(); ++i) {
            if (colorSlotState_[i] == 1) {
                colorSlotState_[i] = 2;
                pendingColorSlots_[colorSlotDepth_[i]].push_back(static_cast<uint32_t>(kColorChannelCount) + i);
            }
        }
    }
    for (const auto& prev : previousPulseGroups_) {
        activePulseGroups_[static_cast<uint16_t>(prev.group)] = 0;
        for (const auto slot : *prev.slots) queueColorSlot(slot, forceQueue);
    }
    previousPulseGroups_.clear();
    if (!pulseColorSlots_.empty()) {
        for (const auto& [group, pulses] : effects.m_pulseEffectMap) {
            if (pulses.empty()) continue;
            const std::vector<uint32_t>* slots = nullptr;
            if (group >= 0 && static_cast<size_t>(group) < pulseColorSlotsByGroup_.size()) {
                slots = pulseColorSlotsByGroup_[static_cast<size_t>(group)];
            } else {
                const auto it = pulseColorSlots_.find(group);
                if (it != pulseColorSlots_.end()) slots = &it->second;
            }
            if (!slots) continue;
            activePulseGroups_[static_cast<uint16_t>(group)] = 1;
            previousPulseGroups_.push_back({group, slots});
            for (const auto slot : *slots) queueColorSlot(slot, forceQueue);
        }
    }

    for (const int id : activeColorChannels_) {
        const auto* colorSprite = findColorSprite(effects, id);

        const auto rgb = id == 1010 ? ccBLACK :
            colorSprite && id != 1011 ? colorSprite->m_copyColor : ccWHITE;
        const float opacityByte = colorSprite ? colorSprite->m_opacity : 255.0f;

        const auto byte = std::abs(opacityByte) < 2147483648.0f
            ? static_cast<uint8_t>(static_cast<int32_t>(opacityByte)) : uint8_t{0};
        const float opacity = byte >= 250 ? 1.0f : static_cast<float>(byte) * 0.004f;
        const bool blends = channelAlwaysBlends(id) ||
            (colorSprite && colorSprite->m_colorAction ? colorSprite->m_colorAction->m_blending : effects.shouldBlend(id));
        colorBlending_[id] = static_cast<uint32_t>(blends);
        updateColorSlot(id, rgb, opacity);
    }

    if (flatColorSlots_.empty()) {
        forceQueueColors_ = false;
        return;
    }

    if (!previousPulseGroups_.empty() && !pendingColorSlots_.empty()) {
        auto& slots = pendingColorSlots_.front();
        if (slots.size() < 64 || slots.size() < pulseOrderBits_.size()) {
            std::ranges::sort(slots);
        } else {
            for (const auto slot : slots) {
                const auto i = slot - kColorChannelCount;
                pulseOrderBits_[i / 64] |= uint64_t{1} << (i % 64);
            }
            auto out = slots.begin();
            uint32_t base = static_cast<uint32_t>(kColorChannelCount);
            for (auto& word : pulseOrderBits_) {
                auto bits = std::exchange(word, uint64_t{0});
                while (bits) {
                    *out++ = base + static_cast<uint32_t>(std::countr_zero(bits));
                    bits &= bits - 1;
                }
                base += 64;
            }
        }
    }
    if (++pulseColorVisit_ == 0) {
        for (auto& memo : pulseColorMemo_) memo.visit = 0;
        ++pulseColorVisit_;
    }
    struct RgbHsvCacheEntry {
        uint32_t key = 0;
        uint32_t visit = 0;
        double h = 0.0, s = 0.0, v = 0.0;
    };
    static std::array<RgbHsvCacheEntry, 256> rgbHsvCache{};
    static uint32_t rgbHsvVisit = 0;
    if (++rgbHsvVisit == 0) {
        for (auto& e : rgbHsvCache) e.visit = 0;
        ++rgbHsvVisit;
    }
    const auto hsvVisit = rgbHsvVisit;
    auto fastTransformColor = [&](ccColor3B srcRgb, uint32_t packed, const ccHSVValue& adj) -> ccColor3B {
        if (!(std::abs(adj.h) <= 360.0f) || !std::isfinite(adj.s) || !std::isfinite(adj.v)) {
            return GameToolbox::transformColor(srcRgb, adj);
        }
        if (adj.h == 0.0f && adj.s == 1.0f && adj.v == 1.0f &&
            !adj.absoluteSaturation && !adj.absoluteBrightness) {
            return srcRgb;
        }
        const size_t slot = ((packed * 0x9e3779b1u) >> 24u);
        auto& cached = rgbHsvCache[slot];
        if (cached.visit != hsvVisit || cached.key != packed) {
            constexpr float normalize = 1.0f / 255.0f;
            const auto hsv = cocos2d::extension::CCControlUtils::HSVfromRGB({
                srcRgb.r * normalize, srcRgb.g * normalize, srcRgb.b * normalize, 1.0,
            });
            cached = {packed, hsvVisit, hsv.h, hsv.s, hsv.v};
        }
        double hue = cached.h;
        if (adj.h != 0.0f) {
            hue += static_cast<double>(adj.h);
            if (hue < 0.0) hue += 360.0;
            else if (hue > 360.0) hue = static_cast<double>(static_cast<int>(hue) % 360);
        }
        constexpr double minimum = 0.00009999999747378752;
        const double s = std::clamp(adj.absoluteSaturation ? cached.s + static_cast<double>(adj.s)
                                                           : cached.s * static_cast<double>(adj.s), minimum, 1.0);
        const double v = std::clamp(adj.absoluteBrightness ? cached.v + static_cast<double>(adj.v)
                                                           : cached.v * static_cast<double>(adj.v), minimum, 1.0);
        const double position = (hue >= 360.0 ? 0.0 : hue) * 0.01666666753590107;
        const int sector = static_cast<int>(position);
        const double fraction = position - static_cast<double>(sector);
        const double low = v * (1.0 - s);
        const double down = v * (1.0 - s * fraction);
        const double up = v * (1.0 - s * (1.0 - fraction));
        double rr, gg, bb;
        switch (sector) {
            case 0: rr = v; gg = up; bb = low; break;
            case 1: rr = down; gg = v; bb = low; break;
            case 2: rr = low; gg = v; bb = up; break;
            case 3: rr = low; gg = down; bb = v; break;
            case 4: rr = up; gg = low; bb = v; break;
            default: rr = v; gg = low; bb = down; break;
        }
        return ccc3(static_cast<GLubyte>(static_cast<int>(rr * 255.0) & 255),
                    static_cast<GLubyte>(static_cast<int>(gg * 255.0) & 255),
                    static_cast<GLubyte>(static_cast<int>(bb * 255.0) & 255));
    };
    const auto pulseVisit = pulseColorVisit_;
    const bool anyActivePulse = !previousPulseGroups_.empty();
    const auto* pulseGroupsData = pulseGroupStorage_.data();
    for (auto& pending : pendingColorSlots_) {
        for (const auto slot : pending) {
            const uint32_t index = slot - static_cast<uint32_t>(kColorChannelCount);
            colorSlotState_[index] = 0;
            const auto& entry = flatColorSlots_[index];
            auto rgb = slotColors_[entry.baseSlot];
            if (entry.isGroupPulse) {
                if (anyActivePulse) {
                    const int16_t* groups = pulseGroupsData + entry.pulseFirst;
                    for (uint32_t g = 0; g < entry.pulseCount; ++g) {
                        const int16_t group = groups[g];
                        if (activePulseGroups_[static_cast<uint16_t>(group)]) {
                            const uint64_t memoKey =
                                (uint64_t{static_cast<uint16_t>(group)} << 25u) |
                                (uint64_t{entry.mainColor} << 24u) |
                                (uint64_t{rgb.r} << 16u) | (uint64_t{rgb.g} << 8u) | uint64_t{rgb.b};
                            const size_t bucket = ((memoKey * 0x9e3779b97f4a7c15ull) >> 53u);
                            auto& memo = pulseColorMemo_[bucket];
                            if (memo.visit == pulseVisit && memo.key == memoKey) {
                                rgb = memo.result;
                            } else {
                                rgb = effects.colorForGroupID(group, rgb, entry.mainColor != 0);
                                memo = {memoKey, pulseVisit, rgb};
                            }
                        }
                    }
                }
            } else {
                const uint32_t input = packColor(rgb);
                if (std::exchange(hsvInputs_[index], input) != input) {
                    rgb = fastTransformColor(rgb, input, entry.hsv);
                } else {
                    rgb = slotColors_[slot];
                }
            }
            const auto opacitySlot = entry.opacitySlot == UINT32_MAX ? entry.baseSlot : entry.opacitySlot;
            updateColorSlot(slot, rgb, colorBuffer_[opacitySlot][3]);
        }
        pending.clear();
    }
    forceQueueColors_ = false;
}

void GpuStaticRenderer::updateDenseColors(ColorInput& input, bool useCocosProgramCache) {
    if (denseColorRanges_.empty()) return;
    input.denseSources.resize(denseColorRanges_.size(), ColorValue{0.0f, 0.0f, 0.0f, -1.0f});
    denseColorUpdates_.clear();
    uint32_t groups = 0;
    for (size_t i = 0; i < denseColorRanges_.size(); ++i) {
        const auto& range = denseColorRanges_[i];
        const auto& color = colorBuffer_[range.sourceSlot];
        auto& uploaded = input.denseSources[i];
        if (std::memcmp(uploaded.data(), color.data(), sizeof(ColorValue)) == 0) continue;
        uploaded = color;
        const auto bytes = slotColors_[range.sourceSlot];
        constexpr float normalize = 1.0f / 255.0f;
        const auto hsv = cocos2d::extension::CCControlUtils::HSVfromRGB({
            bytes.r * normalize, bytes.g * normalize, bytes.b * normalize, 1.0,
        });
        const auto offset = range.slots.start;
        denseColorUpdates_.push_back({{hsv.h, hsv.s, hsv.v, 0.0}, color,
            {offset, static_cast<uint32_t>(colorBuffer_.size()) + offset, range.slots.count, groups}});
        groups += (range.slots.count + kDenseColorGroupSize - 1) / kDenseColorGroupSize;
    }
    if (!groups) return;

    const auto bytes = denseColorUpdates_.size() * sizeof(DenseColorUpdate);
    if (auto* profile = stageProfile()) profile->colorUploadBytes += bytes;
    ComputeBackend::bindUpload(denseColorUpdateSsbo_);
    ComputeBackend::upload(bytes, denseColorUpdates_.data(), BufferUsage::Stream);
    ComputeBackend::useProgram(denseColorProgram_, useCocosProgramCache);
    ComputeBackend::bindStorageBuffer(0, input.handle);
    ComputeBackend::bindStorageBuffer(1, denseColorSsbo_);
    ComputeBackend::bindStorageBuffer(2, denseColorUpdateSsbo_);
    ComputeBackend::setUInt(uDenseCountLoc_, static_cast<uint32_t>(denseColorUpdates_.size()));
    GpuElapsedScope elapsed(profileGpuElapsed_ ? &elapsedQueries_ : nullptr, frameBufferFrame_,
                            GpuElapsedQueries::Stage::compute);
    for (uint32_t first = 0; first < groups;) {
        const auto count = std::min(65535u, groups - first);
        ComputeBackend::setUInt(uDenseFirstGroupLoc_, first);
        ComputeBackend::dispatchCompute(count, 1, 1);
        first += count;
    }
    ComputeBackend::barrier(BarrierKind::Storage);
}

void GpuStaticRenderer::dispatchHeldFramePatches(bool useCocosProgramCache) {
    if (heldFramePatches_.empty()) return;

    for (const auto& sample : heldCenterSamples_) {
        auto& sprite = cpuSprites_[sample.index];
        const auto& combo = comboCpu_[sprite.comboIndex];

        const bool areaMove = !combo.journalsPosition && (combo.areaModes & areaModeBit(GJAreaActionType::Move)) != 0u;
        const std::array center{sample.object->m_positionX - (areaMove ? sample.object->m_positionXOffset : 0.0f),
                                sample.object->m_positionY - (areaMove ? sample.object->m_positionYOffset : 0.0f)};
        std::ranges::copy(center, sprite.liveCenter);
        const auto words = std::bit_cast<std::array<uint32_t, 4>>(center);
        for (size_t i = 0; i < words.size(); ++i)
            heldFramePatches_[sample.firstWord + i][1] = words[i];
    }
    heldCenterSamples_.clear();
    dispatchSpritePatches(heldFramePatches_, useCocosProgramCache);
    heldFramePatches_.clear();
}

void GpuStaticRenderer::dispatchSpritePatches(std::span<const SpritePatch> patches, bool useCocosProgramCache) {

    ComputeBackend::bindUpload(comboPatchSsbo_);
    ComputeBackend::upload(patches.size_bytes(), patches.data(), BufferUsage::Stream);
    ComputeBackend::useProgram(spritePatchProgram_, useCocosProgramCache);
    ComputeBackend::bindStorageBuffer(0, spriteSsbo_);
    ComputeBackend::bindStorageBuffer(1, comboPatchSsbo_);
    const auto count = static_cast<uint32_t>(patches.size());
    ComputeBackend::setUInt(uSpritePatchCount_, count);
    ComputeBackend::dispatchCompute((count + 63u) / 64u, 1, 1);
    ComputeBackend::barrier(BarrierKind::Storage);
}

void GpuStaticRenderer::ensureFrameComputed(bool visibilityOnly) {
    if (!active_ || !layer_) return;
    const unsigned int frame = CCDirector::get()->getTotalFrames();
    if (!visibilityOnly) {

        if (!readyHeldFrames_.empty()) resolveHeldFrames(layer_, true);
        if (lastComputedFrame_ == frame) return;
        lastComputedFrame_ = frame;
    } else {
        replayCache_.valid = false;
    }
    auto* profile = stageProfile();
    if (profile && !visibilityOnly) {
        ++profile->drawFrames;
        if (profileGpuElapsed_) elapsedQueries_.markDraw(frame, layer_->m_gameState.m_levelTime);
    }
    GpuStageTimer visibilityPass(visibilityOnly ? profile : nullptr, GpuStage::visCompute);
    GpuStageTimer stage(profile, GpuStage::frameSetup);
    if (!visibilityOnly) {

        GpuStageTimer query(profile, GpuStage::vaoQuery);
        drawRestoreVao_ = gdopti::gpu::spriteStreamVertexArray();
    }
    bool overdrawBegun = false;
    float mvp[16]{};
    bool hasMvp = false;
    if (!visibilityOnly && tryReuseCachedFrame(frame, overdrawBegun, mvp, hasMvp)) {
        lastFrameReusedCache_ = true;
        return;
    }
    if (!visibilityOnly) lastFrameReusedCache_ = false;
    if (frameBufferFrame_ != frame) {
        frameBufferIndex_ = (frameBufferIndex_ + 1) % kFrameRingSize;
        frameBufferFrame_ = frame;
    } else if (!visibilityOnly) {

        ComputeBackend::barrier(BarrierKind::Storage);
    }
    auto& buffers = frameBuffers_[frameBufferIndex_];

    float invMvp[16]{};
    float viewMinX = -1e9f, viewMinY = -1e9f, viewMaxX = 1e9f, viewMaxY = 1e9f;

    if ((!shaderLevel_ || cullDeco_) && !visibilityOnly) {
        if (!hasMvp) {
            kmMat4 proj{}, mv{};
            kmGLGetMatrix(KM_GL_PROJECTION, &proj);
            kmGLGetMatrix(KM_GL_MODELVIEW, &mv);
            mulMat4(proj.mat, mv.mat, mvp);
            hasMvp = true;
        }
        if (!shaderLevel_ && invertMat4(mvp, invMvp)) {
            viewMinX = viewMinY = std::numeric_limits<float>::max();
            viewMaxX = viewMaxY = -std::numeric_limits<float>::max();
            static constexpr std::array<std::array<float, 2>, 4> ndcCorners = {{
                {{-1.0f, -1.0f}}, {{1.0f, -1.0f}}, {{1.0f, 1.0f}}, {{-1.0f, 1.0f}},
            }};
            for (const auto& c : ndcCorners) {
                const float x = invMvp[0] * c[0] + invMvp[4] * c[1] + invMvp[12];
                const float y = invMvp[1] * c[0] + invMvp[5] * c[1] + invMvp[13];
                const float w = invMvp[3] * c[0] + invMvp[7] * c[1] + invMvp[15];
                const float wx = x / w;
                const float wy = y / w;
                viewMinX = std::min(viewMinX, wx);
                viewMinY = std::min(viewMinY, wy);
                viewMaxX = std::max(viewMaxX, wx);
                viewMaxY = std::max(viewMaxY, wy);
            }
        }
    }

    stage.next(GpuStage::comboInputs);
    auto* em = layer_->m_effectManager;
    const auto& drawGs = layer_->m_gameState;
    const CCPoint drawP1 = layer_->m_player1 ? layer_->m_player1->m_position : CCPoint{};
    const bool extrapolatedDraw = !visibilityOnly && !featherExtrapActive_ && visSnapshot_.valid && (
        drawGs.m_cameraLastPosition.x != visSnapshot_.cameraLastPosition.x ||
        drawGs.m_cameraLastPosition.y != visSnapshot_.cameraLastPosition.y ||
        drawGs.m_cameraPosition.x != visSnapshot_.cameraPosition.x ||
        drawGs.m_cameraPosition.y != visSnapshot_.cameraPosition.y ||
        drawP1.x != visSnapshot_.player1Position.x ||
        drawP1.y != visSnapshot_.player1Position.y);
    if (extrapolatedDraw) externalExtrapolation_ = true;
    if (replayTransforms_) {
        GpuStageTimer transforms(profile, GpuStage::comboAnchors);
        if (!visibilityOnly && !featherExtrapActive_ && externalExtrapolation_ && visAnchorsCaptured_) {
            sampleExtrapDrawAnchors();
        } else if (!visibilityOnly && featherExtrapActive_ && visAnchorsCaptured_) {

            for (size_t i = 0; i < sampleActivationAbsAnchorCount_; ++i) {
                auto& route = absoluteAnchorRoutes_[i];
                if (route.active && batchCommitsTransform(*route.rep)) {
                    (void)route.rep->nodeToParentTransform();
                }
            }
        } else {
            clearExtrapOffsets();
            sampleReplayAnchors(visibilityOnly ? AnchorVisit::Visibility : AnchorVisit::Draw);
        }
        transforms.next(GpuStage::sectionTransforms);
        updateSectionBoundsFromJournal();
    }
    if (hasArea_) refreshAreaTables();
    if (changedAreaDispatches_ || areaMoveBoundsDirty_) {
        const auto displacement = linkedAreaCombos_.empty() ? areaModeBit(GJAreaActionType::Move) : kAreaGeometry;
        const bool displacementChanged = std::exchange(areaMoveBoundsDirty_, false) ||
            (changedAreaDispatches_ & displacement);
        prepareAreaCombos();
        if (displacementChanged) updateAreaMoveBounds();
    }
    if (!visibilityOnly) {
        stage.next(GpuStage::prepChunks, false);
        selectSectionTiles();
        stage.next(GpuStage::comboInputs);
    }
    const bool selectedOnly = !visibilityOnly && !sectionTiles_.empty() && chunkSectionsValid_ &&
        staticSectionFactors_ == std::array{layer_->m_sectionXFactor, layer_->m_sectionYFactor};
    updateComboInputs(em, selectedOnly);
    stage.next(GpuStage::colors);
    if (em) updateColors(*em, selectedOnly);
    if (!visibilityOnly && featherExtrapActive_) applyFeatherExtrapGpuState();
    std::array<float, 2> cachedViewport{};
    std::array<float, 2> cachedWinSize{};
    if (!visibilityOnly) {
        stage.next(GpuStage::prepChunks);
        if (overdrawPass_.enabled() || cullDeco_) {
            const auto viewport = CCDirector::get()->getOpenGLView()->getViewPortRect().size;
            cachedViewport = {viewport.width, viewport.height};
            if (overdrawPass_.enabled() && !overdrawBegun) {
                overdrawPass_.beginFrame(nodeGroups_, viewport.width, viewport.height, hasMvp ? mvp : nullptr);
            }
        }
        if (hasScreenSprites_ || uClassicEnterMidYLoc_ >= 0) {
            const auto winSize = CCDirector::get()->getWinSize();
            cachedWinSize = {winSize.width, winSize.height};
        }
        prepareOrderedChunks(buffers);
        stage.next(GpuStage::chunkUploads);
        uploadOrderedChunks(buffers, frame);
    }

    stage.next(GpuStage::inputUploads);
    const auto colorUploadBytes = buffers.color.update(colorBuffer_, denseColorSlots_, frame);
    if (profile) profile->colorUploadBytes += colorUploadBytes;
    buffers.blend.update(std::as_bytes(std::span(colorBlending_)), frame);
    stage.next(GpuStage::frameSetup, false);
    uint32_t prevProgram = 0;

    const bool restoreProgram = visibilityOnly;
    if (restoreProgram) {
        GpuStageTimer query(profile, GpuStage::programQuery);
        prevProgram = ComputeBackend::currentProgram();
    }
    stage.next(GpuStage::comboUpload);
    uploadComboInputs(!restoreProgram);
    stage.next(GpuStage::inputUploads, false);
    if (hasArea_) uploadAreaSteps(buffers.area, areaSteps_, frame);
    if (hasEnter_) {
        if (enterPreparedFrame_ != frame) {
            prepareEnter(em);
            enterPreparedFrame_ = frame;
        }
        buffers.enter.update(std::as_bytes(std::span(enterBuffer_)), frame);
    }
    stage.next(GpuStage::compute);
    updateDenseColors(buffers.color, !restoreProgram);
    if (replayTransforms_) dispatchTransformReplay(!restoreProgram);
    dispatchHeldFramePatches(!restoreProgram);

    ComputeBackend::useProgram(computeProgram_, !restoreProgram);
    ComputeBackend::bindStorageBuffer(0, spriteSsbo_);
    ComputeBackend::bindStorageBuffer(1, buffers.vertices);
    ComputeBackend::bindStorageBuffer(2, buffers.commands);
    ComputeBackend::bindStorageBuffer(3, buffers.color.handle);
    ComputeBackend::bindStorageBuffer(4, groupSsbo_);
    ComputeBackend::bindStorageBuffer(5, buffers.blend.handle);
    if (hasArea_) ComputeBackend::bindStorageBuffer(kAreaBinding, buffers.area.handle);
    if (hasEnter_) ComputeBackend::bindStorageBuffer(kEnterBinding, buffers.enter.handle);
    if (randomEnterRootsSsbo_)
        ComputeBackend::bindStorageBuffer(kRandomEnterRootsBinding, randomEnterRootsSsbo_);
    if (spriteTreeSsbo_) ComputeBackend::bindStorageBuffer(kSpriteTreeBinding, spriteTreeSsbo_);
    if (syncedFramesSsbo_) ComputeBackend::bindStorageBuffer(kSyncedFrameBinding, syncedFramesSsbo_);
    if (animationStateSsbo_) ComputeBackend::bindStorageBuffer(kAnimationStateBinding, animationStateSsbo_);
    if (hasScreenSprites_) {
        const auto size = CCDirector::get()->getWinSize();
        ComputeBackend::setFloat2(uScreenSizeLoc_, size.width, size.height);
    }
    if (arrivalSsbo_) {
        ComputeBackend::bindStorageBuffer(7, arrivalSsbo_);
        ComputeBackend::setUInt(uArrivalPass_, ++arrivalPass_);
    }
    ComputeBackend::setFloat4(uViewRectLoc_, viewMinX, viewMinY, viewMaxX, viewMaxY);
    if (cullDeco_ && !visibilityOnly) {
        if (mvp[3] == 0.0f && mvp[7] == 0.0f && mvp[15] > 0.0f) {

            const auto viewport = CCDirector::get()->getOpenGLView()->getViewPortRect().size;
            const float w = 1.0f / mvp[15];
            ComputeBackend::setFloat3(uPotatoClipXLoc_, mvp[0] * w, mvp[4] * w, mvp[12] * w);
            ComputeBackend::setFloat3(uPotatoClipYLoc_, mvp[1] * w, mvp[5] * w, mvp[13] * w);
            ComputeBackend::setFloat2(uPotatoHalfViewportLoc_, viewport.width * 0.5f, viewport.height * 0.5f);
        } else {
            ComputeBackend::setFloat2(uPotatoHalfViewportLoc_, 0.0f, 0.0f);
        }
    }
    if (uAudioPulseLoc_ >= 0) ComputeBackend::setFloat2(uAudioPulseLoc_, audioPulse_.value_or(0.0f), audioPulse_.has_value());
    if (uRotationStepLoc_ >= 0) {
        const auto step = std::exchange(rotationStep_, std::nullopt);
        ComputeBackend::setFloat2(uRotationStepLoc_, step.value_or(0.0f), step.has_value());
    }
    if (uExtrapSubTickSecLoc_ >= 0) {
        ComputeBackend::setFloat(uExtrapSubTickSecLoc_,
                    (!visibilityOnly && featherExtrapActive_) ? static_cast<float>(featherExtrapSubTickSec_) : 0.0f);
    }
    if (uSyncedClockLoc_ >= 0) {
        const auto clock = std::exchange(syncedClock_, std::nullopt);
        ComputeBackend::setFloat2(uSyncedClockLoc_, clock.value_or(0.0f), clock.has_value());
        ComputeBackend::setUInt(uSyncedVisitLoc_, syncedVisit_);
    }
    if (uScreenFlipLoc_ >= 0) {
        const auto& gameState = layer_->m_gameState;
        const float flip = gameState.m_levelFlipProgress;

        if (flip != 0.0f && flip != 1.0f) {
            const float progress = layer_->m_cameraFlip == -1.0f ? 1.0f - flip : flip;
            const float flipZoom = visSnapshot_.valid ? visSnapshot_.cameraZoom : gameState.m_cameraZoom;
            const float flipCamX = visSnapshot_.valid ? visSnapshot_.cameraPosition.x : gameState.m_cameraPosition.x;
            const float width = CCDirector::get()->getWinSize().width / flipZoom;
            const bool normalSide = layer_->m_cameraFlip == 1.0f;
            const float action = progress >= 0.5f ? 1.0f :
                gameState.m_inSecondHalfOfFlipAnimation ? (normalSide ? 3.0f : 4.0f) : 0.0f;
            ComputeBackend::setFloat4(uScreenFlipLoc_, progress, flipCamX, width, action);
        } else {
            ComputeBackend::setFloat4(uScreenFlipLoc_, 0.0f, 0.0f, 0.0f, mirrorReset_ ? 2.0f : 0.0f);
        }
    }
    const auto visSections = visSnapshot_.valid ? visSnapshot_.sections
        : std::array<GLint, 4>{layer_->m_leftSectionIndex, layer_->m_bottomSectionIndex,
                               layer_->m_rightSectionIndex, layer_->m_topSectionIndex};
    ComputeBackend::setInt4(uSectionsLoc_, visSections[0], visSections[1], visSections[2], visSections[3]);
    ComputeBackend::setInt4(uPreviousSectionsLoc_, previousSections_.data());
    ComputeBackend::setFloat2(uSectionFactorLoc_, layer_->m_sectionXFactor, layer_->m_sectionYFactor);
    const auto camera = visSnapshot_.valid ? visSnapshot_.cameraLastPosition
        : layer_->m_gameState.m_cameraLastPosition;
    const float camWidth = visSnapshot_.valid ? visSnapshot_.cameraWidth : layer_->m_cameraWidth;
    const float camHeight = visSnapshot_.valid ? visSnapshot_.cameraHeight : layer_->m_cameraHeight;
    const float halfCamWidth = visSnapshot_.valid ? visSnapshot_.halfCameraWidth : layer_->m_halfCameraWidth;
    const float camWidthOffset = visSnapshot_.valid ? visSnapshot_.cameraWidthOffset : layer_->m_cameraWidthOffset;
    const float camHeightOffset = visSnapshot_.valid ? visSnapshot_.cameraHeightOffset : layer_->m_cameraHeightOffset;
    const float camZoom = visSnapshot_.valid ? visSnapshot_.cameraZoom : layer_->m_gameState.m_cameraZoom;
    const float camAngle = visSnapshot_.valid ? visSnapshot_.cameraAngle : layer_->m_gameState.m_cameraAngle;
    CCPoint stockOrigin = camera;
    CCSize stockSize{camWidth, camHeight};
    if (camAngle != 0.0f && camWidthOffset != 0.0f) {

        const float widthOffset = camWidthOffset / camZoom;
        const float heightOffset = camHeightOffset / camZoom;
        stockOrigin.x -= widthOffset * 0.5f;
        stockOrigin.y -= heightOffset * 0.5f;
        stockSize.width += widthOffset;
        stockSize.height += heightOffset;
    }
    ComputeBackend::setFloat4(uStockViewLoc_, stockOrigin.x, stockOrigin.y,
                stockOrigin.x + stockSize.width, stockOrigin.y + stockSize.height);
    if (uEnterCameraLoc_ >= 0) {
        ComputeBackend::setFloat4(uEnterCameraLoc_, camera.x, camera.x + camWidth,
                    camera.x + halfCamWidth, enterRight_);
    }
    if (uClassicEnterMidYLoc_ >= 0) {
        ComputeBackend::setFloat(uClassicEnterMidYLoc_, CCDirector::get()->getWinSize().height * 0.5f + camera.y);
    }
    if (em && uGlowBackgroundLoc_ >= 0) {
        const auto* background = findColorSprite(*em, 1000);
        const auto* lightBackground = findColorSprite(*em, 1007);
        const auto bg = background ? background->m_copyColor : ccc3(255, 255, 255);
        const ccHSVValue glowHsv{0.0f, -0.2f, 0.2f, true, true};
        ComputeBackend::setUInt(uGlowBackgroundLoc_, packColor(GameToolbox::transformColor(bg, glowHsv)));
        ComputeBackend::setUInt(uGlowLightBackgroundLoc_, packColor(lightBackground ? lightBackground->m_copyColor : ccc3(255, 255, 255)));
    }
    ComputeBackend::bindStorageBuffer(6,
                              visibilityOnly ? promotedChunkSsbo_ : buffers.orderedChunks.handle);
    const bool hadVisibility = std::exchange(visibilityPending_, false) || visibilityOnly;
    if (uVisibilityOnlyLoc_ >= 0) ComputeBackend::setInt(uVisibilityOnlyLoc_, visibilityOnly ? 1 : (hadVisibility ? 2 : 0));
    if (uAreaFadeStateLoc_ >= 0) {
        ComputeBackend::setUInt2(uAreaFadeStateLoc_, areaFadeStateBase_, layer_->m_gameState.m_commandIndex);
    }
    const bool occlusionTable = !visibilityOnly && overdrawPass_.frameActive();
    if (uOcclusionTableLoc_ >= 0) {
        ComputeBackend::setUInt(uOcclusionTableLoc_, occlusionTable ? static_cast<uint32_t>(orderedChunks_.size()) : UINT32_MAX);
        overdrawPass_.bindCompute(uBlockerCapacityLoc_, uBlockerRectBaseLoc_, uBlockerMarginsLoc_, occlusionTable);
    }
    if (uTightQuadOffsetLoc_ >= 0) {
        overdrawPass_.bindTightHulls(uTightQuadOffsetLoc_, uQuadOffsetBaseLoc_);
    }
    ComputeBackend::setUInt(uStockOffsetLoc_, totalPromotedQuads_ * 4u);
    const auto limit = ComputeBackend::capabilities().maxWorkGroupCountX;
    const auto maxDispatch = limit > 0 ? static_cast<uint32_t>(limit) : 65535u;

    const auto chunks = static_cast<uint32_t>(visibilityOnly ? promotedChunks_.size() : orderedChunks_.size());
    GpuElapsedScope elapsed(profileGpuElapsed_ ? &elapsedQueries_ : nullptr, frame, GpuElapsedQueries::Stage::compute);
    for (uint32_t first = 0; first < chunks;) {
        const auto count = std::min(maxDispatch, chunks - first);
        ComputeBackend::setUInt(uChunkOffsetLoc_, first);
        ComputeBackend::dispatchCompute(count, 1, 1);
        first += count;
    }

    lastChunkSections_ = visSnapshot_.valid ? visSnapshot_.sections : playLayerSections(*layer_);
    chunkSectionsValid_ = !visibilityOnly &&
        staticSectionFactors_ == std::array{layer_->m_sectionXFactor, layer_->m_sectionYFactor};
    const bool stitch = !visibilityOnly && (!stitchRanges_.empty() || !detailRanges_.empty());
    if (stitch) {
        elapsed.next(frame, GpuElapsedQueries::Stage::stitch);
        stitchDrawCommands(buffers, frame, elapsed);
        elapsed.next(frame, GpuElapsedQueries::Stage::compute);
    }

    BarrierKind barriers = stitch && !occlusionTable ? BarrierKind::None : BarrierKind::Storage;
    if (!visibilityOnly) barriers |= BarrierKind::VertexFetch | BarrierKind::Command;
    if (stitch) barriers |= BarrierKind::IndexFetch;

    if (occlusionTable) barriers |= BarrierKind::Transfer;
    ComputeBackend::barrier(barriers);
    overdrawPass_.afterDispatch(occlusionTable);
    elapsed.stop();
    if (restoreProgram) ComputeBackend::useProgram(prevProgram, false);

    for (uint32_t slot = 0; slot < 7; ++slot) ComputeBackend::bindStorageBuffer(slot, {});
    if (arrivalSsbo_) ComputeBackend::bindStorageBuffer(7, {});
    if (hasArea_) ComputeBackend::bindStorageBuffer(kAreaBinding, {});
    if (hasEnter_) ComputeBackend::bindStorageBuffer(kEnterBinding, {});
    if (randomEnterRootsSsbo_)
        ComputeBackend::bindStorageBuffer(kRandomEnterRootsBinding, {});
    if (spriteTreeSsbo_) ComputeBackend::bindStorageBuffer(kSpriteTreeBinding, {});
    if (syncedFramesSsbo_) ComputeBackend::bindStorageBuffer(kSyncedFrameBinding, {});
    if (animationStateSsbo_) ComputeBackend::bindStorageBuffer(kAnimationStateBinding, {});
    overdrawPass_.unbindCompute();
    if (!visibilityOnly) {
        if (overdrawPass_.enabled() && !occlusionTable) overdrawPass_.recordInactiveDispatch();
        recordReplayCache(selectedOnly, mvp, hasMvp, cachedViewport, cachedWinSize);
    }
}

bool GpuStaticRenderer::tryReuseCachedFrame(unsigned int frame, bool& overdrawBegun, float* outMvp, bool& outHasMvp) {
    auto* profile = stageProfile();
    auto miss = [&](size_t reason) {
        if (profile) ++profile->replayCacheMisses[reason];
        return false;
    };
    if (!replayCache_.valid || replayCache_.groups.size() != nodeGroups_.size()) return miss(0);
    if (resetPending_ || initializeGroupBuffer_ || !pendingTransformCombos_.empty() ||
        !heldFramePatches_.empty() || !boundsPatches_.empty() ||
        changedAreaDispatches_ != 0 || areaMoveBoundsDirty_) {
        return miss(1);
    }
    if (uRotationStepLoc_ >= 0 && rotationStep_.has_value()) return miss(1);
    if (uSyncedClockLoc_ >= 0 && syncedClock_.has_value()) return miss(1);
    if (uAudioPulseLoc_ >= 0 && audioPulse_ != replayCache_.audioPulse) return miss(2);

    const auto& gs = layer_->m_gameState;
    if (externalExtrapolation_) return miss(2);
    const double curExtrapAlpha = featherExtrapActive_ ? featherExtrapAlpha_ : 0.0;
    if (curExtrapAlpha != replayCache_.extrapAlpha &&
        (replayCache_.extrapAlpha != 0.0 || !extrapComboVels_.empty() || !extrapColorDeltas_.empty() ||
         !extrapOpacityDeltas_.empty() || hasRotatingDecorations_)) {
        return miss(2);
    }
    if (gs.m_levelTime != replayCache_.levelTime || gs.m_currentProgress != replayCache_.progress) return miss(2);
    const std::array<float, 6> curCam{
        gs.m_cameraPosition.x, gs.m_cameraPosition.y,
        gs.m_cameraLastPosition.x, gs.m_cameraLastPosition.y,
        gs.m_cameraZoom, gs.m_cameraAngle,
    };
    const std::array<float, 2> curP1{
        layer_->m_player1 ? layer_->m_player1->m_position.x : 0.0f,
        layer_->m_player1 ? layer_->m_player1->m_position.y : 0.0f,
    };
    const std::array<float, 4> curDims{
        layer_->m_cameraWidth, layer_->m_cameraHeight,
        layer_->m_cameraWidthOffset, layer_->m_cameraHeightOffset,
    };
    const auto curSections = visSnapshot_.valid ? visSnapshot_.sections : playLayerSections(*layer_);
    const std::array<float, 2> curFactors{layer_->m_sectionXFactor, layer_->m_sectionYFactor};
    if (curCam != replayCache_.camera || curP1 != replayCache_.player1 || curDims != replayCache_.cameraDims ||
        curSections != replayCache_.sections || curFactors != replayCache_.sectionFactors) {
        return miss(2);
    }
    if (uScreenFlipLoc_ >= 0 && (gs.m_levelFlipProgress != replayCache_.flipProgress || mirrorReset_)) {
        return miss(2);
    }
    std::array<float, 2> curViewport{};
    if (overdrawPass_.enabled() || cullDeco_) {
        const auto vp = CCDirector::get()->getOpenGLView()->getViewPortRect().size;
        curViewport = {vp.width, vp.height};
        if (curViewport != replayCache_.viewport) return miss(2);
    }
    if (hasScreenSprites_ || uClassicEnterMidYLoc_ >= 0) {
        const auto ws = CCDirector::get()->getWinSize();
        if (std::array{ws.width, ws.height} != replayCache_.winSize) return miss(2);
    }
    if (!shaderLevel_ || cullDeco_) {
        kmMat4 proj{}, mv{};
        kmGLGetMatrix(KM_GL_PROJECTION, &proj);
        kmGLGetMatrix(KM_GL_MODELVIEW, &mv);
        mulMat4(proj.mat, mv.mat, outMvp);
        outHasMvp = true;
        if (!replayCache_.hasMvp || std::memcmp(outMvp, replayCache_.mvp.data(), 16 * sizeof(float)) != 0) {
            return miss(2);
        }
    }
    if (auto* em = layer_->m_effectManager; em && uGlowBackgroundLoc_ >= 0) {
        const auto* background = findColorSprite(*em, 1000);
        const auto* lightBackground = findColorSprite(*em, 1007);
        const uint32_t bg = packColor(background ? background->m_copyColor : ccc3(255, 255, 255));
        const uint32_t lbg = packColor(lightBackground ? lightBackground->m_copyColor : ccc3(255, 255, 255));
        if (!replayCache_.hasGlowBg || bg != replayCache_.glowBgPacked || lbg != replayCache_.glowLbgPacked) {
            return miss(2);
        }
    }
    for (const auto& combo : activationCombos_) {
        const bool enabled = comboEnabled(combo.representative, combo.linkedVisibility);
        if (enabled != combo.enabled) return miss(3);
    }

    const auto& affineCombos = replayCache_.selectedOnly ? selectedAffineCombos_ : allAffineCombos_;
    for (const uint32_t i : affineCombos) {
        const auto& repRoute = comboRepRoutes_[i];
        auto* rep = repRoute.rep;
        const bool active = repRoute.sampleActivation && replayTransforms_ ? repRoute.nativeActive : rep->m_isActivated;
        if (active != repRoute.affineActive) return miss(3);
        if (active) {
            const auto& dst = comboGpu_[i];
            if (repRoute.sampleActivation) {
                const auto color = rep->m_sQuad.bl.colors;
                const std::array rgba{float(color.r), float(color.g), float(color.b), float(color.a)};
                if (!std::ranges::equal(rgba, dst.rotMat)) return miss(3);
            }
            if (!repRoute.sampleActivation && rep->getBatchNode() && (rep->m_bDirty || rep->m_bRecursiveDirty)) {
                return miss(3);
            }
            const auto affine = committedBatchTransform(*rep);
            const std::array axes{affine.a, affine.b, affine.c, affine.d};
            const std::array offset{affine.tx, affine.ty};
            if (!std::ranges::equal(axes, dst.posMat) || !std::ranges::equal(offset, dst.posOffset)) {
                return miss(3);
            }
        }
    }

    auto& buffers = frameBuffers_[frameBufferIndex_];
    constexpr unsigned minTrackedQuads = 64;

    {
        GpuStageTimer detail(profile, GpuStage::atlasTransforms);
        for (size_t gi = 0; gi < nodeGroups_.size(); ++gi) {
        const auto& layout = replayCache_.groups[gi];
        const auto& group = nodeGroups_[gi];
        auto* node = group.targetBatch;
        auto* atlas = node->getTextureAtlas();
        const auto* roots = node->m_pChildren ? node->m_pChildren->data : nullptr;
        if (layout.nativeOnly) {
            if (group.nativeAtlasOnOverflow && atlas && atlas->getTotalQuads() > kIndexedQuadLimit) continue;
            if ((shaderLevel_ || potatoMode_) && !layout.hasReplay && atlas && atlas->getTotalQuads() &&
                atlas->getTexture() && node->getShaderProgram() && roots &&
                !group.atlasQuads && !group.pendingNativeAtlas) {
                continue;
            }
            return miss(4);
        }
        if (node->m_bReorderChildDirty) node->sortAllChildren();
        if (layout.emptyAtlas) {
            if (!atlas || (!atlas->getTotalQuads() && (!roots || !roots->num))) continue;
            return miss(4);
        }
        if (!atlas) return miss(4);
        const unsigned totalQuads = atlas->getTotalQuads();
        const auto* descendants = node->getDescendants();
        const auto* data = descendants ? descendants->data : nullptr;
        const unsigned walkEnd = data ? std::min(totalQuads, data->num) : 0;
        if (totalQuads != layout.totalQuads || walkEnd != layout.walkEnd) return miss(4);
        if (!layout.contiguousStock) {
            if (walkEnd > 0) {
                if (!data || std::memcmp(data->arr, replayCache_.nonFlatDescendants.data() + layout.firstDesc,
                                         walkEnd * sizeof(void*)) != 0) {
                    return miss(5);
                }
            }
            for (uint32_t r = 0; r < layout.rootCount; ++r) {
                const auto& check = replayCache_.nonFlatRoots[layout.firstRoot + r];
                if (atlasOrderKey(check.root->m_nZOrder, check.root->m_uOrderOfArrival) != check.orderKey) {
                    return miss(5);
                }
            }
            if (roots) {
                const unsigned count = batchTransformCount(*node, *roots);
                constexpr unsigned lookahead = 8;
                for (unsigned i = 0; i < count; ++i) {
                    if (i + lookahead < count) {
                        const auto* next = static_cast<const CCSprite*>(roots->arr[i + lookahead]);
                        prefetchRead(&next->m_uID);
                        prefetchRead(&next->m_bDirty);
                        prefetchRead(&next->m_pChildren);
                    }
                    auto* sprite = static_cast<CCSprite*>(roots->arr[i]);
                    const bool dirty = sprite->m_bDirty || sprite->m_bRecursiveDirty;
                    if (dirty && isPromotedRoot(sprite)) continue;
                    if (dirty) {
                        sprite->updateTransform();
                    } else if (auto* kids = sprite->m_pChildren; kids && kids->data && kids->data->num &&
                               !isPromotedRoot(sprite)) {
                        for (auto* kid : CCArrayExt<CCSprite*>(kids)) updateDirtyAtlasSprite(kid);
                    }
                }
            }
            continue;
        }
        if (layout.flatAtlas) {
            const bool flatAtlas = walkEnd && roots && walkEnd == totalQuads && walkEnd == data->num &&
                walkEnd == roots->num && std::memcmp(data->arr, roots->arr, walkEnd * sizeof(*data->arr)) == 0;
            if (!flatAtlas) return miss(5);
            if (layout.hasReplay && group.flatStockOrder.size() != walkEnd) return miss(5);
            constexpr unsigned lookahead = 8;
            for (unsigned i = 0; i < walkEnd; ++i) {
                if (i + lookahead < walkEnd) {
                    const auto* next = static_cast<const CCSprite*>(data->arr[i + lookahead]);
                    prefetchRead(&next->m_bDirty);
                    prefetchRead(&next->m_pChildren);
                    if (layout.hasReplay) prefetchRead(&next->m_nZOrder);
                }
                auto* sprite = static_cast<CCSprite*>(data->arr[i]);
                updateDirtyAtlasSprite(sprite);
                if (layout.hasReplay &&
                    group.flatStockOrder[i] != atlasOrderKey(sprite->m_nZOrder, sprite->m_uOrderOfArrival)) {
                    return miss(5);
                }
            }
        } else if (roots) {

            if (batchRootSlots(*node, *roots) != roots->num) return miss(5);
            constexpr unsigned lookahead = 8;
            for (unsigned i = 0; i < roots->num; ++i) {
                if (i + lookahead < roots->num) {
                    const auto* next = static_cast<const CCSprite*>(roots->arr[i + lookahead]);
                    prefetchRead(&next->m_uID);
                    prefetchRead(&next->m_bDirty);
                    prefetchRead(&next->m_pChildren);
                }
                auto* sprite = static_cast<CCSprite*>(roots->arr[i]);
                if (isPromotedRoot(sprite)) return miss(5);
                updateDirtyAtlasSprite(sprite);
            }
        }
        }
    }

    if (overdrawPass_.enabled()) {
        overdrawPass_.beginFrame(nodeGroups_, curViewport[0], curViewport[1], outHasMvp ? outMvp : nullptr, false);
        overdrawBegun = true;
        if (!overdrawPass_.canReuseBlockers()) return miss(6);
    }

    dirtyStockQuads_.clear();
    auto& uploadedQuads = buffers.uploadedQuads;
    auto stageDirtyQuads = [&](uint32_t start, uint32_t count, const ccV3F_C4B_T2F_Quad* source) {
        constexpr uint32_t maxGap = 16;
        std::memcpy(uploadedQuads.data() + start, source, count * sizeof(*source));
        if (!dirtyStockQuads_.empty()) {
            auto& previous = dirtyStockQuads_.back();
            if (start - (previous.start + previous.count) <= maxGap) {
                previous.count = start + count - previous.start;
                return;
            }
        }
        dirtyStockQuads_.push_back({start, count});
    };
    auto diffStockSpan = [&](uint32_t dstStart, uint32_t count, const ccV3F_C4B_T2F_Quad* src) {
        constexpr uint32_t compareBlock = 128;
        constexpr uint32_t compareTile = 16;
        const uint32_t end = dstStart + count;
        if (end > uploadedQuads.size()) uploadedQuads.resize(end);
        for (uint32_t first = dstStart; first < end;) {
            const auto length = std::min(compareBlock, end - first);
            const auto* block = src + (first - dstStart);
            if (std::memcmp(uploadedQuads.data() + first, block, length * sizeof(*src)) != 0) {
                if (length <= compareTile) {
                    stageDirtyQuads(first, length, block);
                } else {
                    for (uint32_t offset = 0; offset < length; offset += compareTile) {
                        const auto size = std::min(compareTile, length - offset);
                        if (std::memcmp(uploadedQuads.data() + first + offset, block + offset,
                                        size * sizeof(*src)) != 0) {
                            stageDirtyQuads(first + offset, size, block + offset);
                        }
                    }
                }
            }
            first += length;
        }
    };

    for (size_t gi = 0; gi < nodeGroups_.size(); ++gi) {
        const auto& layout = replayCache_.groups[gi];
        if (layout.nativeOnly || layout.emptyAtlas || !layout.stockCount) continue;
        auto& group = nodeGroups_[gi];
        auto* atlas = group.targetBatch->getTextureAtlas();
        const auto* quads = atlas->m_pQuads;
        const unsigned totalQuads = layout.totalQuads;
        if (group.pendingNativeAtlas && group.pendingNativeAtlas.data() != atlas) restoreNativeAtlas(group);
        const bool trackAtlas = totalQuads >= minTrackedQuads &&
            atlas->retainCount() == (group.pendingNativeAtlas ? 2u : 1u);
        if (!trackAtlas && group.pendingNativeAtlas) restoreNativeAtlas(group);
        if (!trackAtlas || atlas->isDirty() || group.atlasQuads != quads || group.atlasQuadCount != totalQuads) {
            ++group.atlasRevision;
            group.atlasQuads = quads;
            group.atlasQuadCount = totalQuads;
        }
        if (trackAtlas && atlas->isDirty()) {
            if (!group.pendingNativeAtlas) group.pendingNativeAtlas = atlas;
            atlas->setDirty(false);
        }
        auto& cached = buffers.atlasUploads[gi];
        const bool unchangedAtlas = cached.complete && cached.revision == group.atlasRevision &&
            cached.firstQuad == layout.stockStart;
        if (layout.contiguousStock) {
            if (!unchangedAtlas) {
                GpuStageTimer compare(profile, GpuStage::quadCompare);
                diffStockSpan(layout.stockStart, layout.stockCount, quads);
                cached = {group.atlasRevision, layout.stockStart, true};
            }
        } else {
            GpuStageTimer compare(profile, GpuStage::quadCompare);
            for (uint32_t si = 0; si < layout.spanCount; ++si) {
                const auto& span = replayCache_.stockSpans[layout.firstSpan + si];
                if (!unchangedAtlas || span.dstStart - layout.stockStart != span.srcStart) {
                    diffStockSpan(span.dstStart, span.count, quads + span.srcStart);
                }
            }
            cached = {group.atlasRevision, layout.stockStart, layout.stockCount == totalQuads};
        }
    }

    if (!dirtyStockQuads_.empty()) {
        GpuStageTimer upload(profile, GpuStage::chunkUploads);
        constexpr auto stride = sizeof(ccV3F_C4B_T2F_Quad);
        ComputeBackend::bindUpload(buffers.vertices);
        for (const auto dirty : dirtyStockQuads_) {
            ComputeBackend::uploadSubData((totalPromotedQuads_ + dirty.start) * stride, dirty.count * stride,
                            uploadedQuads.data() + dirty.start);
        }
        ComputeBackend::bindUpload({});
    }

    if (overdrawPass_.enabled()) overdrawPass_.reuseBlockers(nodeGroups_);
    frameBufferFrame_ = frame;
    if (profile) ++profile->replayCacheHits;
    return true;
}

void GpuStaticRenderer::recordReplayCache(bool selectedOnly, const float* mvp, bool hasMvp,
                                          const std::array<float, 2>& viewport, const std::array<float, 2>& winSize) {
    const auto& gs = layer_->m_gameState;
    replayCache_.valid = true;
    replayCache_.selectedOnly = selectedOnly;
    replayCache_.hasMvp = hasMvp;
    if (hasMvp) std::memcpy(replayCache_.mvp.data(), mvp, 16 * sizeof(float));
    replayCache_.levelTime = gs.m_levelTime;
    replayCache_.progress = gs.m_currentProgress;
    replayCache_.camera = {
        gs.m_cameraPosition.x, gs.m_cameraPosition.y,
        gs.m_cameraLastPosition.x, gs.m_cameraLastPosition.y,
        gs.m_cameraZoom, gs.m_cameraAngle,
    };
    replayCache_.player1 = {
        layer_->m_player1 ? layer_->m_player1->m_position.x : 0.0f,
        layer_->m_player1 ? layer_->m_player1->m_position.y : 0.0f,
    };
    replayCache_.cameraDims = {
        layer_->m_cameraWidth, layer_->m_cameraHeight,
        layer_->m_cameraWidthOffset, layer_->m_cameraHeightOffset,
    };
    replayCache_.sections = visSnapshot_.valid ? visSnapshot_.sections : playLayerSections(*layer_);
    replayCache_.sectionFactors = {layer_->m_sectionXFactor, layer_->m_sectionYFactor};
    replayCache_.viewport = viewport;
    replayCache_.winSize = winSize;
    replayCache_.flipProgress = gs.m_levelFlipProgress;
    replayCache_.extrapAlpha = featherExtrapActive_ ? featherExtrapAlpha_ : 0.0;
    replayCache_.audioPulse = audioPulse_;
    if (auto* em = layer_->m_effectManager; em && uGlowBackgroundLoc_ >= 0) {
        const auto* background = findColorSprite(*em, 1000);
        const auto* lightBackground = findColorSprite(*em, 1007);
        replayCache_.glowBgPacked = packColor(background ? background->m_copyColor : ccc3(255, 255, 255));
        replayCache_.glowLbgPacked = packColor(lightBackground ? lightBackground->m_copyColor : ccc3(255, 255, 255));
        replayCache_.hasGlowBg = true;
    } else {
        replayCache_.hasGlowBg = false;
    }
}

namespace {

template<class Dispatch>
void withReplayBindings(size_t bindingCount, Dispatch dispatch) {
    constexpr std::array<uint32_t, 8> bindings{0, 1, 2, 3, 4, kAreaBinding, 5, 6};
    std::array<ComputeBuffer, bindings.size()> previous{};
    for (size_t i = 0; i < bindingCount; ++i) previous[i] = ComputeBackend::boundStorageBuffer(bindings[i]);
    dispatch();
    for (size_t i = 0; i < bindingCount; ++i)
        ComputeBackend::bindStorageBuffer(bindings[i], previous[i]);

    ComputeBackend::bindUpload({});
}

}

void GpuStaticRenderer::dispatchReset(ReplayAction action, ComputeBuffer snapshot) {
    if (!totalSprites_) return;
    const bool exact = replayTransforms_;
    if (!exact && variancePatches_.empty()) return;
    GpuStageTimer submit(stageProfile(), GpuStage::resetSubmit);
    withReplayBindings(exact ? (arrivalSsbo_ ? 8 : clockCount_ ? 7 : 5) : 2, [&] {
        ComputeBackend::barrier(BarrierKind::Storage);
        if (!variancePatches_.empty()) {
            dispatchSpritePatches(variancePatches_, true);
            variancePatches_.clear();
        }
        if (!exact) return;
        ComputeBackend::useProgram(resetProgram_);
        ComputeBackend::bindStorageBuffer(0, spriteSsbo_);
        ComputeBackend::bindStorageBuffer(1, resetSeedSsbo_);
        ComputeBackend::bindStorageBuffer(2, scaleOffsetSsbo_);
        ComputeBackend::bindStorageBuffer(3, snapshot);
        ComputeBackend::bindStorageBuffer(4, animationStateSsbo_);
        if (clockCount_) ComputeBackend::bindStorageBuffer(5, resetClockSsbo_);
        ComputeBackend::setUInt(uResetModeLoc_, static_cast<uint32_t>(action));
        ComputeBackend::setUInt(uResetCountLoc_, totalSprites_);
        ComputeBackend::setUInt(uResetClocksLoc_, clockCount_);
        ComputeBackend::setUInt(uResetClockBaseLoc_, checkpointWords_);

        if (arrivalSsbo_) ComputeBackend::bindStorageBuffer(6, arrivalSsbo_);
        ComputeBackend::setUInt2(uResetRangesLoc_, arrivalSlots_, positionProgram_.handle ? areaPositionCount_ : 0u);
        const auto groups = (std::max({totalSprites_, areaPositionCount_, clockCount_, arrivalSlots_}) + 127u) / 128u;
        const auto width = std::min(groups, 65535u);
        ComputeBackend::dispatchCompute(width, (groups + width - 1u) / width, 1);
        ComputeBackend::barrier(BarrierKind::Storage);
    });
}

void GpuStaticRenderer::flushBoundsPatches() {
    replayCache_.valid = false;

    withReplayBindings(2, [&] { dispatchSpritePatches(boundsPatches_, true); });
    boundsPatches_.clear();
}

void GpuStaticRenderer::flushCheckpointTransforms() {
    withReplayBindings(areaJournalModes_ ? 6 : 5, [&] {
        if (!areaJournalSteps_.empty()) refreshAreaTables();
        if (replayTransforms_) {
            sampleReplayAnchors(AnchorVisit::Checkpoint);
            updateSectionBoundsFromJournal();
            if (!pendingTransformCombos_.empty()) replayCache_.valid = false;
            dispatchTransformReplay(true);
        }
        if (!heldFramePatches_.empty()) replayCache_.valid = false;
        dispatchHeldFramePatches(true);
    });
}

void GpuStaticRenderer::dispatchTransformReplay(bool useCocosProgramCache) {
    if (pendingTransformCombos_.empty()) return;
    transformSteps_.clear();
    replayChunks_.clear();
    for (uint32_t i : pendingTransformCombos_) {
        const auto& sprites = replaySpriteRanges_[i];
        if (!sprites.count) continue;
        const auto& commands = pendingTransforms_[i];
        const TransformRange steps{static_cast<uint32_t>(transformSteps_.size()),
                                   static_cast<uint32_t>(commands.size())};
        transformSteps_.insert(transformSteps_.end(), commands.begin(), commands.end());
        for (uint32_t offset = 0; offset < sprites.count; offset += kChunkSize) {
            const auto ordered = comboCpu_[i].orderedLinkedRotate ? 0x80000000u : 0u;
            replayChunks_.push_back({{sprites.start + offset, ordered | std::min(kChunkSize, sprites.count - offset)}, steps});
        }
    }
    if (replayChunks_.empty()) {
        clearTransformJournal();
        return;
    }

    const auto count = static_cast<uint32_t>(replayChunks_.size());
    const auto split = areaPositionCount_ ? static_cast<uint32_t>(std::partition(
        replayChunks_.begin(), replayChunks_.end(), [](const ReplayChunk& chunk) {
            return !(chunk.sprites.start & 0x80000000u);
        }) - replayChunks_.begin()) : count;
    ComputeBackend::bindUpload(transformStepSsbo_);
    ComputeBackend::upload(transformSteps_.size() * sizeof(TransformStep), transformSteps_.data(), BufferUsage::Stream);
    ComputeBackend::bindUpload(replayChunkSsbo_);
    ComputeBackend::upload(replayChunks_.size() * sizeof(ReplayChunk), replayChunks_.data(), BufferUsage::Stream);
    ComputeBackend::bindStorageBuffer(0, spriteSsbo_);
    ComputeBackend::bindStorageBuffer(1, transformStepSsbo_);
    ComputeBackend::bindStorageBuffer(2, replayChunkSsbo_);
    ComputeBackend::bindStorageBuffer(3, replayIndexSsbo_);
    ComputeBackend::bindStorageBuffer(4, scaleOffsetSsbo_);
    const bool hasSteps = !areaJournalSteps_.empty();
    if (hasSteps) {
        auto& journal = frameBuffers_[frameBufferIndex_].areaJournal;
        uploadAreaSteps(journal, areaJournalSteps_, CCDirector::get()->getTotalFrames());
        ComputeBackend::bindStorageBuffer(kAreaBinding, journal.handle);
    }
    clearTransformJournal();

    const auto limit = ComputeBackend::capabilities().maxWorkGroupCountX;
    const auto maxDispatch = limit > 0 ? static_cast<uint32_t>(limit) : 65535u;
    const auto dispatch = [&](const TransformProgram& program, uint32_t first, uint32_t end) {
        ComputeBackend::useProgram(program.handle, useCocosProgramCache);
        if (hasSteps) ComputeBackend::setFloat2(program.sectionFactor, layer_->m_sectionXFactor, layer_->m_sectionYFactor);
        GpuElapsedScope elapsed(profileGpuElapsed_ ? &elapsedQueries_ : nullptr,
                                profileGpuElapsed_ ? CCDirector::get()->getTotalFrames() : 0,
                                GpuElapsedQueries::Stage::compute);
        while (first < end) {
            const uint32_t groups = std::min(maxDispatch, end - first);
            ComputeBackend::setUInt(program.firstChunk, first);
            ComputeBackend::dispatchCompute(groups, 1, 1);
            first += groups;
        }
    };
    if (split) dispatch(transformProgram_, 0, split);
    if (split < count) dispatch(positionProgram_, split, count);
    ComputeBackend::barrier(BarrierKind::Storage);
}

void GpuStaticRenderer::prepareOrderedChunks(FrameBuffers& buffers) {
    auto* profile = stageProfile();
    const auto priorChunks = profile ? profile->promotedChunksDispatched : 0;
    orderedChunks_.clear();
    stitchRanges_.clear();
    detailRanges_.clear();
    auto depth = detailDepths_.begin();
    size_t pending = 0;
    uint32_t stitchedQuadCount = 0;
    dirtyStockQuads_.clear();
    stockQuadCount_ = 0;
    auto& uploadedQuads = buffers.uploadedQuads;
    auto stageDirtyQuads = [&](uint32_t start, uint32_t count, const ccV3F_C4B_T2F_Quad* source) {
        constexpr uint32_t maxGap = 16;
        std::memcpy(uploadedQuads.data() + start, source, count * sizeof(*source));
        if (!dirtyStockQuads_.empty()) {
            auto& previous = dirtyStockQuads_.back();
            if (start - (previous.start + previous.count) <= maxGap) {
                previous.count = start + count - previous.start;
                return;
            }
        }
        dirtyStockQuads_.push_back({start, count});
    };
    const bool cullSections = !sectionTiles_.empty() && chunkSectionsValid_ &&
        staticSectionFactors_ == std::array{layer_->m_sectionXFactor, layer_->m_sectionYFactor};
    auto mergeStock = [](OrderedChunk& previous, const OrderedChunk& chunk) {
        const auto count = chunk.endOrVertexCount & ~kStockChunk;
        const auto previousCount = previous.endOrVertexCount & ~kStockChunk;
        if ((previous.endOrVertexCount & kStockChunk) && previous.first + previousCount / 6 == chunk.first &&
            previousCount + count <= kIndexedQuadLimit * 6u) {
            previous.endOrVertexCount = kStockChunk | (previousCount + count);
            return true;
        }
        return false;
    };
    auto finishGroup = [&](NodeBatchGroup& group) {
        group.orderedChunkCount = static_cast<uint32_t>(orderedChunks_.size()) - group.firstOrderedChunk;
        if (ComputeBackend::supportsDirectDraw() && group.orderedChunkCount == 1) {
            const auto& chunk = orderedChunks_.back();
            if (chunk.endOrVertexCount & kStockChunk) {
                group.directStock = chunk;
                group.orderedChunkCount = 0;
                orderedChunks_.pop_back();
            }
        }

        if (stitchProgram_ && (pending < detailRanges_.size() || group.orderedChunkCount >= (potatoMode_ ? 3u : 8u))) {
            group.firstStitchedCommand = static_cast<uint32_t>(stitchRanges_.size() + pending);
            const auto end = group.firstOrderedChunk + group.orderedChunkCount;
            for (auto first = group.firstOrderedChunk; first < end;) {
                const auto next = pending < detailRanges_.size() ? detailRanges_[pending].firstChunk : end;
                const auto destination = static_cast<uint32_t>(stitchRanges_.size() + pending);
                auto count = std::min(next - first, kStitchChunks);
                if (first == next) {
                    auto& range = detailRanges_[pending++];
                    range.firstQuad = stitchedQuadCount;
                    range.destination = destination;
                    count = range.chunkCount;
                } else {
                    stitchRanges_.push_back({first, count, stitchedQuadCount, destination});
                }
                const auto quadOffsets = overdrawPass_.spriteQuadOffsets();
                for (const auto& chunk : std::span(orderedChunks_).subspan(first, count)) {
                    if (chunk.endOrVertexCount & kStockChunk) {
                        stitchedQuadCount += (chunk.endOrVertexCount & ~kStockChunk) / 6u;
                    } else if (!quadOffsets.empty()) {
                        stitchedQuadCount += quadOffsets[chunk.endOrVertexCount] - quadOffsets[chunk.first & ~kChunkFlagMask];
                    } else {
                        stitchedQuadCount += chunk.endOrVertexCount - (chunk.first & ~kChunkFlagMask);
                    }
                }
                first += count;
            }
            group.stitchedCommandCount = static_cast<uint32_t>(stitchRanges_.size() + pending) - group.firstStitchedCommand;
        }
    };
    auto appendChunks = [&](uint32_t first, uint32_t end, uint32_t flags) {
        if (profile) profile->promotedChunksDispatched += (end - first + kChunkSize - 1) / kChunkSize;
        while (first < end) {
            const auto next = std::min(first + kChunkSize, end);
            orderedChunks_.push_back({first | flags, next});
            first = next;
        }
    };

    auto emitChunks = [&](uint32_t first, uint32_t end, uint32_t flags) {
        while (depth != detailDepths_.end() && depth->first < end) {
            if (depth->end <= first) { ++depth; continue; }
            if (first < depth->first) appendChunks(first, depth->first, flags);
            const auto start = static_cast<uint32_t>(orderedChunks_.size());
            const auto limit = std::min(end, depth->end);
            appendChunks(std::max(first, depth->first), limit, flags | kOrderedDetailChunk);
            const auto count = static_cast<uint32_t>(orderedChunks_.size()) - start;
            if (pending < detailRanges_.size() && detailRanges_.back().destination == depth->first &&
                detailRanges_.back().firstChunk + detailRanges_.back().chunkCount == start) {
                detailRanges_.back().chunkCount += count;
            } else {
                detailRanges_.push_back({start, count, 0, depth->first});
            }
            first = limit;
            if (first == depth->end) ++depth;
            if (first == end) return;
        }
        appendChunks(first, end, flags);
    };
    auto kept = keptSectionRanges_.begin();
    replayCache_.groups.assign(nodeGroups_.size(), {});
    replayCache_.stockSpans.clear();
    replayCache_.nonFlatDescendants.clear();
    replayCache_.nonFlatRoots.clear();
    auto emitPromoted = [&](uint32_t first, uint32_t end, const NodeBatchGroup& group) {
        if (first == end) return;
        if (profile) profile->promotedChunksTotal += (end - first + kChunkSize - 1) / kChunkSize;
        const auto flags = chunkFlagsForGroup(group, shaderLevel_);
        if (!cullSections) {
            emitChunks(first, end, flags);
            return;
        }

        while (kept != keptSectionRanges_.end() && kept->start < end) {
            const auto keptEnd = kept->start + kept->count;
            const auto runStart = std::max(first, kept->start);
            const auto runEnd = std::min(end, keptEnd);
            if (runStart < runEnd) emitChunks(runStart, runEnd, flags);
            if (keptEnd > end) break;
            ++kept;
        }
    };
    for (auto& group : nodeGroups_) {
        auto* node = group.targetBatch;
        auto* atlas = node->getTextureAtlas();
        auto& cached = buffers.atlasUploads[&group - nodeGroups_.data()];
        group.firstOrderedChunk = static_cast<uint32_t>(orderedChunks_.size());
        group.orderedChunkCount = 0;
        group.stitchedCommandCount = 0;
        group.directStock = {};
        group.nativeOnly = false;
        const auto end = group.spriteOffset + group.spriteCount;
        if (cullSections) {
            while (kept != keptSectionRanges_.end() && kept->start + kept->count <= group.spriteOffset) ++kept;
        }
        const bool hasReplay = group.spriteCount &&
            (!cullSections || (kept != keptSectionRanges_.end() && kept->start < end));
        const auto* roots = node->m_pChildren ? node->m_pChildren->data : nullptr;
        if (group.nativeAtlasOnOverflow && atlas && atlas->getTotalQuads() > kIndexedQuadLimit) {

            if (group.atlasQuads || group.pendingNativeAtlas) restoreNativeAtlas(group);
            cached.complete = false;
            group.nativeOnly = true;
            replayCache_.groups[&group - nodeGroups_.data()].nativeOnly = true;
            replayCache_.groups[&group - nodeGroups_.data()].hasReplay = hasReplay;
            continue;
        }
        if ((shaderLevel_ || potatoMode_) && !hasReplay && atlas && atlas->getTotalQuads() &&
            atlas->getTexture() && node->getShaderProgram() && roots &&
            std::none_of(roots->arr, roots->arr + batchRootSlots(*node, *roots), [&](const auto* root) {
                return isPromotedRoot(static_cast<const CCNode*>(root));
            })) {

            if (group.atlasQuads || group.pendingNativeAtlas) restoreNativeAtlas(group);
            cached.complete = false;
            group.nativeOnly = true;
            replayCache_.groups[&group - nodeGroups_.data()].nativeOnly = true;
            replayCache_.groups[&group - nodeGroups_.data()].hasReplay = false;
            if (profile && group.spriteCount) {
                profile->promotedChunksTotal += (group.spriteCount + kChunkSize - 1) / kChunkSize;
            }
            continue;
        }
        if (node->m_bReorderChildDirty) node->sortAllChildren();
        if (!atlas || (!atlas->getTotalQuads() && (!roots || !roots->num))) {
            if (group.atlasQuads || group.pendingNativeAtlas) restoreNativeAtlas(group);
            cached.complete = false;
            replayCache_.groups[&group - nodeGroups_.data()].emptyAtlas = true;
            replayCache_.groups[&group - nodeGroups_.data()].hasReplay = hasReplay;
            emitPromoted(group.spriteOffset, group.spriteOffset + group.spriteCount, group);
            finishGroup(group);
            continue;
        }

        GpuStageTimer detail(profile, GpuStage::atlasTransforms);
        const auto* descendants = node->getDescendants();
        const auto* data = descendants ? descendants->data : nullptr;
        const unsigned totalQuads = atlas->getTotalQuads();
        const unsigned walkEnd = data ? std::min(totalQuads, data->num) : 0;

        const bool flatAtlas = walkEnd && roots && walkEnd == totalQuads && walkEnd == data->num &&
            walkEnd == roots->num && std::memcmp(data->arr, roots->arr, walkEnd * sizeof(*data->arr)) == 0;
        bool flatNative = flatAtlas;
        bool allRootsNative = false;
        bool flatOrderMatched = hasReplay && group.flatStockOrder.size() == walkEnd;
        if (flatAtlas) {
            if (hasReplay && !flatOrderMatched) flatStockOrder_.resize(walkEnd);

            for (unsigned i = 0; i < walkEnd; ++i) {
                constexpr unsigned lookahead = 8;
                if (i + lookahead < walkEnd) {
                    const auto* next = static_cast<const CCSprite*>(data->arr[i + lookahead]);
                    prefetchRead(&next->m_uID);
                    prefetchRead(&next->m_bDirty);
                    if (hasReplay) prefetchRead(&next->m_nZOrder);
                }
                auto* sprite = static_cast<CCSprite*>(data->arr[i]);
                if (isPromotedRoot(sprite)) flatNative = false;
                else updateDirtyAtlasSprite(sprite);
                if (hasReplay) {
                    const auto key = atlasOrderKey(sprite->m_nZOrder, sprite->m_uOrderOfArrival);
                    if (flatOrderMatched) {
                        if (group.flatStockOrder[i] != key) {
                            flatOrderMatched = false;
                            flatStockOrder_.resize(walkEnd);
                            std::copy_n(group.flatStockOrder.data(), i, flatStockOrder_.data());
                            flatStockOrder_[i] = key;
                        }
                    } else {
                        flatStockOrder_[i] = key;
                    }
                }
            }
        } else if (roots) {
            const unsigned count = batchTransformCount(*node, *roots);
            allRootsNative = !hasReplay && count == roots->num;
            constexpr unsigned lookahead = 8;
            for (unsigned i = 0; i < count; ++i) {
                if (i + lookahead < count) {
                    const auto* next = static_cast<const CCSprite*>(roots->arr[i + lookahead]);
                    prefetchRead(&next->m_uID);
                    prefetchRead(&next->m_bDirty);
                    prefetchRead(&next->m_pChildren);
                }
                auto* sprite = static_cast<CCSprite*>(roots->arr[i]);
                const bool dirty = sprite->m_bDirty || sprite->m_bRecursiveDirty;
                if ((dirty || allRootsNative) && isPromotedRoot(sprite)) {
                    allRootsNative = false;
                    continue;
                }
                if (dirty) {
                    sprite->updateTransform();
                } else if (auto* descendants = sprite->m_pChildren; descendants && descendants->data &&
                           descendants->data->num && (allRootsNative || !isPromotedRoot(sprite))) {
                    for (auto* descendant : CCArrayExt<CCSprite*>(descendants)) updateDirtyAtlasSprite(descendant);
                }
            }
        }
        detail.next(GpuStage::atlasMerge);

        const auto* quads = atlas->m_pQuads;
        if (group.pendingNativeAtlas && group.pendingNativeAtlas.data() != atlas) restoreNativeAtlas(group);
        constexpr unsigned minTrackedQuads = 64;
        const bool trackAtlas = totalQuads >= minTrackedQuads &&
            atlas->retainCount() == (group.pendingNativeAtlas ? 2u : 1u);
        if (!trackAtlas && group.pendingNativeAtlas) restoreNativeAtlas(group);
        if (!trackAtlas || atlas->isDirty() || group.atlasQuads != quads || group.atlasQuadCount != totalQuads) {
            ++group.atlasRevision;
            group.atlasQuads = quads;
            group.atlasQuadCount = totalQuads;
        }
        if (trackAtlas && atlas->isDirty()) {
            if (!group.pendingNativeAtlas) group.pendingNativeAtlas = atlas;
            atlas->setDirty(false);
        }

        unsigned drawnStock = 0;
        const auto groupStockStart = stockQuadCount_;
        const bool unchangedAtlas = cached.complete && cached.revision == group.atlasRevision &&
            cached.firstQuad == groupStockStart;
        auto emitStock = [&](unsigned end) {
            while (drawnStock < end) {
                const auto count = std::min(end - drawnStock, kIndexedQuadLimit);
                const OrderedChunk chunk{stockQuadCount_, kStockChunk | (count * 6u)};
                if (orderedChunks_.size() == group.firstOrderedChunk || !mergeStock(orderedChunks_.back(), chunk)) {
                    orderedChunks_.push_back(chunk);
                }
                stockQuadCount_ += count;
                drawnStock += count;
            }
        };
        unsigned stagedStock = 0;
        auto stagedStart = groupStockStart;
        const uint32_t groupFirstSpan = static_cast<uint32_t>(replayCache_.stockSpans.size());
        const uint32_t groupFirstRoot = static_cast<uint32_t>(replayCache_.nonFlatRoots.size());

        auto stageStock = [&] {
            const auto start = stagedStart;
            if (start != stockQuadCount_) {
                replayCache_.stockSpans.push_back({stagedStock, start, stockQuadCount_ - start});
            }
            if (start != stockQuadCount_ && (!unchangedAtlas || start - groupStockStart != stagedStock)) {
                GpuStageTimer compare(profile, GpuStage::quadCompare);
                constexpr uint32_t compareBlock = 128;
                constexpr uint32_t compareTile = 16;
                const auto* source = quads + stagedStock;
                const auto existing = static_cast<uint32_t>(std::min<size_t>(stockQuadCount_, uploadedQuads.size()));
                if (stockQuadCount_ > uploadedQuads.size()) uploadedQuads.resize(stockQuadCount_);
                auto first = start;
                for (; first < existing;) {
                    const auto length = std::min(compareBlock, existing - first);
                    const auto* block = source + (first - start);
                    if (std::memcmp(uploadedQuads.data() + first, block, length * sizeof(*source)) != 0) {
                        if (length <= compareTile) {
                            stageDirtyQuads(first, length, block);
                        } else {
                            for (uint32_t offset = 0; offset < length; offset += compareTile) {
                                const auto size = std::min(compareTile, length - offset);
                                if (std::memcmp(uploadedQuads.data() + first + offset, block + offset,
                                                size * sizeof(*source)) != 0) {
                                    stageDirtyQuads(first + offset, size, block + offset);
                                }
                            }
                        }
                    }
                    first += length;
                }
                if (first < stockQuadCount_) {
                    stageDirtyQuads(first, stockQuadCount_ - first, source + (first - start));
                }
            }
            stagedStart = stockQuadCount_;
            stagedStock = drawnStock;
        };

        unsigned stock = 0;
        unsigned rootEnd = 0;
        int z = 0;
        uint32_t arrival = 0;
        bool promoted = false;
        const CCNode* stockRoot = nullptr;
        auto rootFor = [node](CCNode* root) {
            while (root && root->m_pParent != node) root = root->m_pParent;
            return root;
        };
        auto readStockRoot = [&] {
            if (stock < rootEnd) return;
            constexpr unsigned lookahead = 8;
            if (stock + lookahead < walkEnd) {
                const auto* next = static_cast<const CCNode*>(data->arr[stock + lookahead]);
                prefetchRead(&next->m_pParent);
                prefetchRead(&next->m_uOrderOfArrival);
            }
            auto* sprite = static_cast<CCNode*>(data->arr[stock]);
            stockRoot = flatAtlas ? sprite : rootFor(sprite);
            rootEnd = stock + 1;
            if (!flatAtlas && stockRoot && stockRoot->m_pChildren &&
                stockRoot->m_pChildren->data && stockRoot->m_pChildren->data->num) {

                while (rootEnd < walkEnd && rootFor(static_cast<CCNode*>(data->arr[rootEnd])) == stockRoot) ++rootEnd;
            }
            z = stockRoot ? stockRoot->m_nZOrder : 0;
            arrival = stockRoot ? static_cast<uint32_t>(stockRoot->m_uOrderOfArrival) : 0;
            promoted = isPromotedRoot(stockRoot);
            if (!promoted && stockRoot && hasReplay) {
                replayCache_.nonFlatRoots.push_back({stockRoot, atlasOrderKey(z, arrival)});
            }
        };
        auto consumeStockRoot = [&] {
            if (promoted) {

                emitStock(stock);
                stageStock();
                drawnStock = stagedStock = rootEnd;
            }
            stock = rootEnd;
        };

        auto first = hasReplay ? group.spriteOffset : end;
        if (!hasReplay && profile && group.spriteCount) {
            profile->promotedChunksTotal += (group.spriteCount + kChunkSize - 1) / kChunkSize;
        }
        if (flatNative || allRootsNative) {
            if (first != end) {

                if (!flatOrderMatched) {
                    group.flatStockOrder.swap(flatStockOrder_);
                    group.flatReplaySplits.clear();
                    auto replay = spriteOrder_.begin() + first;
                    const auto replayEnd = spriteOrder_.begin() + end;
                    for (unsigned i = 0; i < walkEnd && replay != replayEnd; ++i) {
                        const auto order = group.flatStockOrder[i];
                        if (*replay > order) continue;
                        auto split = upperAtlasOrder(replay, replayEnd, order);
                        if (potatoMode_ && i + 1 < walkEnd && split != replayEnd &&
                            potatoNativeDecorations_.contains(static_cast<const CCNode*>(data->arr[i]))) {

                            const auto ceiling = std::min(group.flatStockOrder[i + 1], order | UINT32_MAX);
                            constexpr std::ptrdiff_t maxMerged = 64;
                            const auto searchEnd = split + std::min(maxMerged + 1, replayEnd - split);
                            const auto merged = std::upper_bound(split, searchEnd, ceiling);
                            if (merged != split && merged - replay <= maxMerged && (*replay >> 32) == (order >> 32) &&
                                std::all_of(replay, merged, [&, index = replay - spriteOrder_.begin()](uint64_t) mutable {
                                    return cpuSprites_[index++].intrinsicOpacity < 0.0f;
                                })) {
                                split = merged;
                            }
                        }
                        replay = split;
                        group.flatReplaySplits.push_back({i, static_cast<uint32_t>(replay - spriteOrder_.begin())});
                    }
                }
                for (const auto& split : group.flatReplaySplits) {
                    emitStock(split.stockEnd);
                    emitPromoted(first, split.replayEnd, group);
                    first = split.replayEnd;
                }
            }
            stock = walkEnd;
        }
        while (stock < walkEnd) {
            readStockRoot();
            if (!promoted && first < end) {

                const auto order = stockRoot ? atlasOrderKey(z, arrival) : atlasOrderKey(-1, UINT32_MAX);
                if (spriteOrder_[first] <= order) {
                    auto split = lowerAtlasOrder(spriteOrder_.begin() + first, spriteOrder_.begin() + end, order);
                    if (split != spriteOrder_.begin() + end && *split == order) {
                        bool promotedFollows = false;
                        if (keepNativeDecorations_ && stockRoot) {
                            for (unsigned probe = rootEnd; probe < walkEnd; ++probe) {
                                auto* pSprite = static_cast<CCNode*>(data->arr[probe]);
                                auto* pRoot = flatAtlas ? pSprite : rootFor(pSprite);
                                if (!pRoot) continue;
                                const auto pOrder = atlasOrderKey(pRoot->m_nZOrder,
                                                                  static_cast<uint32_t>(pRoot->m_uOrderOfArrival));
                                if (pOrder > order) break;
                                if (pOrder == order && isPromotedRoot(pRoot)) {
                                    promotedFollows = true;
                                    break;
                                }
                            }
                        }
                        if (!promotedFollows) {
                            split = upperAtlasOrder(split, spriteOrder_.begin() + end, order);
                        }
                    }
                    const auto next = static_cast<uint32_t>(split - spriteOrder_.begin());
                    if (next > first) {
                        emitStock(stock);
                        emitPromoted(first, next, group);
                        first = next;
                    }
                }
            }
            consumeStockRoot();
        }
        emitStock(walkEnd);
        emitPromoted(first, end, group);
        emitStock(totalQuads);
        stageStock();
        cached = {group.atlasRevision, groupStockStart, stockQuadCount_ - groupStockStart == totalQuads};
        auto& layout = replayCache_.groups[&group - nodeGroups_.data()];
        layout.totalQuads = totalQuads;
        layout.walkEnd = walkEnd;
        layout.stockStart = groupStockStart;
        layout.stockCount = stockQuadCount_ - groupStockStart;
        layout.hasReplay = hasReplay;
        layout.flatAtlas = flatAtlas;
        layout.contiguousStock = (layout.stockCount == totalQuads) && (flatNative || allRootsNative || !hasReplay);
        if (!layout.contiguousStock) {
            layout.firstSpan = groupFirstSpan;
            layout.spanCount = static_cast<uint32_t>(replayCache_.stockSpans.size()) - groupFirstSpan;
            layout.firstDesc = static_cast<uint32_t>(replayCache_.nonFlatDescendants.size());
            if (walkEnd > 0 && data) {
                replayCache_.nonFlatDescendants.insert(
                    replayCache_.nonFlatDescendants.end(), data->arr, data->arr + walkEnd);
            }
            layout.firstRoot = groupFirstRoot;
            layout.rootCount = static_cast<uint32_t>(replayCache_.nonFlatRoots.size()) - groupFirstRoot;
        } else {
            replayCache_.stockSpans.resize(groupFirstSpan);
            replayCache_.nonFlatRoots.resize(groupFirstRoot);
        }
        finishGroup(group);
    }
    if (profile && profileGpuElapsed_) {
        const auto time = layer_->m_gameState.m_levelTime;
        for (auto& window : elapsedQueries_.windows) {
            if (time < window.start || time >= window.end) continue;
            ++window.draws;
            window.chunks += profile->promotedChunksDispatched - priorChunks;
        }
    }
}

void GpuStaticRenderer::stitchDrawCommands(FrameBuffers& buffers, uint32_t frame, GpuElapsedScope& elapsed) {
    const auto regular = static_cast<uint32_t>(stitchRanges_.size());
    stitchRanges_.insert(stitchRanges_.end(), detailRanges_.begin(), detailRanges_.end());
    buffers.stitchRanges.update(std::as_bytes(std::span(stitchRanges_)), frame);
    ComputeBackend::barrier(BarrierKind::Storage);
    ComputeBackend::useProgram(stitchProgram_);
    ComputeBackend::bindStorageBuffer(0, buffers.commands);
    ComputeBackend::bindStorageBuffer(1, buffers.stitchRanges.handle);
    ComputeBackend::bindStorageBuffer(2, buffers.stitchedCommands);
    ComputeBackend::bindStorageBuffer(3, buffers.stitchedIndices);
    if (regular) ComputeBackend::dispatchCompute(regular, 1, 1);
    if (!detailRanges_.empty()) {
        elapsed.next(frame, GpuElapsedQueries::Stage::arrival);
        ComputeBackend::useProgram(arrivalProgram_);
        const auto end = static_cast<uint32_t>(stitchRanges_.size());
        for (auto first = regular; first < end; first += 65535u) {
            ComputeBackend::setUInt(uArrivalStart_, first);
            ComputeBackend::dispatchCompute(std::min(65535u, end - first), 1, 1);
        }
    }
}

void GpuStaticRenderer::allocateFrameBuffers(FrameBuffers& buffers) {
    auto allocate = [](ComputeBuffer buffer, size_t bytes, BufferUsage usage) {
        ComputeBackend::bindUpload(buffer);
        ComputeBackend::resize(bytes, usage);
    };
    if (!buffers.orderedChunkCapacity || buffers.stockQuadCapacity < stockQuadCapacity_) {
        allocate(buffers.vertices, (totalPromotedQuads_ + stockQuadCapacity_) * sizeof(ccV3F_C4B_T2F_Quad),
                 BufferUsage::Dynamic);
        if (buffers.stitchedIndices) {
            allocate(buffers.stitchedIndices, (totalPromotedQuads_ + stockQuadCapacity_) * 6 * sizeof(uint32_t),
                     BufferUsage::DeviceCopy);
        }
        buffers.stockQuadCapacity = stockQuadCapacity_;
    }
    if (buffers.orderedChunkCapacity < orderedChunkCapacity_) {
        allocate(buffers.commands, orderedChunkCapacity_ * sizeof(DrawElementsIndirectCommand), BufferUsage::DeviceCopy);
        if (buffers.stitchedCommands) {
            allocate(buffers.stitchedCommands, orderedChunkCapacity_ * sizeof(DrawElementsIndirectCommand), BufferUsage::DeviceCopy);
        }
        buffers.orderedChunkCapacity = orderedChunkCapacity_;
    }
}

void GpuStaticRenderer::uploadOrderedChunks(FrameBuffers& buffers, uint32_t frame) {
    if (stockQuadCount_ > stockQuadCapacity_) stockQuadCapacity_ = std::bit_ceil(static_cast<size_t>(stockQuadCount_));
    if (orderedChunks_.size() > orderedChunkCapacity_) orderedChunkCapacity_ = std::bit_ceil(orderedChunks_.size());
    if (buffers.stockQuadCapacity < stockQuadCapacity_) {

        buffers.uploadedQuads.resize(stockQuadCount_);
        dirtyStockQuads_.clear();
        if (stockQuadCount_) dirtyStockQuads_.push_back({0, stockQuadCount_});
    }
    allocateFrameBuffers(buffers);
    if (!dirtyStockQuads_.empty()) {
        constexpr auto stride = sizeof(ccV3F_C4B_T2F_Quad);

        ComputeBackend::bindUpload(buffers.vertices);
        for (const auto dirty : dirtyStockQuads_) {
            ComputeBackend::uploadSubData((totalPromotedQuads_ + dirty.start) * stride, dirty.count * stride,
                            buffers.uploadedQuads.data() + dirty.start);
        }
    }
    if (overdrawPass_.frameActive()) {
        overdrawPass_.appendChunkTable(nodeGroups_, orderedChunks_, chunkUpload_);
        buffers.orderedChunks.update(std::as_bytes(std::span(chunkUpload_)), frame);
    } else {
        buffers.orderedChunks.update(std::as_bytes(std::span(orderedChunks_)), frame);
    }
}

NodeBatchGroup* GpuStaticRenderer::findNodeGroup(CCSpriteBatchNode* batchNode) {
    return const_cast<NodeBatchGroup*>(std::as_const(*this).findNodeGroup(batchNode));
}

const NodeBatchGroup* GpuStaticRenderer::findNodeGroup(CCSpriteBatchNode* batchNode) const {
    if (!active_ || !batchNode) return nullptr;
    const auto it = std::ranges::lower_bound(nodeGroups_, batchNode, std::less<>{}, &NodeBatchGroup::targetBatch);
    return it != nodeGroups_.end() && it->targetBatch == batchNode ? &*it : nullptr;
}

GpuStaticRenderer::EmptyAtlasVisit GpuStaticRenderer::emptyAtlasVisit(CCSpriteBatchNode* batchNode) {
    const auto* group = findNodeGroup(batchNode);
    if (!group) return EmptyAtlasVisit::native;
    const bool computedThisFrame = lastComputedFrame_ == CCDirector::get()->getTotalFrames();
    if (group->spriteCount && (group->hasDraws() || !computedThisFrame)) {
        return EmptyAtlasVisit::replay;
    }
    if (group->spriteCount && computedThisFrame && overdrawPass_.enabled() && batchNode->isVisible() &&
        batchNode->getPositionX() == 0.0f && batchNode->getPositionY() == 0.0f &&
        batchNode->getScaleX() == 1.0f && batchNode->getScaleY() == 1.0f &&
        batchNode->getRotationX() == 0.0f && batchNode->getRotationY() == 0.0f &&
        batchNode->getSkewX() == 0.0f && batchNode->getSkewY() == 0.0f) {
        overdrawPass_.recordSkippedGroupDraw(static_cast<size_t>(group - nodeGroups_.data()));
    }

    return EmptyAtlasVisit::skip;
}

void GpuStaticRenderer::restoreNativeAtlas(NodeBatchGroup& group) {
    if (group.pendingNativeAtlas) {
        group.pendingNativeAtlas->setDirty(true);
        group.pendingNativeAtlas = nullptr;
    }
    group.atlasQuads = nullptr;
    group.atlasQuadCount = 0;
    ++group.atlasRevision;
}

void GpuStaticRenderer::restoreNativeAtlases() {

    for (auto& group : nodeGroups_) restoreNativeAtlas(group);
}

bool GpuStaticRenderer::shouldFlushConsolidatedAdditive(const NodeBatchGroup& group) const {
    auto* batch = group.targetBatch;
    auto* parent = batch ? batch->getParent() : nullptr;
    auto* children = parent ? parent->getChildren() : nullptr;
    auto* data = children ? children->data : nullptr;
    if (!data || !data->arr || data->num == 0) return true;

    bool checkShaderBounds = false;
    int shaderMinZ = 0, shaderMaxZ = 0;
    if (layer_ && layer_->m_shaderLayer && layer_->m_shaderLayer->getParent() &&
        layer_->m_shaderLayer->m_state.m_usesShaders && layer_->m_shaderLayer->m_renderTexture) {
        const auto& state = layer_->m_shaderLayer->m_state;
        const int first = state.m_minBlendingLayer;
        const int last = state.m_maxBlendingLayer;
        shaderMinZ = state.m_noPlayerParticles && first == 8 ? 40 : layer_->minZOrderForShaderZ(first);
        shaderMaxZ = state.m_noPlayerParticles && last == 8 ? 60 : layer_->maxZOrderForShaderZ(last);
        checkShaderBounds = true;
    }
    const auto curZ = batch->getZOrder();
    const bool curInShader = checkShaderBounds && curZ >= shaderMinZ && curZ <= shaderMaxZ;

    bool foundSelf = false;
    for (unsigned i = 0; i < data->num; ++i) {
        auto* child = static_cast<CCNode*>(data->arr[i]);
        if (!foundSelf) {
            if (child == batch) foundSelf = true;
            continue;
        }
        if (!child || !child->isVisible()) continue;
        if (layer_ && (child == layer_->m_player1 || child == layer_->m_player2)) {
            return true;
        }
        if (auto* nextBatch = typeinfo_cast<CCSpriteBatchNode*>(child)) {
            if (const auto* nextGroup = findNodeGroup(nextBatch); nextGroup && nextGroup->hasDraws()) {
                if (checkShaderBounds) {
                    const int nextZ = nextBatch->getZOrder();
                    const bool nextInShader = nextZ >= shaderMinZ && nextZ <= shaderMaxZ;
                    if (nextInShader != curInShader) return true;
                }
                return false;
            }
        }
    }
    return true;
}

void GpuStaticRenderer::drawChunks(const NodeBatchGroup& group) {
    const auto firstChunk = group.firstOrderedChunk;
    const auto chunkCount = group.orderedChunkCount;
    auto* profile = stageProfile();
    GpuStageTimer stage(profile, GpuStage::drawChunks);
    auto* batchProgram = group.hasDraws() ? group.targetBatch->getShaderProgram() : nullptr;
    if (!batchProgram) {
        if (profile) ++profile->groupsSkipped;
        return;
    }
    if (profile) {
        ++profile->groupsDrawn;
        profile->directStockHits += group.directStock.endOrVertexCount != 0;
    }
    const auto texture = group.spriteCount ? group.textureId : group.targetBatch->getTexture()->getName();
    const auto blend = group.spriteCount ? group.blend : group.targetBatch->getBlendFunc();
    stage.stop();
    flushParticlesBeforeAtlasDraw();
    stage.next(GpuStage::drawChunks, false);

    const auto currentFbo = static_cast<GLint>(particleDrawFramebuffer());
    if (consolidatedAdditive_.hasPending() && consolidatedAdditive_.pendingTargetFbo() != currentFbo) {
        consolidatedAdditive_.flush(currentFbo, drawRestoreVao_);
    }

    const auto& buffers = frameBuffers_[frameBufferIndex_];
    const bool fastStandardMvp = batchProgram == standardBatchProgram_ && standardBatchMvpLoc_ >= 0;
    float drawMvp[16];
    const bool haveDrawMvp = overdrawPass_.enabled() || fastStandardMvp || consolidatedAdditive_.enabled();
    if (haveDrawMvp) {
        kmMat4 proj{}, mv{};
        kmGLGetMatrix(KM_GL_PROJECTION, &proj);
        kmGLGetMatrix(KM_GL_MODELVIEW, &mv);
        mulMat4(proj.mat, mv.mat, drawMvp);
    }

    std::array<GLint, 4> targetViewport{};
    bool targetScissorOn = false;
    bool deferAdditive = false;
    if (consolidatedAdditive_.enabled() && group.blend.dst == GL_ONE) {
        if (!overdrawPass_.cachedPassViewport(currentFbo, targetViewport, targetScissorOn)) {
            glGetIntegerv(GL_VIEWPORT, targetViewport.data());
            targetScissorOn = glIsEnabled(GL_SCISSOR_TEST) != GL_FALSE;
        }
        deferAdditive = consolidatedAdditive_.canDefer(group, targetViewport.data());
    }

    const auto groupIdx = static_cast<size_t>(&group - nodeGroups_.data());
    bool depthTested = false;
    {

        GpuElapsedScope elapsed(profileGpuElapsed_ && overdrawPass_.frameActive() ? &elapsedQueries_ : nullptr,
                                frameBufferFrame_, GpuElapsedQueries::Stage::draw);
        depthTested = overdrawPass_.beginGroupDraw(groupIdx, batchProgram, drawRestoreVao_,
                                                   haveDrawMvp ? drawMvp : nullptr, deferAdditive);
    }

    bool accumulated = false;
    if (deferAdditive) {
        bool depthFlipped = false;
        const bool hasDepthBlockers = fastStandardMvp &&
            overdrawPass_.segmentDepthActive(groupIdx, currentFbo, drawMvp, depthFlipped);
        accumulated = consolidatedAdditive_.beginAccumulate(
            frameBufferFrame_, currentFbo, targetViewport.data(), targetScissorOn, hasDepthBlockers, depthFlipped,
            [&] { overdrawPass_.drawBlockersToCurrentFbo(groupIdx, drawRestoreVao_); },
            drawRestoreVao_);
    }

    ccGLEnable(group.targetBatch->getGLServerState());
    batchProgram->use();
    if (fastStandardMvp) {
        batchProgram->setUniformLocationWithMatrix4fv(standardBatchMvpLoc_, drawMvp, 1);
    } else {
        batchProgram->setUniformsForBuiltins();
    }
    ccGLBlendFunc(blend.src, blend.dst);
    ccGLBindTexture2D(texture);
    const bool stitched = group.stitchedCommandCount != 0;
    const ReplayDraw range{
        stitched ? group.firstStitchedCommand : firstChunk,
        stitched ? group.stitchedCommandCount : chunkCount,
        stitched, (totalPromotedQuads_ + group.directStock.first) * 4u, group.directStock.endOrVertexCount & ~kStockChunk
    };
    ComputeBackend::draw(buffers, range, profileGpuElapsed_ ? &elapsedQueries_ : nullptr, frameBufferFrame_);
    if (accumulated) {
        consolidatedAdditive_.endBatch(currentFbo, targetViewport.data());
    } else {
        overdrawPass_.endGroupDraw(depthTested);
    }
    ComputeBackend::restoreDraw(drawRestoreVao_);

    if (consolidatedAdditive_.hasPending() && shouldFlushConsolidatedAdditive(group)) {
        consolidatedAdditive_.flush(currentFbo, drawRestoreVao_);
    }
}

bool GpuStaticRenderer::drawInterleaved(CCSpriteBatchNode* batchNode) {
    auto* profile = stageProfile();
    GpuStageTimer stage(profile, GpuStage::drawHook);
    auto* ng = findNodeGroup(batchNode);
    if (!ng) return false;

    auto* atlas = batchNode->getTextureAtlas();
    if (!atlas) {
        if (profile) ++profile->groupsSkipped;
        restoreNativeAtlas(*ng);
        return false;
    }
    if (!ng->spriteCount && !atlas->getTotalQuads()) {
        if (profile) ++profile->groupsSkipped;
        return true;
    }
    if (!ng->spriteCount && (!atlas->getTexture() || !batchNode->getShaderProgram())) {
        if (profile) ++profile->groupsSkipped;
        restoreNativeAtlas(*ng);
        return false;
    }
    stage.stop();
    ensureFrameComputed(false);
    if (ng->nativeOnly) {
        if (profile) ++profile->directStockHits;
        return false;
    }
    if (!ng->hasDraws()) {
        if (profile) ++profile->groupsSkipped;
        if (overdrawPass_.enabled()) {
            overdrawPass_.recordSkippedGroupDraw(static_cast<size_t>(ng - nodeGroups_.data()));
        }
        return true;
    }
    drawChunks(*ng);
    return true;
}

}
#endif
