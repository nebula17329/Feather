#include "AppleMetal.hpp"
#include "CosmeticCompatibility.hpp"
#include "../LevelQoL.hpp"

namespace {
gdopti::gpu::CosmeticCompatibility cosmetics;
}

#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRenderer.hpp"
#include "ParticleBatch.hpp"
#include "PotatoShader.hpp"
#include "VisualFilters.hpp"
#include "../FrameExtrapolation.hpp"
#include "../MiniStatsHud.hpp"
#include <Geode/Geode.hpp>
#include <Geode/cocos/effects/CCGrid.h>
#include <Geode/cocos/kazmath/include/kazmath/GL/matrix.h>
#include <Geode/modify/CCSpriteBatchNode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/binding/EnterEffectInstance.hpp>
#include <Geode/binding/Standalones.hpp>
#include <Geode/binding/CheckpointObject.hpp>

namespace {
gdopti::gpu::GpuStaticRenderer renderer;

bool useMobileRenderer() {
    const auto* mod = geode::Mod::get();
    return mod->getSettingValue<bool>("enabled") &&
           (!mod->getSettingValue<bool>("debug-options") ||
            mod->getSettingValue<std::string>("renderer-mode") != "CPU Only");
}

static_assert(sizeof(SavedObjectStateRef) == 48 && offsetof(SavedObjectStateRef, m_gameObject) == 0 &&
              offsetof(SavedObjectStateRef, m_positionX) == 8 && offsetof(SavedObjectStateRef, m_positionY) == 16 &&
              offsetof(SavedObjectStateRef, m_rotationXOffset) == 24 && offsetof(SavedObjectStateRef, m_rotationYOffset) == 28 &&
              offsetof(SavedObjectStateRef, m_addToCustomScaleX) == 32 && offsetof(SavedObjectStateRef, m_addToCustomScaleY) == 36 &&
              offsetof(SavedObjectStateRef, m_stepStartX) == 40 && offsetof(SavedObjectStateRef, m_stepStartY) == 44);

#ifdef FEATHER_APPLE_METAL
std::string serializeMobileCheckpoint(CheckpointObject* cp) {
    static thread_local bool serializing = false;
    if (!cp || serializing || !renderer.isActive()) return ::serializeCheckpoint(cp);
    struct Guard {
        Guard() { serializing = true; }
        ~Guard() { serializing = false; }
    } guard;

    renderer.populateCheckpoint(cp);
    return ::serializeCheckpoint(cp);
}
#endif
}

#ifdef FEATHER_APPLE_METAL
$execute {

#if defined(GEODE_IS_ARM_MAC)
    constexpr auto offset = 0x53f178;
#elif defined(GEODE_IS_INTEL_MAC)
    constexpr auto offset = 0x5f7d30;
#elif defined(GEODE_IS_IOS)
    constexpr auto offset = 0x19ff9c;
#endif
    auto hook = geode::Mod::get()->hook(reinterpret_cast<void*>(geode::base::get() + offset),
        &serializeMobileCheckpoint, "serializeCheckpoint", tulip::hook::TulipConvention::Default);
    if (hook.isErr()) geode::log::warn("Could not hook serializeCheckpoint: {}", hook.unwrapErr());
}
#endif

gdopti::gpu::GpuStaticRenderer* gdopti::gpu::activeRenderer() {
    return renderer.isActive() ? &renderer : nullptr;
}

class $modify(MetalAreaHooks, GJBaseGameLayer) {
    void processAreaEffects(std::vector<EnterEffectInstance>* effects, GJAreaActionType type, float dt, bool visible) {
        renderer.beginArea(this, type);
        GJBaseGameLayer::processAreaEffects(effects, type, dt, visible);

        if (type == GJAreaActionType::Fade && effects) renderer.recordFade(this, *effects);
    }

    void processAreaMoveGroupAction(cocos2d::CCArray* group, EnterEffectInstance* e, cocos2d::CCPoint center,
                                    int x0, int x1, int y0, int y1, int start, bool linked, bool reset) {
        renderer.recordArea(this, e, center, linked, {x0, y0, x1, y1});
        GJBaseGameLayer::processAreaMoveGroupAction(group, e, center, x0, x1, y0, y1, start, linked, reset);
    }

    void processAreaRotateGroupAction(cocos2d::CCArray* group, EnterEffectInstance* e, cocos2d::CCPoint center,
                                    int x0, int x1, int y0, int y1, int start, bool linked, bool reset) {
        renderer.recordArea(this, e, center, linked, {x0, y0, x1, y1});
        GJBaseGameLayer::processAreaRotateGroupAction(group, e, center, x0, x1, y0, y1, start, linked, reset);
    }

    void processAreaTransformGroupAction(cocos2d::CCArray* group, EnterEffectInstance* e, cocos2d::CCPoint center,
                                    int x0, int x1, int y0, int y1, int start, bool linked, bool reset) {
        renderer.recordArea(this, e, center, linked, {x0, y0, x1, y1});
        GJBaseGameLayer::processAreaTransformGroupAction(group, e, center, x0, x1, y0, y1, start, linked, reset);
    }

    void processAreaTintGroupAction(cocos2d::CCArray* group, EnterEffectInstance* e, cocos2d::CCPoint center,
                                    bool linked) {
        renderer.recordArea(this, e, center, linked);
        GJBaseGameLayer::processAreaTintGroupAction(group, e, center, linked);
    }
};

class $modify(GpuBatchDrawHook, cocos2d::CCSpriteBatchNode) {
    void addChild(cocos2d::CCNode* child, int zOrder, int tag) {
        if (!renderer.blocks(this, child)) CCSpriteBatchNode::addChild(child, zOrder, tag);
    }

    void visit() {
        if (renderer.needsVisit(this)) {
            auto* atlas = getTextureAtlas();

            if (atlas && !atlas->getTotalQuads() && !(m_pGrid && m_pGrid->isActive())) {
                if (!m_bVisible) return;
                kmGLPushMatrix();
                transform();

                gdopti::gpu::flushParticles();
                renderer.drawBatch(this);
                kmGLPopMatrix();
                return;
            }
        }
        CCSpriteBatchNode::visit();
    }

    void draw() {
        gdopti::gpu::flushParticles();
        if (!renderer.drawBatch(this)) CCSpriteBatchNode::draw();
    }
};

class $modify(GpuProbePlayLayer, PlayLayer) {
    struct Fields {
        bool pausing = false;
        bool graphicsResolved = false;
        bool loadingCheckpoint = false;
    };

    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayLayer::updateVisibility", geode::Priority::First);
    }

    void processCreateObjectsFromSetup() {
        gdopti::beginLevelLoad(*this);
        m_fields->graphicsResolved = true;
        if (useMobileRenderer() && gdopti::levelGraphics(*this).stripParticles) {
            m_disableCustomParticles = true;
        }
        PlayLayer::processCreateObjectsFromSetup();
    }

    void setupHasCompleted() {

        if (!m_fields->graphicsResolved) gdopti::beginLevelLoad(*this);
        if (useMobileRenderer()) cosmetics.begin(this);
        PlayLayer::setupHasCompleted();
        auto* mod = geode::Mod::get();
        gdopti::gpu::stopParticleBatching(nullptr);
        renderer.shutdown();
        if (auto reason = cosmetics.entryReason(this)) {
            geode::log::info("GPU renderer skipped: {}", reason);
        } else if (useMobileRenderer()) {
            const bool debug = mod->getSettingValue<bool>("debug-options");
            renderer.initSteps(this, debug && mod->getSettingValue<std::string>("renderer-mode") == "Always GPU");
            gdopti::gpu::startParticleBatching(this, gdopti::levelGraphics(*this).stripParticles, debug);
        }
        if (!renderer.isActive()) cosmetics.clear(this);
        gdopti::finishLevelLoad(*this);
        const auto graphics = gdopti::levelGraphics(*this);
        if (geode::Mod::get()->getSettingValue<bool>("enabled") &&
            (graphics.shaderPercent < 100 || graphics.needsWorldTarget())) {
            gdopti::gpu::startPotatoShader(*this);
        }
        gdopti::extrap::onLevelEnter(this);
    }

    void updateVisibility(float dt) {
        if (auto reason = cosmetics.pendingFor(this, renderer); reason && !m_fields->loadingCheckpoint) {
            cosmetics.clear(this);
            renderer.shutdown();
            gdopti::gpu::stopParticleBatching(this);
            gdopti::recordLevelDiagnostics(*this, gdopti::levelGraphics(*this));
            gdopti::refreshMiniStatsHud();
            geode::log::info("GPU renderer restored to CPU: {}", reason);
        }
        gdopti::gpu::pollParticleMemory(this);
        renderer.beginVisibility(this);
        renderer.finishPendingShutdown(this);
        PlayLayer::updateVisibility(dt);
        if (cosmetics.watching(this)) cosmetics.observe(this);
        gdopti::extrap::onVisibilityFinished(this);
    }

    void resetLevel() {
        renderer.finishPendingShutdown(this);
        gdopti::gpu::resetParticleBatching(this);
        PlayLayer::resetLevel();
        renderer.reconcileCheckpoints(this, true);
        gdopti::gpu::resetVisualFilterHistory(*this);
        gdopti::extrap::onLevelReset(this);
    }

    void loadFromCheckpoint(CheckpointObject* checkpoint) {
        renderer.finishPendingShutdown(this);

        const bool previous = m_fields->loadingCheckpoint;
        m_fields->loadingCheckpoint = true;
        renderer.loadCheckpoint(this, checkpoint, [&] { PlayLayer::loadFromCheckpoint(checkpoint); });
        m_fields->loadingCheckpoint = previous;
        renderer.reconcileCheckpoints(this, true);
        gdopti::gpu::resetVisualFilterHistory(*this);
        gdopti::extrap::onCheckpointRestore(this);
    }

    CheckpointObject* createCheckpoint() {
        auto* checkpoint = PlayLayer::createCheckpoint();

        renderer.snapshotCheckpoint(this, checkpoint, true);

        if (cosmetics.watching(this)) renderer.populateCheckpoint(checkpoint);
        return checkpoint;
    }

    void storeCheckpoint(CheckpointObject* checkpoint) {
        renderer.snapshotCheckpoint(this, checkpoint, false);
        if (cosmetics.watching(this)) renderer.populateCheckpoint(checkpoint);
        PlayLayer::storeCheckpoint(checkpoint);
        renderer.reconcileCheckpoints(this, false);
    }

    void removeCheckpoint(bool first) {
        auto* data = m_checkpointArray ? m_checkpointArray->data : nullptr;
        auto* removed = data && data->num && data->arr
            ? static_cast<CheckpointObject*>(data->arr[first ? 0 : data->num - 1]) : nullptr;
        PlayLayer::removeCheckpoint(first);
        if (removed && renderer.ownsLayer(this) && (!m_checkpointArray || !m_checkpointArray->containsObject(removed)))
            renderer.forgetCheckpoint(removed);
        renderer.reconcileCheckpoints(this, false);
    }

    void removeAllCheckpoints() {
        PlayLayer::removeAllCheckpoints();
        if (renderer.ownsLayer(this)) renderer.clearCheckpoints();
        renderer.reconcileCheckpoints(this, false);
    }

    void pauseGame(bool unfocused) {
        renderer.reconcileCheckpoints(this, false);
        gdopti::extrap::onPause(this);
        m_fields->pausing = true;
        PlayLayer::pauseGame(unfocused);
        m_fields->pausing = false;
    }

    void onExit() {
        renderer.finishPendingShutdown(this);
        if (!m_fields->pausing) {
            cosmetics.clear(this);
            gdopti::gpu::stopParticleBatching(this);
            if (renderer.ownsLayer(this)) renderer.shutdown();
            gdopti::extrap::onLevelExit(this);
            gdopti::gpu::stopPotatoShader(*this);
            gdopti::clearLevelVisuals(*this);
        }
        PlayLayer::onExit();
    }
};
#else
#include "AppleMetal.hpp"
#include "Prefetch.hpp"
#ifdef GEODE_IS_WINDOWS
#include "GLFunctions.hpp"
#endif
#include "GpuStaticRenderer.hpp"
#include "TextureAlphaAnalysis.hpp"
#include "GroupTransformTracker.hpp"
#include "LivePixelDiff.hpp"
#include "ParticleBatch.hpp"
#include "PotatoShader.hpp"
#include "VisualFilters.hpp"
#include "../AreaOptimization.hpp"
#include "../Benchmark.hpp"
#include "../FrameExtrapolation.hpp"
#include "../LoadProfile.hpp"
#include "../MiniStatsHud.hpp"
#include "../PlayLayerLifecycle.hpp"
#include "../RotationOptimization.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/AnimatedGameObject.hpp>
#include <Geode/binding/Standalones.hpp>
#include <Geode/loader/GameEvent.hpp>
#include <Geode/binding/CCAnimatedSprite.hpp>
#include <Geode/cocos/kazmath/include/kazmath/GL/matrix.h>
#include <Geode/modify/AnimatedGameObject.hpp>
#include <Geode/modify/EnhancedGameObject.hpp>
#include <Geode/modify/CCSprite.hpp>
#include <Geode/modify/CCSpriteBatchNode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GJEffectManager.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/LoadingLayer.hpp>
#include <algorithm>
#include <cstdlib>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>

using namespace geode::prelude;

namespace {

#ifdef GEODE_IS_WINDOWS
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(GameObject, m_isActivated) == 0x305);
static_assert(offsetof(GJBaseGameLayer, m_areaColorCount) == 0x3810);
#pragma clang diagnostic pop
#endif
struct TintTargets {
    static constexpr unsigned minimum = 8192;
    GJBaseGameLayer* owner = nullptr;
    Ref<CCArray> view;
    CCArray* source = nullptr;
    bool collecting = false;

    void setup(PlayLayer* layer) {
        *this = {};
        unsigned capacity = 0;
        for (auto* group : layer->m_groups) {
            if (group) capacity = std::max(capacity, group->data->num);
        }
        if (capacity < minimum) return;
        view = CCArray::createWithCapacity(capacity);
        owner = layer;
    }

    CCArray* select(GJBaseGameLayer* layer, CCArray* group) {
        if (!collecting || layer != owner || !group || !view) return group;
        const auto count = group->data->num;
        if (count < minimum || count > view->data->max) return group;
        if (source != group) {
            source = nullptr;
            auto** entries = group->data->arr;
            auto** out = view->data->arr;
            unsigned used = 0;
            for (unsigned i = 0; i < count; ++i) {
                if (i + 24 < count && entries[i + 24])
                    gdopti::gpu::prefetchRead(&static_cast<GameObject*>(entries[i + 24])->m_isActivated);
                auto* object = static_cast<GameObject*>(entries[i]);
                if (!object) return group;
                if (object->m_isActivated) out[used++] = object;
            }
            view->data->num = used;
            source = group;
        }
        layer->m_areaColorCount += count - view->data->num;
        return view;
    }

    void finish() {
        collecting = false;
        source = nullptr;

        if (view) view->data->num = 0;
    }
};
TintTargets tintTargets;

struct OpeningTint {
    EnterEffectInstance effect;
    CCPoint center;
};
struct OpeningPass {
    GJBaseGameLayer* layer;
    PlayLayer* play;
    std::vector<OpeningTint> tints;
    bool rendererInitialized = false;
};
thread_local OpeningPass* openingPass = nullptr;

struct CpuSpriteQuadAccess : CCSprite {
    ccV3F_C4B_T2F_Quad& quadRef() { return m_sQuad; }
};

void applyCpuGradientSeamFix(PlayLayer& layer) {
    if (!layer.m_objects) return;
    struct GlowInset {
        CCTexture2D* texture;
        bool rotated;
        CCRect rect;
        gdopti::gpu::GlowEdgeTrim trim;
    };
    std::vector<CCSpriteFrame*> gradientFrames;
    std::vector<GlowInset> glowInsets;
    if (auto* cache = CCSpriteFrameCache::sharedSpriteFrameCache(); cache && cache->m_pSpriteFrames) {
        auto& analysis = gdopti::gpu::TextureAlphaAnalysis::shared();
        gdopti::gpu::TextureAlphaAnalysis::Stats alphaStats;
        for (auto [name, frame] : CCDictionaryExt<std::string_view, CCSpriteFrame*>(cache->m_pSpriteFrames)) {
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
                    glowInsets.push_back({tex, frame->isRotated(), frame->getRect(), trim});
                }
            }
        }
        analysis.releasePixels();
    }
    if (gradientFrames.empty() && glowInsets.empty()) return;

    size_t insetCount = 0;
    size_t glowInsetCount = 0;
    for (auto* obj : CCArrayExt<GameObject*>(layer.m_objects)) {
        if (!obj || obj->m_isTrigger || obj->m_isUIObject || obj->m_addToNodeContainer) continue;
        if (auto* glow = obj->m_glowSprite; glow && !glowInsets.empty() && !glow->getUseVertexMod()) {
            if (auto* tex = glow->getTexture()) {
                const auto found = std::ranges::find_if(glowInsets, [&](const GlowInset& g) {
                    return g.texture == tex && g.rotated == glow->isTextureRectRotated() &&
                        g.rect.equals(glow->getTextureRect());
                });
                if (found != glowInsets.end()) {
                    auto& quad = static_cast<CpuSpriteQuadAccess*>(static_cast<CCSprite*>(glow))->quadRef();
                    std::array<ccTex2F*, 4> uv{&quad.bl.texCoords, &quad.br.texCoords, &quad.tr.texCoords, &quad.tl.texCoords};
                    const float texW = static_cast<float>(tex->getPixelsWide());
                    const float texH = static_cast<float>(tex->getPixelsHigh());
                    const float invW = 1.0f / texW;
                    const float invH = 1.0f / texH;
                    float minU = uv[0]->u, maxU = uv[0]->u, minV = uv[0]->v, maxV = uv[0]->v;
                    for (auto* t : uv) {
                        minU = std::min(minU, t->u); maxU = std::max(maxU, t->u);
                        minV = std::min(minV, t->v); maxV = std::max(maxV, t->v);
                    }
                    const float epsU = invW * 0.25f, epsV = invH * 0.25f;
                    const auto edgeTrim = [&](const ccTex2F& a, const ccTex2F& b) -> float {
                        if (a.u <= minU + epsU && b.u <= minU + epsU) return found->trim.geom[0];
                        if (a.u >= maxU - epsU && b.u >= maxU - epsU) return found->trim.geom[2];
                        if (a.v <= minV + epsV && b.v <= minV + epsV) return found->trim.geom[1];
                        if (a.v >= maxV - epsV && b.v >= maxV - epsV) return found->trim.geom[3];
                        return 0.f;
                    };
                    const float texelsX = std::abs(uv[1]->u - uv[0]->u) * texW + std::abs(uv[1]->v - uv[0]->v) * texH;
                    const float texelsY = std::abs(uv[3]->u - uv[0]->u) * texW + std::abs(uv[3]->v - uv[0]->v) * texH;
                    if (texelsX > 4.f && texelsY > 4.f) {
                        const float ptX = (quad.br.vertices.x - quad.bl.vertices.x) / texelsX;
                        const float ptY = (quad.tl.vertices.y - quad.bl.vertices.y) / texelsY;
                        const float dL = edgeTrim(*uv[0], *uv[3]) * ptX;
                        const float dR = edgeTrim(*uv[1], *uv[2]) * ptX;
                        const float dB = edgeTrim(*uv[0], *uv[1]) * ptY;
                        const float dT = edgeTrim(*uv[3], *uv[2]) * ptY;
                        quad.bl.vertices.x += dL; quad.tl.vertices.x += dL;
                        quad.br.vertices.x -= dR; quad.tr.vertices.x -= dR;
                        quad.bl.vertices.y += dB; quad.br.vertices.y += dB;
                        quad.tl.vertices.y -= dT; quad.tr.vertices.y -= dT;
                    }
                    for (auto* t : uv) {
                        if (t->u <= minU + epsU) t->u += found->trim.uv[0] * invW;
                        else if (t->u >= maxU - epsU) t->u -= found->trim.uv[2] * invW;
                        if (t->v <= minV + epsV) t->v += found->trim.uv[1] * invH;
                        else if (t->v >= maxV - epsV) t->v -= found->trim.uv[3] * invH;
                    }
                    glow->setDirty(true);
                    ++glowInsetCount;
                }
            }
        }
        if (obj->m_objectType != GameObjectType::Decoration || obj->getUseVertexMod()) continue;
        auto* texture = obj->getTexture();
        if (!texture) continue;

        const auto gradientFrame = std::ranges::find_if(gradientFrames, [&](CCSpriteFrame* frame) {
            return frame->getTexture() == texture && frame->isRotated() == obj->isTextureRectRotated() &&
                frame->getRect().equals(obj->getTextureRect());
        });
        if (gradientFrame == gradientFrames.end()) continue;

        auto& quad = static_cast<CpuSpriteQuadAccess*>(static_cast<CCSprite*>(obj))->quadRef();
        std::array<ccTex2F*, 4> uv{&quad.bl.texCoords, &quad.br.texCoords, &quad.tr.texCoords, &quad.tl.texCoords};
        const ccTex2F alongX{uv[1]->u - uv[0]->u, uv[1]->v - uv[0]->v};
        const ccTex2F alongY{uv[3]->u - uv[0]->u, uv[3]->v - uv[0]->v};
        const float width = static_cast<float>(texture->getPixelsWide());
        const float height = static_cast<float>(texture->getPixelsHigh());
        const float texelsX = std::abs(alongX.u) * width + std::abs(alongX.v) * height;
        const float texelsY = std::abs(alongY.u) * width + std::abs(alongY.v) * height;
        if (texelsX <= 1.0f || texelsY <= 1.0f) continue;

        const float insetX = 0.5f / texelsX;
        const float insetY = 0.5f / texelsY;
        for (size_t i = 0; i < uv.size(); ++i) {
            const float x = i == 0 || i == 3 ? insetX : -insetX;
            const float y = i < 2 ? insetY : -insetY;
            uv[i]->u += alongX.u * x + alongY.u * y;
            uv[i]->v += alongX.v * x + alongY.v * y;
        }
        obj->setDirty(true);
        ++insetCount;
    }
    if (insetCount > 0 || glowInsetCount > 0) {
        log::info("CPU render fixes: inset {} gradient sprites and {} glow cut-edge sprites", insetCount, glowInsetCount);
    }
}

gdopti::gpu::GroupTransformTracker probeTracker;
gdopti::gpu::GpuStaticRenderer staticRenderer;
thread_local PlayLayer* pausingLayer = nullptr;
std::unordered_set<const CCNode*> standaloneAnimationRoots;
bool standaloneRenderEnabled = false;
bool standaloneAuditEnabled = false;
Hook* standaloneDrawHook = nullptr;

void setStandaloneDrawHook(bool enabled) {
    if (!standaloneDrawHook || standaloneDrawHook->isEnabled() == enabled) return;
    const auto result = enabled ? standaloneDrawHook->enable() : standaloneDrawHook->disable();
    if (!result.isOk()) log::warn("Could not toggle the standalone sprite draw hook");
}
GLuint standaloneVao = 0;
GLuint standaloneVbo = 0;
size_t standaloneDraws = 0;
size_t standaloneLiveDraws = 0;
size_t standaloneInputs = 0;
uint64_t standaloneInputHash = 0xcbf29ce484222325;
unsigned standaloneFrame = 0;
struct StandaloneFixtureAnimation {
    int x;
    uint32_t finishes = 0;
};
std::unordered_map<CCAnimatedSprite*, StandaloneFixtureAnimation> standaloneFixtureAnimations;

bool seedStandaloneFixtureIdle() {
    const auto* mod = Mod::get();
    return mod->getLaunchFlag("snapshot-seed-standalone-idle") && !mod->getLaunchFlag("snapshot-unseeded-rng");
}

bool isStandaloneAnimationSprite(const CCSprite* sprite) {
    if (standaloneAnimationRoots.empty()) return false;
    for (auto* node = static_cast<const CCNode*>(sprite); node; node = node->m_pParent) {
        if (standaloneAnimationRoots.contains(node)) return true;
    }
    return false;
}

void trackStandaloneAnimation(GameObject* object) {
    if (object->m_classType == GameObjectClassType::Animated) {
        auto* animated = static_cast<AnimatedGameObject*>(object);
        standaloneAnimationRoots.insert(animated);
        if (animated->m_animatedSprite) standaloneAnimationRoots.insert(animated->m_animatedSprite);
        if (animated->m_childSprite) standaloneAnimationRoots.insert(animated->m_childSprite);
    } else if (object->getHasSyncedAnimation()) {
        standaloneAnimationRoots.insert(object);
    }
}

void beginSpriteStreamFrame() {
    const auto frame = CCDirector::get()->getTotalFrames();
    if (standaloneFrame == frame) return;
    standaloneFrame = frame;
    standaloneDraws = 0;
    standaloneLiveDraws = 0;
    standaloneInputs = 0;
    standaloneInputHash = 0xcbf29ce484222325;
}

#ifdef GEODE_IS_WINDOWS
bool supportsSpriteStream() {
    return gdopti::gl::BindVertexBuffer && gdopti::gl::VertexAttribFormat && gdopti::gl::VertexAttribBinding;
}

struct SpriteStreamBinding {

    const bool named = standaloneVbo && gdopti::gl::NamedBufferData && gdopti::gl::NamedBufferSubData;

    SpriteStreamBinding() {
        previousVao = gdopti::gpu::spriteStreamVertexArray();
        if (!named) glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &previousBuffer);
        if (standaloneVao) {
            glBindVertexArray(standaloneVao);
            return;
        }

        glGenVertexArrays(1, &standaloneVao);
        glBindVertexArray(standaloneVao);
        using Vertex = ccV3F_C4B_T2F;
        auto setAttribute = [](GLuint index, GLint size, GLenum type, GLboolean normalized, GLuint offset) {
            glEnableVertexAttribArray(index);
            gdopti::gl::VertexAttribFormat(index, size, type, normalized, offset);
            gdopti::gl::VertexAttribBinding(index, 0);
        };
        setAttribute(kCCVertexAttrib_Position, 3, GL_FLOAT, GL_FALSE, offsetof(Vertex, vertices));
        setAttribute(kCCVertexAttrib_Color, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(Vertex, colors));
        setAttribute(kCCVertexAttrib_TexCoords, 2, GL_FLOAT, GL_FALSE, offsetof(Vertex, texCoords));
    }

    ~SpriteStreamBinding() {
        glBindVertexArray(previousVao);
        if (!named) glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(previousBuffer));
    }

    GLuint previousVao = 0;
    GLint previousBuffer = 0;
};

bool drawStandaloneSprite(CCSprite* sprite) {
    auto* gpu = gdopti::gpu::activeRenderer();
    if ((!gpu && !standaloneRenderEnabled && !standaloneAuditEnabled) || sprite->getBatchNode() ||
        sprite->getDontDraw() || !sprite->getOpacity() || !sprite->isVisible() || sprite->getUseVertexMod()) return false;
    const bool animation = isStandaloneAnimationSprite(sprite);
    const bool live = gpu && supportsSpriteStream() && gpu->hasStandaloneLiveSpriteAncestor(sprite);
    if (!animation && !live) return false;
    auto* program = sprite->getShaderProgram();
    auto* texture = sprite->getTexture();
    if (!program || !texture) return false;

    beginSpriteStreamFrame();
    const auto quad = sprite->getQuad();
    if (animation && standaloneAuditEnabled) {
        kmMat4 matrix;
        kmGLGetMatrix(KM_GL_MODELVIEW, &matrix);
        const auto blend = sprite->getBlendFunc();
        auto hash = [](const auto& value) {
            for (auto byte : std::as_bytes(std::span{&value, 1})) {
                standaloneInputHash = (standaloneInputHash ^ std::to_integer<uint8_t>(byte)) * 0x100000001b3;
            }
        };
        hash(quad);
        hash(matrix);
        hash(blend);
        ++standaloneInputs;
    }
    if (!live && !standaloneRenderEnabled) return false;

    gdopti::gpu::flushParticles();
    gdopti::gpu::GpuStageTimer stage(gpu ? gpu->stageProfile() : nullptr, gdopti::gpu::GpuStage::standaloneDraw);
    const SpriteStreamBinding binding;
    if (!standaloneVbo) glGenBuffers(1, &standaloneVbo);

    constexpr size_t quadsPerUpload = 256;
    const auto slot = standaloneDraws % quadsPerUpload;
    const auto offset = slot * sizeof(quad);
    if (binding.named) {
        if (!slot) gdopti::gl::NamedBufferData(standaloneVbo, quadsPerUpload * sizeof(quad), nullptr, GL_STREAM_DRAW);
        gdopti::gl::NamedBufferSubData(standaloneVbo, offset, sizeof(quad), &quad);
    } else {
        glBindBuffer(GL_ARRAY_BUFFER, standaloneVbo);
        if (!slot) glBufferData(GL_ARRAY_BUFFER, quadsPerUpload * sizeof(quad), nullptr, GL_STREAM_DRAW);
        glBufferSubData(GL_ARRAY_BUFFER, offset, sizeof(quad), &quad);
    }
    gdopti::gl::BindVertexBuffer(0, standaloneVbo, offset, sizeof(ccV3F_C4B_T2F));
    ccGLEnable(sprite->getGLServerState());
    program->use();
    program->setUniformsForBuiltins();
    const auto blend = sprite->getBlendFunc();
    ccGLBlendFunc(blend.src, blend.dst);
    ccGLBindTexture2D(texture->getName());
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    CC_INCREMENT_GL_DRAWS(1);
    ++standaloneDraws;
    standaloneLiveDraws += live && !(animation && standaloneRenderEnabled);
    return true;
}
#else
bool supportsSpriteStream() { return false; }
bool drawStandaloneSprite(CCSprite*) { return false; }
#endif

void prepareStandaloneAnimationFixture(PlayLayer* layer) {
    for (int x : {850, 940, 1030}) {
        auto* animated = AnimatedGameObject::create(1584);
        if (!animated) continue;
        animated->setPosition({static_cast<float>(x), 160.f});
        animated->setScale(x == 940 ? 1.5f : 1.f);
        animated->setRotation(x == 1030 ? 17.f : 0.f);
        if (x == 940) animated->setOpacity(144);
        layer->m_objectLayer->addChild(animated, 9);
        if (animated->m_animatedSprite && seedStandaloneFixtureIdle()) {
            standaloneFixtureAnimations.emplace(animated->m_animatedSprite, StandaloneFixtureAnimation{x});
        }
        animated->playAnimation(1);
        trackStandaloneAnimation(animated);
    }
}

enum class BoundsFixture { None, Centered, Offset, CachedOffset, Oriented, OrientedOffset, CachedOrientedOffset };

void prepareScaleGeometryFixture(PlayLayer* layer, bool skewed, BoundsFixture bounds, bool auditBounds) {
    constexpr int fixtureGroup = 74;
    for (auto* obj : CCArrayExt<GameObject*>(layer->m_objects)) {
        if (!obj || obj->m_objectID != 211 || !obj->m_groups || obj->m_groupCount > obj->m_groups->size()) continue;
        const auto end = obj->m_groups->begin() + obj->m_groupCount;
        if (std::find(obj->m_groups->begin(), end, fixtureGroup) == end) continue;
        if (skewed) {
            obj->setSkewX(19.0f);
            obj->setSkewY(-13.0f);
        }
        if (bounds != BoundsFixture::None) {
            obj->m_useObjectRect = true;
            obj->m_width = 24.0f;
            obj->m_height = 42.0f;
            obj->m_spriteWidthScale = 0.78f;
            obj->m_spriteHeightScale = 1.22f;
        }
        if (auditBounds) {
            obj->m_skipVisibilityCulling = false;

            obj->m_width = 6.0f;
            obj->m_height = 25.0f;
            obj->setObjectRectDirty(true);
        }
        const bool oriented = bounds == BoundsFixture::Oriented || bounds == BoundsFixture::OrientedOffset ||
            bounds == BoundsFixture::CachedOrientedOffset;
        if (oriented) {
            obj->m_shouldUseOuterOb = true;
            obj->updateOrientedBox();
        }
        if (bounds == BoundsFixture::Offset || bounds == BoundsFixture::CachedOffset ||
            bounds == BoundsFixture::OrientedOffset || bounds == BoundsFixture::CachedOrientedOffset) {
            const float side = obj->m_uniqueID % 2 == 0 ? -1.0f : 1.0f;
            obj->m_customBoxOffset = CCPoint{side * 110.0f, side * 42.5f};
            obj->m_boxOffsetCalculated = true;
            if (oriented) obj->m_isOrientedBoxDirty = true;
            if (bounds == BoundsFixture::CachedOffset || bounds == BoundsFixture::CachedOrientedOffset) obj->getBoxOffset();
        }
    }
}

void prepareSkewCompositeFixture(PlayLayer* layer) {
    constexpr int fixtureGroup = 87;
    for (auto* obj : CCArrayExt<GameObject*>(layer->m_objects)) {
        if (!obj || (!obj->m_colorSprite && !obj->m_glowSprite) ||
            !obj->m_groups || obj->m_groupCount > obj->m_groups->size()) continue;
        const auto end = obj->m_groups->begin() + obj->m_groupCount;
        if (std::find(obj->m_groups->begin(), end, fixtureGroup) == end) continue;
        obj->setSkewX(19.0f);
        obj->setSkewY(-13.0f);
        if (auto* detail = obj->m_colorSprite; detail && obj->m_uniqueID % 3u != 0) {
            detail->setSkewX(10.0f);
            detail->setSkewY(-7.0f);
        }
        if (auto* glow = obj->m_glowSprite; glow && obj->m_uniqueID % 2u != 0) {
            glow->setSkewX(-11.0f);
            glow->setSkewY(17.0f);
        }
    }
}

void prepareSpriteTreeFixture(PlayLayer* layer) {
    constexpr int fixtureGroup = 82;
    for (auto* obj : CCArrayExt<GameObject*>(layer->m_objects)) {
        if (!obj) continue;
        auto* glow = obj->m_glowSprite;
        if (!glow || obj->m_hasNoGlow || glow->getChildrenCount() > 0 || !glow->getTexture() ||
            !obj->m_groups || obj->m_groupCount > obj->m_groups->size()) continue;
        const auto end = obj->m_groups->begin() + obj->m_groupCount;
        if (std::find(obj->m_groups->begin(), end, fixtureGroup) == end) continue;

        const auto colorMode = obj->m_uniqueID % 3u;
        obj->m_customGlowColor = colorMode != 2u;
        obj->m_glowColorIsLBG = colorMode == 1u;
        obj->m_cantColorGlow = colorMode == 2u;
        if (obj->m_cantColorGlow) {
            glow->setColor(ccc3(103, 225, 161));
        }
        auto createChild = [&](const ccColor3B& color, uint8_t opacity) {
            auto* child = CCSprite::createWithTexture(glow->getTexture(), glow->getTextureRect());
            if (!child) return child;
            child->setTextureRect(glow->getTextureRect(), glow->isTextureRectRotated(), glow->getContentSize());
            child->setOpacityModifyRGB(glow->isOpacityModifyRGB());
            child->setColor(color);
            child->setOpacity(opacity);
            return child;
        };
        auto* child = createChild(glow->getColor(), glow->getOpacity());
        auto* grandchild = createChild(ccc3(244, 141, 60), 161);
        if (!child || !grandchild) continue;
        child->setPosition({glow->getContentSize().width * 0.5f - 4.25f, glow->getContentSize().height * 0.5f + 5.75f});
        child->setRotation(31.0f);
        child->setScaleX(0.74f);
        child->setScaleY(1.15f);
        grandchild->setPosition({child->getContentSize().width * 0.5f + 12.5f, child->getContentSize().height * 0.5f});
        grandchild->setRotation(-23.0f);
        grandchild->setScaleX(-0.60f);
        grandchild->setScaleY(0.82f);
        child->addChild(grandchild, -1);
        glow->addChild(child, 1);
    }
}

struct PauseScope {
    explicit PauseScope(PlayLayer* layer) : previous(std::exchange(pausingLayer, layer)) {}
    ~PauseScope() { pausingLayer = previous; }
    PlayLayer* previous;
};
}

bool gdopti::isPausing(const PlayLayer* layer) {
    return pausingLayer == layer;
}

void gdopti::reportStandaloneDraws() {
    const auto frame = CCDirector::get()->getTotalFrames();
    const bool currentFrame = standaloneFrame == frame || standaloneFrame + 1 == frame;
    if (currentFrame && standaloneLiveDraws) {
        log::info("GPU live sprite draws: {} standalone", standaloneLiveDraws);
    }
    if (!standaloneRenderEnabled && !standaloneAuditEnabled) return;
    log::info("GPU standalone animation draws: {} (last sprite frame {}, capture frame {})",
              currentFrame ? standaloneDraws - standaloneLiveDraws : 0, standaloneFrame, frame);
    if (standaloneAuditEnabled && currentFrame && standaloneInputs) {
        log::info("Visual standalone inputs: {} sprites, fingerprint={:016x}", standaloneInputs, standaloneInputHash);
    }
}

namespace {

struct StagedLoad {
    Ref<PlayLayer> layer;
    std::generator<float> steps;
    std::optional<decltype(steps.begin())> cursor;
    bool complete = false;
    gdopti::load::Clock::time_point previous{};
    float loggedPercent = 0;
    size_t frames = 0, linkFrames = 0;
    double maxFrameMs = 0, maxTailMs = 0;

    StagedLoad(PlayLayer* play, std::generator<float> work) : layer(play), steps(std::move(work)) {}
    ~StagedLoad() {
        if (complete) return;
        cosmetics.clear(layer.data());
        gdopti::load::finishSetup(layer.data(), true);
        if (staticRenderer.ownsLayer(layer.data())) staticRenderer.shutdown();
        gdopti::gpu::stopLivePixelDiff();
        gdopti::clearLevelVisuals(*layer.data());
    }

    void profile(gdopti::load::Clock::time_point start, float percent) {

        if (frames++) {
            const auto interval = gdopti::load::milliseconds(start - previous);
            maxFrameMs = std::max(maxFrameMs, interval);
            if (loggedPercent >= 93.f) maxTailMs = std::max(maxTailMs, interval);
        }
        previous = start;
        if (complete) {
            const auto last = gdopti::load::milliseconds(gdopti::load::Clock::now() - start);
            log::info("Load GPU wall: stagedFrames={} linkFrames={} maxFrameMs={:.3f} maxTailMs={:.3f}",
                      frames, linkFrames, std::max(maxFrameMs, last), std::max(maxTailMs, last));
        }
        const bool linking = !complete && percent >= gdopti::gpu::GpuStaticRenderer::kLinkProgress;

        if (linking && ++linkFrames > 1 && percent < loggedPercent + 0.01f) return;
        loggedPercent = percent;
        const char* phase = percent < 86.5f ? "TriggerGraph" : percent < 93.f ? "Classify" :
            percent < 97.f ? "Pack" : percent < 99.f ? "Upload" : linking ? "Link" : complete ? "Ready" : "Early-Z";
        log::info("Load progress: frame={} percent={} phase={} levelTime={}",
            CCDirector::get()->getTotalFrames(), percent, phase, layer->m_gameState.m_levelTime);
    }

    float advance() {

        const auto start = gdopti::load::Clock::now();
        do {
            if (!cursor) cursor.emplace(steps.begin());
            else ++*cursor;
            if (*cursor == steps.end()) {
                complete = true;
                return 100.f;
            }

            if (**cursor == 93.f || **cursor >= gdopti::gpu::GpuStaticRenderer::kLinkProgress) break;
        } while (gdopti::load::milliseconds(gdopti::load::Clock::now() - start) < 8.);
        return **cursor;
    }
};
struct LoadSlot {
    PlayLayer* play;
    std::unique_ptr<StagedLoad>& pending;
};
thread_local LoadSlot* currentLoad = nullptr;
}

class $modify(FeatherStartupPrewarm, LoadingLayer) {
    struct Fields {
        std::optional<gdopti::load::Clock::time_point> waitStart;
        bool waiting = false;
        size_t lastDone = SIZE_MAX;
        int lastDots = -1;
    };

    bool init(bool refresh) {
        if (!LoadingLayer::init(refresh)) return false;
        if (!refresh) gdopti::gpu::beginStartupShaderPrewarm();
        return true;
    }

    void loadAssets() {
        if (!m_fromRefresh && m_loadStep >= 14) {
            size_t done = 0, total = 0;
            if (!gdopti::gpu::pollStartupShaderPrewarm(done, total)) {
                const auto now = gdopti::load::Clock::now();
                if (!m_fields->waitStart) m_fields->waitStart = now;
                const double waitMs = gdopti::load::milliseconds(now - *m_fields->waitStart);
                if (waitMs < 60000.0) {
                    m_fields->waiting = true;
                    const int dots = (static_cast<int>(waitMs / 350.0) % 3) + 1;
                    if (m_caption && (done != m_fields->lastDone || dots != m_fields->lastDots)) {
                        m_fields->lastDone = done;
                        m_fields->lastDots = dots;
                        static constexpr const char* kDots[3] = {".", "..", "..."};
                        m_caption->setString(fmt::format("Preparing Feather shaders ({}/{}){}",
                                                         done, total, kDots[dots - 1]).c_str());
                    }
                    Loader::get()->queueInMainThread([owner = WeakRef<LoadingLayer>(this)] {
                        if (auto layer = owner.lock()) layer->loadAssets();
                    });
                    return;
                }
            }
            if (m_fields->waiting && m_fields->waitStart) {
                log::info("Startup shader prewarm completed ({}/{}) in {:.1f} ms wait",
                          done, total, gdopti::load::milliseconds(gdopti::load::Clock::now() - *m_fields->waitStart));
                m_fields->waiting = false;
            }
        }
        LoadingLayer::loadAssets();
    }
};

class $modify(FeatherLevelLoad, LevelInfoLayer) {
    struct Fields {
        std::unique_ptr<StagedLoad> pending;
        bool cancelled = false;
    };

    void loadLevelStep() {
        auto* play = PlayLayer::get();
        const auto* mod = Mod::get();
        const auto rendererOverride = mod->getLaunchArgument("gpu-renderer").value_or("");
        const bool debugEnabled = mod->getSettingValue<bool>("debug-options");
        const bool cpuOnly = rendererOverride.empty()
            ? (debugEnabled && mod->getSettingValue<std::string>("renderer-mode") == "CPU Only")
            : (rendererOverride == "cpu" || rendererOverride == "off");
        if (!play || !m_progressTimer || !m_playScene || play->m_level != m_level ||
            !mod->getSettingValue<bool>("enabled") || cpuOnly)
            return LevelInfoLayer::loadLevelStep();

        LoadSlot slot{play, m_fields->pending};
        auto* prior = std::exchange(currentLoad, &slot);
        LevelInfoLayer::loadLevelStep();
        currentLoad = prior;
        if (m_progressTimer && m_playScene) {
            m_progressTimer->setPercentage(85.f * play->m_loadingProgress);
            if (slot.pending && gdopti::load::requested())
                log::info("Load progress: frame={} percent={} phase=TriggerGraph",
                    CCDirector::get()->getTotalFrames(), m_progressTimer->getPercentage());
        }
    }

    void keyBackClicked() {
        if (m_fields->pending && !m_fields->pending->complete) return onBack(nullptr);
        LevelInfoLayer::keyBackClicked();
    }

    void onBack(CCObject* sender) {
        auto& work = m_fields->pending;
        if (work && !work->complete) {
            work.reset();
            m_fields->cancelled = true;
            m_isBusy = false;
            if (gdopti::load::requested()) log::info("Load cancelled during GPU setup");
        }
        LevelInfoLayer::onBack(sender);
    }

    void playStep4() {
        auto& work = m_fields->pending;
        if (m_fields->cancelled) return;
        if (!work) return LevelInfoLayer::playStep4();
        if (!isRunning() || !m_playScene || !m_progressTimer || PlayLayer::get() != work->layer.data()) {
            work.reset();
            return;
        }
        if (work->complete) {
            work.reset();
            return LevelInfoLayer::playStep4();
        }
        const auto tick = gdopti::load::Clock::now();
        const float percent = work->advance();
        m_progressTimer->setPercentage(percent);
        if (gdopti::load::requested()) work->profile(tick, m_progressTimer->getPercentage());
        if (work->complete) gdopti::load::finishSetup(work->layer.data(), false);
        if (!work->complete && percent >= 90.f && benchmark::fullRun() && Mod::get()->getLaunchFlag("load-cancel")) {
            const std::string name = m_level->m_levelName;
            keyBackClicked();
            Loader::get()->queueInMainThread([name] {
                benchmark::fullRunFinished(name, staticRenderer.isActive() ? "load cancellation failed" : "load cancelled");
            });
            return;
        }
        Loader::get()->queueInMainThread([owner = WeakRef<LevelInfoLayer>(this)] {
            if (auto info = owner.lock()) {
                auto* self = static_cast<FeatherLevelLoad*>(info.data());
                if (self->m_fields->pending) self->playStep4();
            }
        });
    }
};

class $modify(GpuProbePlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        gdopti::beginLevelLoad(*this);
        if (PlayLayer::init(level, dontCreateObjects)) return true;
        gdopti::clearLevelVisuals(*this);
        return false;
    }

    void processCreateObjectsFromSetup() {
        if (gdopti::levelGraphics(*this).stripParticles) m_disableCustomParticles = true;
        PlayLayer::processCreateObjectsFromSetup();
    }

    void runOpeningSetupNow() {
        if (!openingPass || openingPass->layer != this || openingPass->rendererInitialized) return;
        openingPass->rendererInitialized = true;
        auto tints = std::move(openingPass->tints);
        openingPass->tints.clear();
        auto* saved = std::exchange(openingPass, nullptr);
        for ([[maybe_unused]] float progress : setupRenderer(std::move(tints))) {}
        openingPass = saved;
    }

    void setupHasCompleted() {
        if (Mod::get()->getSettingValue<bool>("enabled")) cosmetics.begin(this);
        OpeningPass pass{this, this, {}, false};
        auto* previous = std::exchange(openingPass, &pass);
        {
            gdopti::load::Timer timer(gdopti::load::stockSetupTime(this));
            PlayLayer::setupHasCompleted();
        }
        openingPass = previous;
        if (pass.rendererInitialized) return;
        if (currentLoad && currentLoad->play == this) {
            gdopti::load::deferSetup(this);
            currentLoad->pending = std::make_unique<StagedLoad>(this, setupRenderer(std::move(pass.tints), true));
        } else {

            for ([[maybe_unused]] float progress : setupRenderer(std::move(pass.tints))) {}
        }
    }

    std::generator<float> setupRenderer(std::vector<OpeningTint> tints, bool staged = false) {
        const auto graphics = gdopti::levelGraphics(*this);
        const auto* mod = Mod::get();
        const bool enabled = mod->getSettingValue<bool>("enabled");
        const bool profiling = mod->getLaunchFlag("profile");
        const bool debugEnabled = mod->getSettingValue<bool>("debug-options");
        const auto rendererSetting = debugEnabled ? mod->getSettingValue<std::string>("renderer-mode") : std::string{"Auto"};
        const auto rendererOverride = mod->getLaunchArgument("gpu-renderer").value_or("");
        const auto reason = cosmetics.entryReason(this);
        const bool cpuOnlyMode = reason || !enabled ||
            (rendererOverride.empty()
                ? (rendererSetting == "CPU Only")
                : (rendererOverride == "cpu" || rendererOverride == "off"));
        const bool forceGpuMode = !cpuOnlyMode &&
            (rendererOverride.empty()
                ? (rendererSetting == "Always GPU")
                : (rendererOverride == "always" || rendererOverride == "gpu"));

        if (mod->getLaunchFlag("frame-only") && mod->getLaunchFlag("snapshot-sprite-tree-fixture")) {
            prepareSpriteTreeFixture(this);
        }
        if (mod->getLaunchFlag("frame-only")) {
            if (mod->getLaunchFlag("snapshot-standalone-animation-fixture")) prepareStandaloneAnimationFixture(this);
            const bool skewed = mod->getLaunchFlag("snapshot-scale-skew-fixture");
            const bool auditBounds = mod->getLaunchFlag("snapshot-scale-native-bounds");
            auto bounds = BoundsFixture::None;
            if (auditBounds || mod->getLaunchFlag("snapshot-scale-bounds-fixture")) bounds = BoundsFixture::Centered;
            if (mod->getLaunchFlag("snapshot-scale-offset-fixture")) bounds = BoundsFixture::Offset;
            if (mod->getLaunchFlag("snapshot-scale-cached-offset-fixture")) bounds = BoundsFixture::CachedOffset;
            if (mod->getLaunchFlag("snapshot-scale-oriented-fixture")) bounds = BoundsFixture::Oriented;
            if (mod->getLaunchFlag("snapshot-scale-oriented-offset-fixture")) bounds = BoundsFixture::OrientedOffset;
            if (mod->getLaunchFlag("snapshot-scale-cached-oriented-offset-fixture")) bounds = BoundsFixture::CachedOrientedOffset;
            if (skewed || bounds != BoundsFixture::None) prepareScaleGeometryFixture(this, skewed, bounds, auditBounds);
            if (mod->getLaunchFlag("snapshot-skew-composite-fixture")) prepareSkewCompositeFixture(this);
        }

        const bool pairedDiff = benchmark::fullRun() && gdopti::gpu::pairedDiffRequested();
        const bool liveDiff = !reason && (pairedDiff || (enabled && debugEnabled && mod->getSettingValue<bool>("live-pixel-diff"))) &&
            gdopti::gpu::startLivePixelDiff(*this, standaloneRenderEnabled);
        bool replayActive = false;
        if (enabled) {
            tintTargets.setup(this);
            if (profiling || gdopti::load::requested() || mod->getLaunchFlag("setup-audit")) {
                log::info("Graphics: {} shader={} world={} upscale={} sharp={} aa={} skipGuards={} tightSprites={} stripParticles={} stripGlow={} cullDeco={} fp32Math={} fixes={}",
                    graphics.name(), graphics.shaderPercent, graphics.worldPercent,
                    graphics.upscale == gdopti::UpscaleFilter::Nearest ? "nearest" : "bilinear",
                    graphics.sharpness, static_cast<int>(graphics.aa), graphics.skipGuards,
                    graphics.tightSprites, graphics.stripParticles, graphics.stripGlow, graphics.cullDeco,
                    graphics.fp32Math, mod->getSettingValue<bool>("fix-gd-render-bugs"));
            }
            if (cpuOnlyMode) {
                geode::log::info("GPU renderer skipped: {}", reason ? reason : "mode=off");
            } else {
                double rendererWallMs = 0;
                {
                    gdopti::load::Timer timer(gdopti::load::requested() ? &rendererWallMs : nullptr);
                    for (float progress : staticRenderer.initSteps(this, liveDiff &&
                            (!pairedDiff || mod->getLaunchFlag("diff-paired-retain-native")), forceGpuMode, staged))
                        co_yield progress;
                    replayActive = staticRenderer.isActive();
                    if (replayActive && !tints.empty()) {
                        staticRenderer.beginArea(this, GJAreaActionType::Tint);
                        for (const auto& tint : tints)
                            staticRenderer.onArea(this, tint.effect, tint.center, GJAreaActionType::Tint, false);
                    }
                }
                if (gdopti::load::requested()) log::info("Load GPU wall: rendererWallMs={:.3f}", rendererWallMs);
            }
            const bool needsWorld = graphics.needsWorldTarget();
            if ((!cpuOnlyMode || needsWorld || graphics.stripParticles) && !gdopti::gpu::detachedDiffRequested()) {
                gdopti::gpu::startParticleBatching(this, replayActive ? staticRenderer.stageProfile() : nullptr,
                                                  needsWorld, graphics.stripParticles, !cpuOnlyMode);
            }
            if (!reason && graphics.stripGlow && !replayActive) gdopti::gpu::stripPotatoNativeDecorations(*this);
            if (graphics.shaderPercent < 100 || needsWorld) gdopti::gpu::startPotatoShader(*this);
            const bool cpuRenderFixes = !replayActive && mod->getSettingValue<bool>("fix-gd-render-bugs");
            gdopti::setCpuRenderFixes(cpuRenderFixes);
            if (cpuRenderFixes) applyCpuGradientSeamFix(*this);
        } else {
            gdopti::setCpuRenderFixes(false);
        }
        cosmetics.clear(this);
        gdopti::finishLevelLoad(*this);
        gdopti::extrap::onLevelEnter(this);
        if (mod->getLaunchFlag("setup-audit") && benchmark::fullRun()) {
            benchmark::setupAuditReady(this);
            co_return;
        }
        if ((profiling || mod->getLaunchFlag("frame-only")) && mod->getLaunchFlag("gpu-test-standalone-animation")) {
            standaloneAuditEnabled = mod->getLaunchFlag("snapshot-standalone-animation-fixture");
            standaloneRenderEnabled = !cpuOnlyMode && gdopti::gpu::ComputeBackend::capabilities().supported && supportsSpriteStream();
            if ((standaloneRenderEnabled || standaloneAuditEnabled) && m_objects) {

                for (auto* object : CCArrayExt<GameObject*>(m_objects)) trackStandaloneAnimation(object);
            } else if (!standaloneRenderEnabled && !standaloneAuditEnabled) {
                standaloneAnimationRoots.clear();
            }
        }
        setStandaloneDrawHook(replayActive || liveDiff || standaloneRenderEnabled || standaloneAuditEnabled);

        if (!profiling || (enabled && !replayActive)) co_return;

        const auto& caps = gdopti::gpu::ComputeBackend::capabilities();
        const auto probeStart = gdopti::load::requested() ? gdopti::load::Clock::now() : gdopti::load::Clock::time_point{};
        const auto stats = probeTracker.buildFromLayer(this);
        if (gdopti::load::requested()) {
            log::info("Load probe profile: trackerMs={:.3f}", gdopti::load::milliseconds(gdopti::load::Clock::now() - probeStart));
        }
        const double pct = stats.totalObjects
            ? (100.0 * static_cast<double>(stats.eligibleObjects) / static_cast<double>(stats.totalObjects))
            : 0.0;

        log::info(
            "GPU pipeline probe: compute={} (maxGroups={}, maxLocal={}), "
            "eligible={}/{} ({:.1f}%), combos={}, colorSprites={}, glowSprites={}, "
            "rejected[nonDeco={}, class={}, trigPart={}, prot={}, child={}, noTex={}]",
            caps.supported, caps.maxWorkGroupCountX, caps.maxWorkGroupSizeX,
            stats.eligibleObjects, stats.totalObjects, pct, stats.uniqueGroupCombos,
            stats.eligibleWithColorSprite, stats.eligibleWithGlowSprite,
            stats.rejectedNonDeco, stats.rejectedClassType, stats.rejectedTriggerOrParticle,
            stats.rejectedProtected, stats.rejectedHasChildren, stats.rejectedNoTexture
        );
    }

    static void resetNativeAreaFadeState(PlayLayer* layer) {
        if (!layer || !layer->m_objects) return;
        auto* mod = Mod::get();
        if (!mod->getSettingValue<bool>("enabled") || !mod->getSettingValue<bool>("fix-gd-render-bugs")) return;

        for (auto* obj : CCArrayExt<GameObject*>(layer->m_objects)) {
            if (!obj) continue;
            obj->m_areaOpacityIndex = 0;
            obj->m_areaOpacityValue = 0.f;
        }
    }

    void resetLevel() {
        auto* profile = staticRenderer.stageProfile();
        gdopti::gpu::GpuStageTimer reset(profile, gdopti::gpu::GpuStage::resetLevel);
        gdopti::gpu::resetVisualFilterHistory(*this);
        {
            gdopti::gpu::GpuStageTimer particles(profile, gdopti::gpu::GpuStage::particleReset);
            gdopti::gpu::resetParticleBatching(this);
        }
        resetNativeAreaFadeState(this);
        staticRenderer.beginReset(this);
        PlayLayer::resetLevel();
        staticRenderer.finishReset();
        gdopti::extrap::onLevelReset(this);
    }

    CheckpointObject* createCheckpoint() {
        gdopti::gpu::GpuStageTimer timer(staticRenderer.stageProfile(), gdopti::gpu::GpuStage::checkpointCreate);
        auto* checkpoint = PlayLayer::createCheckpoint();
        staticRenderer.savePracticeCheckpoint(this, checkpoint, true);
        return checkpoint;
    }

    void storeCheckpoint(CheckpointObject* checkpoint) {
        PlayLayer::storeCheckpoint(checkpoint);
        staticRenderer.onCheckpointStored(this, checkpoint);
    }

    void loadFromCheckpoint(CheckpointObject* checkpoint) {
        if (openingPass && openingPass->layer == this && !openingPass->rendererInitialized) {
            runOpeningSetupNow();
        }
        gdopti::gpu::resetVisualFilterHistory(*this);
        gdopti::gpu::GpuStageTimer timer(staticRenderer.stageProfile(), gdopti::gpu::GpuStage::checkpointLoad);
        resetNativeAreaFadeState(this);
        PlayLayer::loadFromCheckpoint(checkpoint);
        staticRenderer.restorePracticeCheckpoint(this, checkpoint);
        gdopti::extrap::onCheckpointRestore(this);
    }

    void removeCheckpoint(bool first) {
        PlayLayer::removeCheckpoint(first);
        staticRenderer.prunePracticeCheckpoints(this);
    }

    void removeAllCheckpoints() {
        PlayLayer::removeAllCheckpoints();
        staticRenderer.prunePracticeCheckpoints(this);
    }

    void pauseGame(bool unfocused) {
        gdopti::extrap::onPause(this);
        const PauseScope pause(this);
        PlayLayer::pauseGame(unfocused);
    }

    void onExit() {

        if (!gdopti::isPausing(this)) {
            cosmetics.clear(this);
            gdopti::extrap::onLevelExit(this);
            gdopti::setCpuRenderFixes(false);
            gdopti::clearLevelVisuals(*this);
            gdopti::gpu::stopParticleBatching(this);
            if (tintTargets.owner == this) tintTargets = {};
            gdopti::gpu::stopPotatoShader(*this);
            standaloneAnimationRoots.clear();
            standaloneFixtureAnimations.clear();
            standaloneRenderEnabled = standaloneAuditEnabled = false;
            standaloneDraws = 0;
            standaloneLiveDraws = 0;
#ifdef GEODE_IS_WINDOWS
            if (standaloneVbo) glDeleteBuffers(1, &standaloneVbo);
            if (standaloneVao) glDeleteVertexArrays(1, &standaloneVao);
            standaloneVao = standaloneVbo = 0;
#endif
            gdopti::gpu::stopLivePixelDiff();
            staticRenderer.shutdown();
            setStandaloneDrawHook(false);
            probeTracker.clear();
        }
        PlayLayer::onExit();
    }
};

class $modify(GpuStartPos, GJBaseGameLayer) {
    static void onModify(auto& self) {

        (void)self.setHookPriority("GJBaseGameLayer::loadStartPosObject", Priority::First);
    }

    void loadStartPosObject(StartPosObject* startPos) {
        if (startPos && openingPass && openingPass->layer == this && !openingPass->rendererInitialized) {
            static_cast<GpuProbePlayLayer*>(openingPass->play)->runOpeningSetupNow();
        }
        if (staticRenderer.ownsLayer(this)) {
            staticRenderer.finishReset();
        }
        GJBaseGameLayer::loadStartPosObject(startPos);

        if (staticRenderer.ownsLayer(this)) staticRenderer.syncVisibilityWarp();
    }
};

class $modify(GpuPendingCheckpointCleanup, PlayerObject) {
    void removePendingCheckpoint() {
        PlayerObject::removePendingCheckpoint();
        if (auto* layer = PlayLayer::get()) staticRenderer.prunePracticeCheckpoints(layer);
    }
};

class $modify(StandaloneFixtureIdleRng, AnimatedGameObject) {
    static void onModify(auto& self) {
        if (seedStandaloneFixtureIdle()) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void animationFinished(char const* key) {
        if (const auto it = standaloneFixtureAnimations.find(m_animatedSprite); it != standaloneFixtureAnimations.end()) {
            auto& fixture = it->second;

            std::srand(static_cast<uint32_t>(fixture.x) * 0x9e3779b9u + ++fixture.finishes * 0x85ebca6bu);
        }
        AnimatedGameObject::animationFinished(key);
    }
};

class $modify(GpuStandaloneSpriteDraw, cocos2d::CCSprite) {
    static void onModify(auto& self) {
        for (auto& [name, hook] : self.m_hooks) {
            hook->setAutoEnable(false);
            standaloneDrawHook = hook.get();
        }
    }

    void draw() {
        if (gdopti::gpu::isLivePixelDiffActive() && gdopti::gpu::isDiffBackground(this)) {
            const auto original = m_sQuad;
            gdopti::gpu::useFrameBackgroundCrop(this);
            if (!drawStandaloneSprite(this)) CCSprite::draw();
            m_sQuad = original;
            return;
        }
        if (!drawStandaloneSprite(this)) CCSprite::draw();
    }
};

namespace {
Hook* heldFrameHook = nullptr;
Hook* uiPivotHook = nullptr;
}

void gdopti::gpu::setHeldFrameHook(bool enabled) {
    if (!heldFrameHook || heldFrameHook->isEnabled() == enabled) return;
    const auto result = enabled ? heldFrameHook->enable() : heldFrameHook->disable();
    if (!result.isOk()) log::warn("Could not toggle the native held-frame callback");
}

class $modify(GpuHeldFrameResolve, EnhancedGameObject) {
    static void onModify(auto& self) {
        for (auto& [name, hook] : self.m_hooks) {
            hook->setAutoEnable(false);
            heldFrameHook = hook.get();
        }
    }

    void updateSyncedAnimation(float time, int frame) {
        EnhancedGameObject::updateSyncedAnimation(time, frame);
        if (auto* renderer = gdopti::gpu::activeRenderer()) renderer->noteResolvedHeldFrame(this);
    }
};

class $modify(GpuEnterVisibility, PlayLayer) {
    void updateVisibility(float dt) {
        staticRenderer.onVisibility(this);
        PlayLayer::updateVisibility(dt);
        staticRenderer.finishVisibility(this, dt);
        gdopti::extrap::onVisibilityFinished(this);
    }
};

class $modify(GpuButtonEffects, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool playerOne) {
        GJBaseGameLayer::handleButton(down, button, playerOne);
        if (staticRenderer.ownsLayer(this)) staticRenderer.onEffectUpdate(m_effectManager);
    }
};

class $modify(GpuEffectUpdates, GJEffectManager) {
    void updateEffects(float dt) {
        staticRenderer.onEffectUpdate(this);
        GJEffectManager::updateEffects(dt);
    }
};

bool gdopti::gpu::setUiPivotHook(bool enabled) {
    if (!uiPivotHook) return !enabled;
    if (uiPivotHook->isEnabled() == enabled) return true;
    const auto result = enabled ? uiPivotHook->enable() : uiPivotHook->disable();
    if (!result.isOk()) log::warn("Could not toggle the UI group pivot callback");
    return result.isOk();
}

class $modify(GpuUiPivot, GJBaseGameLayer) {
    static void onModify(auto& self) {
        for (auto& [name, hook] : self.m_hooks) {
            hook->setAutoEnable(false);
            uiPivotHook = hook.get();
        }
    }

    GameObject* tryGetMainObject(int group) {
        if (staticRenderer.detachedMultiTarget(this, group) && !tryGetGroupParent(group)) return nullptr;
        return GJBaseGameLayer::tryGetMainObject(group);
    }
};

static bool directAreaCandidate(bool targetGroups, CCArray* objects) {
    return !targetGroups && objects && objects->data && objects->data->num > 32;
}

class $modify(GpuArea, GJBaseGameLayer) {
    void processAreaEffects(std::vector<EnterEffectInstance>* effects, GJAreaActionType type, float dt,
                            bool visibleFrame) {
        if (openingPass && openingPass->layer == this && type == GJAreaActionType::Tint)
            openingPass->tints.clear();
        staticRenderer.beginArea(this, type);
        const bool collect = type == GJAreaActionType::Tint && this == tintTargets.owner &&
            effects && effects->size() > 1 && !tintTargets.collecting;
        const bool previous = std::exchange(tintTargets.collecting, collect);
        GJBaseGameLayer::processAreaEffects(effects, type, dt, visibleFrame);
        if (collect) tintTargets.finish();
        tintTargets.collecting = previous;
        if (type == GJAreaActionType::Move) staticRenderer.finishAreaGeometry(this, visibleFrame);
        if (type == GJAreaActionType::Fade) staticRenderer.onAreaFade(this, *effects);
    }

    void processAreaMoveGroupAction(CCArray* objects, EnterEffectInstance* instance, CCPoint center,
                                    int outerMin, int outerMax, int middleMin, int middleMax, int start,
                                    bool targetGroups, bool reset) {
        if (targetGroups && gdopti::replayLinkedMove(this, objects, instance, center,
                {outerMin, outerMax, middleMin, middleMax}, start, reset)) return;
        staticRenderer.onArea(this, *instance, center, GJAreaActionType::Move, targetGroups,
                              std::array{outerMin, middleMin, outerMax, middleMax});
        if (directAreaCandidate(targetGroups, objects) &&
            gdopti::fastDirectArea(this, objects, instance, center, GJAreaActionType::Move,
                                   {outerMin, outerMax, middleMin, middleMax}, start, reset)) return;
        GJBaseGameLayer::processAreaMoveGroupAction(objects, instance, center, outerMin, outerMax,
                                                   middleMin, middleMax, start, targetGroups, reset);
    }

    void processAreaRotateGroupAction(CCArray* objects, EnterEffectInstance* instance, CCPoint center,
                                      int outerMin, int outerMax, int middleMin, int middleMax, int start,
                                      bool targetGroups, bool reset) {
        staticRenderer.onArea(this, *instance, center, GJAreaActionType::Rotate, targetGroups,
                              std::array{outerMin, middleMin, outerMax, middleMax});
        if (directAreaCandidate(targetGroups, objects) &&
            gdopti::fastDirectArea(this, objects, instance, center, GJAreaActionType::Rotate,
                                   {outerMin, outerMax, middleMin, middleMax}, start, reset)) return;
        GJBaseGameLayer::processAreaRotateGroupAction(objects, instance, center, outerMin, outerMax,
                                                     middleMin, middleMax, start, targetGroups, reset);
    }

    void processAreaTransformGroupAction(CCArray* objects, EnterEffectInstance* instance, CCPoint center,
                                         int outerMin, int outerMax, int middleMin, int middleMax, int start,
                                         bool targetGroups, bool reset) {
        staticRenderer.onArea(this, *instance, center, GJAreaActionType::Scale, targetGroups,
                              std::array{outerMin, middleMin, outerMax, middleMax});
        if (directAreaCandidate(targetGroups, objects) &&
            gdopti::fastDirectArea(this, objects, instance, center, GJAreaActionType::Scale,
                                   {outerMin, outerMax, middleMin, middleMax}, start, reset)) return;
        GJBaseGameLayer::processAreaTransformGroupAction(objects, instance, center, outerMin, outerMax,
                                                        middleMin, middleMax, start, targetGroups, reset);
    }

    void processAreaTintGroupAction(CCArray* objects, EnterEffectInstance* instance, CCPoint position,
                                    bool targetGroups) {
        if (!targetGroups && openingPass && openingPass->layer == this)
            openingPass->tints.push_back({*instance, position});
        if (targetGroups) staticRenderer.onLinkedVisual(this, *instance, position, GJAreaActionType::Tint);
        else staticRenderer.onArea(this, *instance, position, GJAreaActionType::Tint, false);
        if (!targetGroups) {
            objects = tintTargets.select(this, objects);
            if (objects == tintTargets.view.data() && gdopti::fastActiveTint(this, objects, instance, position)) return;
        }
        GJBaseGameLayer::processAreaTintGroupAction(objects, instance, position, targetGroups);
    }
};

class $modify(GpuBatchDrawHook, cocos2d::CCSpriteBatchNode) {
    void addChild(CCNode* child, int zOrder, int tag) {
        if (staticRenderer.suppressNativeAtlasAttachment(child)) return;
        CCSpriteBatchNode::addChild(child, zOrder, tag);
    }

    void visit() {
        if (auto* atlas = getTextureAtlas(); atlas && atlas->getTotalQuads() == 0) {
            if (auto* gpu = gdopti::gpu::activeRenderer()) {
                using Visit = gdopti::gpu::GpuStaticRenderer::EmptyAtlasVisit;
                const auto visit = gpu->emptyAtlasVisit(this);
                if (visit == Visit::replay) {

                    return CCNode::visit();
                }
                if (visit == Visit::skip) return;
            }
        }
        CCSpriteBatchNode::visit();
    }

    void draw() {
        if (auto* gpu = gdopti::gpu::activeRenderer()) {
            if (gpu->drawInterleaved(this)) return;
            gdopti::gpu::GpuStageTimer stage(gpu->stageProfile(), gdopti::gpu::GpuStage::nativeAtlasDraw);
            return CCSpriteBatchNode::draw();
        }
        CCSpriteBatchNode::draw();
    }
};

#ifdef GEODE_IS_WINDOWS
namespace {
constexpr uintptr_t kSerializeCheckpointOffset = 0x5302f0;
thread_local bool inSerializeCheckpoint = false;

std::string serializeCheckpointHook(CheckpointObject* checkpoint) {
    if (!inSerializeCheckpoint) {
        inSerializeCheckpoint = true;
        if (auto* layer = PlayLayer::get()) {
            staticRenderer.populateSerializedCheckpoint(layer, checkpoint);
        }
        auto result = ::serializeCheckpoint(checkpoint);
        inSerializeCheckpoint = false;
        return result;
    }
    return ::serializeCheckpoint(checkpoint);
}
}
#endif

$execute {
    GameEvent(GameEventType::Exiting).listen([] { staticRenderer.reportHeldFrames(); }).leak();
#ifdef GEODE_IS_WINDOWS

    constexpr std::array<uint8_t, 12> kPrologue{
        0x48, 0x8b, 0xc4, 0x48, 0x89, 0x58, 0x18, 0x48, 0x89, 0x70, 0x20, 0x55
    };
    const auto* addr = reinterpret_cast<const uint8_t*>(geode::base::get() + kSerializeCheckpointOffset);
    if (std::ranges::equal(kPrologue, std::span(addr, kPrologue.size()))) {
        if (auto hook = Mod::get()->hook(
                const_cast<uint8_t*>(addr), &serializeCheckpointHook,
                "serializeCheckpoint", tulip::hook::TulipConvention::Cdecl);
            hook.isErr()) {
            log::warn("Could not hook serializeCheckpoint: {}", hook.unwrapErr());
        }
    } else {
        log::warn("Skipping serializeCheckpoint hook: unexpected prologue at 0x{:x}", kSerializeCheckpointOffset);
    }
#endif
}
#endif
