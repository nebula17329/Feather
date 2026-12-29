#include "DirtyRedraw.hpp"
#ifdef GEODE_IS_WINDOWS

#include "GLFunctions.hpp"
#include "GpuStaticRenderer.hpp"
#include "LivePixelDiff.hpp"
#include "OverdrawHeatmap.hpp"
#include "ParticleBatch.hpp"
#include "ParticleDrawBarriers.hpp"
#include "../FrameExtrapolation.hpp"
#include "../MiniStatsHud.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/AudioEffectsLayer.hpp>
#include <Geode/binding/CCCircleWave.hpp>
#include <Geode/binding/GhostTrailEffect.hpp>
#include <Geode/binding/HardStreak.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/binding/PlayerObject.hpp>
#include <Geode/binding/ShaderLayer.hpp>
#include <Geode/loader/GameEvent.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

using namespace geode::prelude;

namespace gdopti::gpu {
namespace {

constexpr int kPaddingPx = 6;
constexpr double kMaxDirtyAreaFraction = 0.45;
constexpr int kMinZeroTicksIn64 = 20;

struct PixelRect {
    int x0 = std::numeric_limits<int>::max();
    int y0 = std::numeric_limits<int>::max();
    int x1 = std::numeric_limits<int>::min();
    int y1 = std::numeric_limits<int>::min();

    bool empty() const { return x0 >= x1 || y0 >= y1; }
    void include(int x, int y) {
        if (x < x0) x0 = x;
        if (y < y0) y0 = y;
        if (x + 1 > x1) x1 = x + 1;
        if (y + 1 > y1) y1 = y + 1;
    }
    void includeRect(const PixelRect& other) {
        if (other.empty()) return;
        if (other.x0 < x0) x0 = other.x0;
        if (other.y0 < y0) y0 = other.y0;
        if (other.x1 > x1) x1 = other.x1;
        if (other.y1 > y1) y1 = other.y1;
    }
    void padAndClamp(int pad, int w, int h) {
        if (empty()) return;
        x0 = std::clamp(x0 - pad, 0, w);
        y0 = std::clamp(y0 - pad, 0, h);
        x1 = std::clamp(x1 + pad, 0, w);
        y1 = std::clamp(y1 + pad, 0, h);
    }
    double areaFraction(int w, int h) const {
        if (empty() || w <= 0 || h <= 0) return 0.0;
        return static_cast<double>(x1 - x0) * static_cast<double>(y1 - y0) /
               (static_cast<double>(w) * static_cast<double>(h));
    }
};

struct WorldToPixel {
    float vpX = 0.0f;
    float vpY = 0.0f;
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    int fbW = 0;
    int fbH = 0;

    bool init() {
        auto* view = CCEGLView::get();
        if (!view) return false;
        const auto vp = view->getViewPortRect();
        vpX = vp.origin.x;
        vpY = vp.origin.y;
        scaleX = view->getScaleX();
        scaleY = view->getScaleY();
        const auto fs = view->getFrameSize();
        fbW = static_cast<int>(fs.width);
        fbH = static_cast<int>(fs.height);
        return fbW > 0 && fbH > 0 && scaleX > 0.0f && scaleY > 0.0f;
    }

    void addWorldPoint(PixelRect& rect, float wx, float wy) const {
        if (!std::isfinite(wx) || !std::isfinite(wy)) return;
        const float px = vpX + wx * scaleX;
        const float py = vpY + wy * scaleY;
        const int ix = static_cast<int>(std::floor(px));
        const int iy = static_cast<int>(std::floor(py));
        rect.include(ix, iy);
        rect.include(static_cast<int>(std::ceil(px)), static_cast<int>(std::ceil(py)));
    }

    void addLocalBox(PixelRect& rect, const CCAffineTransform& xf, float lx0, float ly0, float lx1, float ly1) const {
        const std::array<CCPoint, 4> corners{{
            CCPointApplyAffineTransform({lx0, ly0}, xf),
            CCPointApplyAffineTransform({lx1, ly0}, xf),
            CCPointApplyAffineTransform({lx0, ly1}, xf),
            CCPointApplyAffineTransform({lx1, ly1}, xf),
        }};
        for (const auto& p : corners) addWorldPoint(rect, p.x, p.y);
    }
};

struct SavedTickState {
    double levelTime = -1.0;
    double totalTime = -1.0;
    int progress = -1;
    int attempts = -1;
    float camX = 0.0f, camY = 0.0f, camZoom = 0.0f, camAngle = 0.0f, flipProgress = 0.0f;
    float p1X = 0.0f, p1Y = 0.0f, p1Rot = 0.0f;
    float p2X = 0.0f, p2Y = 0.0f, p2Rot = 0.0f;
    bool dual = false;
    bool operator==(const SavedTickState&) const = default;
};

SavedTickState captureTickState(PlayLayer* pl) {
    SavedTickState s;
    const auto& gs = pl->m_gameState;
    s.levelTime = gs.m_levelTime;
    s.totalTime = gs.m_totalTime;
    s.progress = gs.m_currentProgress;
    s.attempts = pl->m_attempts;
    s.camX = gs.m_cameraPosition.x;
    s.camY = gs.m_cameraPosition.y;
    s.camZoom = gs.m_cameraZoom;
    s.camAngle = gs.m_cameraAngle;
    s.flipProgress = gs.m_levelFlipProgress;
    s.dual = gs.m_isDualMode;
    if (pl->m_player1) {
        s.p1X = pl->m_player1->getPositionX();
        s.p1Y = pl->m_player1->getPositionY();
        s.p1Rot = pl->m_player1->getRotation();
    }
    if (pl->m_player2 && s.dual) {
        s.p2X = pl->m_player2->getPositionX();
        s.p2Y = pl->m_player2->getPositionY();
        s.p2Rot = pl->m_player2->getRotation();
    }
    return s;
}

struct DirtyRedrawState {
    std::atomic<bool> settingEnabled{false};
    std::atomic<bool> modEnabled{true};
    bool launchEnabled = false;
    bool verifyMode = false;

    PlayLayer* layer = nullptr;
    std::string levelName;
    bool lastUpdateTicked = true;
    uint64_t recentZeroTicks = 0;
    bool scissorActive = false;

    GLuint savedFbo = 0;
    GLuint savedTex = 0;
    int savedW = 0;
    int savedH = 0;
    bool savedValid = false;
    SavedTickState savedTick{};
    PixelRect savedTickDirtyBox{};

    std::vector<WeakRef<CCParticleSystemQuad>> observedEmitters;
    bool unseenEmitterHit = false;

    uint64_t totalDraws = 0;
    uint64_t dirtyDraws = 0;
    uint64_t fullSaves = 0;
    uint64_t skippedArea = 0;
    uint64_t skippedShader = 0;
    uint64_t skippedUnbounded = 0;
    uint64_t skippedStateDiff = 0;
    double dirtyAreaSum = 0.0;

    uint64_t verifyChecked = 0;
    uint64_t verifyExact = 0;
    uint64_t verifyMismatched = 0;
    uint64_t verifyMaxDiffPx = 0;
    int verifyCooldown = 0;
    std::vector<uint8_t> verifyDirtyRgb;
    std::vector<uint8_t> verifyFullRgb;

    bool isEnabled() const {
        return modEnabled.load(std::memory_order_relaxed) &&
               (launchEnabled || settingEnabled.load(std::memory_order_relaxed));
    }

    void releaseGl() {
        if (savedFbo) glDeleteFramebuffers(1, &savedFbo);
        if (savedTex) glDeleteTextures(1, &savedTex);
        savedFbo = savedTex = 0;
        savedW = savedH = 0;
        savedValid = false;
    }

    bool ensureSavedBuffer(int w, int h) {
        if (savedFbo && savedTex && savedW == w && savedH == h) return true;
        releaseGl();
        glGenFramebuffers(1, &savedFbo);
        glGenTextures(1, &savedTex);
        if (!savedFbo || !savedTex) {
            releaseGl();
            return false;
        }
        GLint prevFbo = 0, prevTex = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevFbo);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);

        glBindTexture(GL_TEXTURE_2D, savedTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, savedFbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, savedTex, 0);
        const bool complete = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;

        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevFbo));
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
        if (!complete) {
            releaseGl();
            return false;
        }
        savedW = w;
        savedH = h;
        return true;
    }

    void reportStats() const {
        if (!totalDraws || (!dirtyDraws && !fullSaves && !verifyChecked)) return;
        const double meanArea = dirtyDraws ? (100.0 * dirtyAreaSum / static_cast<double>(dirtyDraws)) : 0.0;
        log::info("Between-tick dirty redraw '{}': draws={}, dirtyDraws={} ({:.1f}%), fullSaves={}, meanDirtyArea={:.2f}%, "
                  "skip[area={}, shader={}, unbounded={}, state={}]",
                  levelName, totalDraws, dirtyDraws,
                  100.0 * static_cast<double>(dirtyDraws) / static_cast<double>(totalDraws),
                  fullSaves, meanArea, skippedArea, skippedShader, skippedUnbounded, skippedStateDiff);
        if (verifyChecked) {
            log::info("Between-tick dirty redraw verify '{}': checked={}, exact={}, mismatched={}, maxDiffPx={}",
                      levelName, verifyChecked, verifyExact, verifyMismatched, verifyMaxDiffPx);
        }
    }

    void resetForLevel(PlayLayer* pl) {
        reportStats();
        releaseGl();
        layer = pl;
        levelName = (pl && pl->m_level) ? std::string(pl->m_level->m_levelName) : std::string{};
        lastUpdateTicked = true;
        recentZeroTicks = 0;
        scissorActive = false;
        savedValid = false;
        savedTick = {};
        savedTickDirtyBox = {};
        observedEmitters.clear();
        unseenEmitterHit = false;
        totalDraws = dirtyDraws = fullSaves = 0;
        skippedArea = skippedShader = skippedUnbounded = skippedStateDiff = 0;
        dirtyAreaSum = 0.0;
        verifyChecked = verifyExact = verifyMismatched = verifyMaxDiffPx = 0;
        verifyCooldown = 0;
    }
};

DirtyRedrawState gDirty;

void addEmitterBounds(PixelRect& out, const WorldToPixel& proj, CCParticleSystemQuad* emitter) {
    if (!emitter || !emitter->isVisible()) return;
    const unsigned count = emitter->getParticleCount();
    if (!count || !emitter->m_pQuads) return;
    float lx0 = std::numeric_limits<float>::max();
    float ly0 = std::numeric_limits<float>::max();
    float lx1 = std::numeric_limits<float>::lowest();
    float ly1 = std::numeric_limits<float>::lowest();
    const auto* quads = emitter->m_pQuads;
    for (unsigned i = 0; i < count; ++i) {
        const auto& q = quads[i];
        lx0 = std::min({lx0, q.bl.vertices.x, q.br.vertices.x, q.tl.vertices.x, q.tr.vertices.x});
        ly0 = std::min({ly0, q.bl.vertices.y, q.br.vertices.y, q.tl.vertices.y, q.tr.vertices.y});
        lx1 = std::max({lx1, q.bl.vertices.x, q.br.vertices.x, q.tl.vertices.x, q.tr.vertices.x});
        ly1 = std::max({ly1, q.bl.vertices.y, q.br.vertices.y, q.tl.vertices.y, q.tr.vertices.y});
    }
    if (lx0 <= lx1 && ly0 <= ly1) {
        proj.addLocalBox(out, emitter->nodeToWorldTransform(), lx0, ly0, lx1, ly1);
    }
}

void addStreakBounds(PixelRect& out, const WorldToPixel& proj, CCMotionStreak* streak) {
    if (!streak || !streak->isVisible() || !streak->m_uNuPoints || !streak->m_pVertices) return;
    const unsigned verts = streak->m_uNuPoints * 2u;
    float lx0 = std::numeric_limits<float>::max();
    float ly0 = std::numeric_limits<float>::max();
    float lx1 = std::numeric_limits<float>::lowest();
    float ly1 = std::numeric_limits<float>::lowest();
    for (unsigned i = 0; i < verts; ++i) {
        const auto& v = streak->m_pVertices[i];
        if (!std::isfinite(v.x) || !std::isfinite(v.y)) continue;
        lx0 = std::min(lx0, v.x);
        ly0 = std::min(ly0, v.y);
        lx1 = std::max(lx1, v.x);
        ly1 = std::max(ly1, v.y);
    }
    if (lx0 <= lx1 && ly0 <= ly1) {
        proj.addLocalBox(out, streak->nodeToWorldTransform(), lx0, ly0, lx1, ly1);
    }
}

void addCircleWaveBounds(PixelRect& out, const WorldToPixel& proj, CCCircleWave* wave) {
    if (!wave || !wave->isVisible() || !wave->getParent()) return;
    const float r = std::max(wave->m_radius, wave->m_width) + static_cast<float>(std::max(0, wave->m_lineWidth)) + 8.0f;
    const auto pos = wave->getPosition();
    proj.addLocalBox(out, wave->getParent()->nodeToWorldTransform(),
                     pos.x - r, pos.y - r, pos.x + r, pos.y + r);
}

void addNodeContentBox(PixelRect& out, const WorldToPixel& proj, CCNode* node) {
    if (!node || !node->isVisible()) return;
    const auto cs = node->getContentSize();
    if (cs.width > 0.0f && cs.height > 0.0f) {
        proj.addLocalBox(out, node->nodeToWorldTransform(), 0.0f, 0.0f, cs.width, cs.height);
    }
}

bool collectDynamicBounds(PlayLayer* pl, const WorldToPixel& proj, PixelRect& out) {
    auto* actionMgr = CCDirector::get()->getActionManager();

    std::vector<CCParticleSystemQuad*> seen;
    seen.reserve(gDirty.observedEmitters.size() + 24);
    auto visitEmitter = [&](CCParticleSystemQuad* em) {
        if (!em || std::ranges::find(seen, em) != seen.end()) return;
        seen.push_back(em);
        addEmitterBounds(out, proj, em);
    };
    for (size_t i = 0; i < gDirty.observedEmitters.size();) {
        if (auto em = gDirty.observedEmitters[i].lock()) {
            visitEmitter(em.data());
            ++i;
        } else {
            gDirty.observedEmitters.erase(gDirty.observedEmitters.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    visitEmitter(pl->m_glitterParticles);
    auto visitPlayer = [&](PlayerObject* p) -> bool {
        if (!p) return true;
        for (auto* em : {p->m_playerGroundParticles, p->m_trailingParticles, p->m_shipClickParticles,
                         p->m_vehicleGroundParticles, p->m_ufoClickParticles, p->m_robotBurstParticles,
                         p->m_dashParticles, p->m_swingBurstParticles1, p->m_swingBurstParticles2,
                         p->m_landParticles0, p->m_landParticles1}) {
            visitEmitter(em);
        }
        if (p->m_particleSystems) {
            for (auto* em : CCArrayExt<CCParticleSystemQuad*>(p->m_particleSystems)) visitEmitter(em);
        }
        addStreakBounds(out, proj, p->m_regularTrail);
        if (p->m_waveTrail && p->m_waveTrail->isVisible()) {

            if (p->m_waveTrail->m_pointArray && p->m_waveTrail->m_pointArray->count() > 0) {
                return false;
            }
        }
        if (p->m_ghostTrail && p->m_ghostTrail->isVisible() && p->m_ghostType != GhostType::Disabled) {
            return false;
        }
        return true;
    };
    if (!visitPlayer(pl->m_player1)) return false;
    if (pl->m_gameState.m_isDualMode && !visitPlayer(pl->m_player2)) return false;

    if (pl->m_circleWaveArray) {
        for (auto* wave : CCArrayExt<CCCircleWave*>(pl->m_circleWaveArray)) {
            addCircleWaveBounds(out, proj, wave);
        }
    }

    if (pl->m_attemptLabel && pl->m_attemptLabel->isVisible() &&
        actionMgr && actionMgr->numberOfRunningActionsInTarget(pl->m_attemptLabel) > 0) {
        addNodeContentBox(out, proj, pl->m_attemptLabel);
    }

    auto scanContainer = [&](CCNode* parent) -> bool {
        if (!parent || !parent->m_pChildren || !parent->m_pChildren->data) return true;
        auto* data = parent->m_pChildren->data;
        for (unsigned i = 0; i < data->num; ++i) {
            auto* child = static_cast<CCNode*>(data->arr[i]);
            if (!child || !child->isVisible()) continue;
            if (child == pl->m_objectLayer || child == pl->m_player1 || child == pl->m_player2 ||
                child == pl->m_attemptLabel) continue;
            if (auto* em = typeinfo_cast<CCParticleSystemQuad*>(child)) {
                visitEmitter(em);
                continue;
            }
            if (auto* streak = typeinfo_cast<CCMotionStreak*>(child)) {
                addStreakBounds(out, proj, streak);
                continue;
            }
            if (auto* wave = typeinfo_cast<CCCircleWave*>(child)) {
                addCircleWaveBounds(out, proj, wave);
                continue;
            }
            if (auto* batch = typeinfo_cast<CCParticleBatchNode*>(child)) {
                if (batch->m_pChildren) {
                    for (auto* em : CCArrayExt<CCParticleSystemQuad*>(batch->m_pChildren)) visitEmitter(em);
                }
                continue;
            }
            if (actionMgr && actionMgr->numberOfRunningActionsInTarget(child) > 0) {
                const auto cs = child->getContentSize();
                if (cs.width > 0.0f && cs.height > 0.0f) {
                    addNodeContentBox(out, proj, child);
                } else {
                    return false;
                }
            }
        }
        return true;
    };
    if (!scanContainer(pl->m_objectLayer)) return false;
    if (!scanContainer(pl)) return false;

    if (pl->m_audioEffectsLayer && pl->m_audioEffectsLayer->isVisible()) {

        if (pl->m_audioEffectsLayer->m_pChildren && pl->m_audioEffectsLayer->m_pChildren->count() > 0) {
            return false;
        }
    }

    out.padAndClamp(kPaddingPx, proj.fbW, proj.fbH);
    return true;
}

void blitColor(GLuint readFbo, GLuint drawFbo, int w, int h) {
    glBindFramebuffer(GL_READ_FRAMEBUFFER, readFbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, drawFbo);
    glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void verifyAgainstFullDraw(PlayLayer* pl, int w, int h, const PixelRect& redrawBox,
                           const std::function<void()>& runFullVisit) {
    auto& d = gDirty;
    if (!d.verifyMode || d.verifyChecked >= 40 || d.verifyCooldown > 0) {
        if (d.verifyCooldown > 0) --d.verifyCooldown;
        return;
    }
    d.verifyCooldown = 30;
    const size_t bytes = static_cast<size_t>(w) * h * 3;
    d.verifyDirtyRgb.resize(bytes);
    d.verifyFullRgb.resize(bytes);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, d.verifyDirtyRgb.data());

    glDisable(GL_SCISSOR_TEST);
    glScissor(0, 0, w, h);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    runFullVisit();
    gdopti::gpu::flushParticles();
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, d.verifyFullRgb.data());

    uint64_t diffPx = 0;
    int minX = w, minY = h, maxX = -1, maxY = -1;
    for (int y = 0; y < h; ++y) {
        const uint8_t* a = d.verifyDirtyRgb.data() + static_cast<size_t>(y) * w * 3;
        const uint8_t* b = d.verifyFullRgb.data() + static_cast<size_t>(y) * w * 3;
        for (int x = 0; x < w; ++x) {
            if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2]) {
                ++diffPx;
                if (x < minX) minX = x;
                if (x > maxX) maxX = x;
                if (y < minY) minY = y;
                if (y > maxY) maxY = y;
            }
            a += 3;
            b += 3;
        }
    }
    ++d.verifyChecked;
    if (diffPx == 0) {
        ++d.verifyExact;
    } else {
        ++d.verifyMismatched;
        d.verifyMaxDiffPx = std::max(d.verifyMaxDiffPx, diffPx);
        if (d.verifyMismatched <= 5) {
            log::warn("Dirty redraw mismatch #{} at t={:.4f}s: diffPx={} mismatchBox=({},{})..({},{}) vs redrawBox=({},{})..({},{})",
                      d.verifyMismatched, pl->m_gameState.m_levelTime, diffPx,
                      minX, minY, maxX, maxY, redrawBox.x0, redrawBox.y0, redrawBox.x1, redrawBox.y1);
        }
    }
}

}

void noteDirtyRedrawParticleEmitter(CCParticleSystemQuad* emitter) {
    if (!emitter || !gDirty.layer || !gDirty.isEnabled()) return;
    if (gDirty.scissorActive) {

        for (const auto& w : gDirty.observedEmitters) {
            if (auto locked = w.lock(); locked.data() == emitter) return;
        }
        gDirty.observedEmitters.emplace_back(emitter);
        gDirty.unseenEmitterHit = true;
        return;
    }
    for (const auto& w : gDirty.observedEmitters) {
        if (auto locked = w.lock(); locked.data() == emitter) return;
    }
    gDirty.observedEmitters.emplace_back(emitter);
}

bool isDirtyRedrawScissorActive() {
    return gDirty.scissorActive;
}

}

class $modify(DirtyRedrawBaseGameLayer, GJBaseGameLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("GJBaseGameLayer::update", Priority::Late);

        (void)self.setHookPriority("GJBaseGameLayer::visit", Priority::Normal);
    }

    void update(float dt) {
        auto* pl = gdopti::gpu::gDirty.layer;
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this || !gdopti::gpu::gDirty.isEnabled()) {
            GJBaseGameLayer::update(dt);
            return;
        }
        const double prevTotal = m_gameState.m_totalTime;
        const double prevLevel = m_gameState.m_levelTime;
        GJBaseGameLayer::update(dt);
        const bool ticked = (m_gameState.m_totalTime != prevTotal) || (m_gameState.m_levelTime != prevLevel);
        gdopti::gpu::gDirty.lastUpdateTicked = ticked;
        gdopti::gpu::gDirty.recentZeroTicks = (gdopti::gpu::gDirty.recentZeroTicks << 1) | (ticked ? 0ull : 1ull);
    }

    void visit() {
        auto& d = gdopti::gpu::gDirty;
        auto* pl = d.layer;
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this || !d.isEnabled()) {
            GJBaseGameLayer::visit();
            return;
        }
        ++d.totalDraws;

        const bool blocked =
            pl->m_isPaused || pl->m_hasCompletedLevel || pl->m_gameState.m_levelTime < 0.1 ||
            gdopti::extrap::isEnabled() || gdopti::extrap::isExternalActive() ||
            gdopti::gpu::isLivePixelDiffActive() || gdopti::gpu::isOverdrawHeatmapActive() ||
            gdopti::levelGraphics(*pl).needsWorldTarget() ||
            gdopti::gpu::particleDrawFramebuffer() != 0;
        if (blocked) {
            d.savedValid = false;
            GJBaseGameLayer::visit();
            return;
        }

        if (std::popcount(d.recentZeroTicks) < gdopti::gpu::kMinZeroTicksIn64) {
            d.savedValid = false;
            GJBaseGameLayer::visit();
            return;
        }

        if (pl->m_shaderLayer && pl->m_shaderLayer->getParent() && pl->m_shaderLayer->m_state.m_usesShaders) {
            ++d.skippedShader;
            d.savedValid = false;
            GJBaseGameLayer::visit();
            return;
        }

        gdopti::gpu::WorldToPixel proj;
        if (!proj.init()) {
            d.savedValid = false;
            GJBaseGameLayer::visit();
            return;
        }

        const auto curTick = gdopti::gpu::captureTickState(pl);

        if (!d.lastUpdateTicked && d.savedValid && !d.unseenEmitterHit &&
            d.savedW == proj.fbW && d.savedH == proj.fbH) {
            if (!(curTick == d.savedTick)) {
                ++d.skippedStateDiff;
            } else {
                gdopti::gpu::PixelRect currBox;
                if (!gdopti::gpu::collectDynamicBounds(pl, proj, currBox)) {
                    ++d.skippedUnbounded;
                } else {
                    gdopti::gpu::PixelRect redrawBox = d.savedTickDirtyBox;
                    redrawBox.includeRect(currBox);
                    redrawBox.padAndClamp(2, proj.fbW, proj.fbH);
                    const double areaFrac = redrawBox.areaFraction(proj.fbW, proj.fbH);
                    if (areaFrac > gdopti::gpu::kMaxDirtyAreaFraction) {
                        ++d.skippedArea;
                    } else {
                        gdopti::gpu::blitColor(d.savedFbo, 0, proj.fbW, proj.fbH);
                        if (!redrawBox.empty()) {
                            glEnable(GL_SCISSOR_TEST);
                            glScissor(redrawBox.x0, redrawBox.y0,
                                      redrawBox.x1 - redrawBox.x0, redrawBox.y1 - redrawBox.y0);
                            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                            glClear(GL_COLOR_BUFFER_BIT);
                            d.scissorActive = true;
                            GJBaseGameLayer::visit();
                            gdopti::gpu::flushParticles();
                            d.scissorActive = false;
                            glDisable(GL_SCISSOR_TEST);
                            glScissor(0, 0, proj.fbW, proj.fbH);
                        }
                        if (d.unseenEmitterHit) {

                            d.unseenEmitterHit = false;
                            d.savedValid = false;
                            GJBaseGameLayer::visit();
                            return;
                        }
                        ++d.dirtyDraws;
                        d.dirtyAreaSum += areaFrac;
                        gdopti::gpu::verifyAgainstFullDraw(pl, proj.fbW, proj.fbH, redrawBox, [&] {
                            GJBaseGameLayer::visit();
                        });
                        return;
                    }
                }
            }
        }

        d.unseenEmitterHit = false;
        GJBaseGameLayer::visit();
        gdopti::gpu::flushParticles();
        gdopti::gpu::PixelRect tickBox;
        if (gdopti::gpu::collectDynamicBounds(pl, proj, tickBox) &&
            tickBox.areaFraction(proj.fbW, proj.fbH) <= gdopti::gpu::kMaxDirtyAreaFraction &&
            d.ensureSavedBuffer(proj.fbW, proj.fbH)) {
            gdopti::gpu::blitColor(0, d.savedFbo, proj.fbW, proj.fbH);
            d.savedTick = curTick;
            d.savedTickDirtyBox = tickBox;
            d.savedValid = true;
            ++d.fullSaves;
        } else {
            d.savedValid = false;
        }
    }
};

class $modify(DirtyRedrawPlayLayer, PlayLayer) {
    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        gdopti::gpu::gDirty.resetForLevel(this);
    }

    void resetLevel() {
        gdopti::gpu::gDirty.savedValid = false;
        gdopti::gpu::gDirty.observedEmitters.clear();
        PlayLayer::resetLevel();
    }

    void loadFromCheckpoint(CheckpointObject* cp) {
        gdopti::gpu::gDirty.savedValid = false;
        gdopti::gpu::gDirty.observedEmitters.clear();
        PlayLayer::loadFromCheckpoint(cp);
    }

    void onExit() {
        if (gdopti::gpu::gDirty.layer == this) {
            gdopti::gpu::gDirty.resetForLevel(nullptr);
        }
        PlayLayer::onExit();
    }
};

$execute {
    auto* mod = Mod::get();
    gdopti::gpu::gDirty.modEnabled.store(mod->getSettingValue<bool>("enabled"), std::memory_order_relaxed);
    gdopti::gpu::gDirty.settingEnabled.store(
        mod->getSettingValue<bool>("between-tick-dirty-redraw"), std::memory_order_relaxed);
    gdopti::gpu::gDirty.launchEnabled = mod->getLaunchFlag("dirty-between-tick-redraw");
    gdopti::gpu::gDirty.verifyMode = mod->getLaunchFlag("dirty-redraw-verify");

    listenForSettingChanges<bool>("enabled", [](bool v) {
        gdopti::gpu::gDirty.modEnabled.store(v, std::memory_order_relaxed);
    });
    listenForSettingChanges<bool>("between-tick-dirty-redraw", [](bool v) {
        gdopti::gpu::gDirty.settingEnabled.store(v, std::memory_order_relaxed);
    });
    GameEvent(GameEventType::Exiting).listen([] {
        gdopti::gpu::gDirty.resetForLevel(nullptr);
    }).leak();
}
#endif
