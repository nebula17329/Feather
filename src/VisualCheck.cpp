#include "AreaTintOptimization.hpp"
#include "Benchmark.hpp"
#include "LevelQoL.hpp"
#include "PlayLayerLifecycle.hpp"
#include "gpu/ParticleBatch.hpp"
#include "VisualCheck.hpp"
#include "gpu/GpuStaticRenderer.hpp"
#include "gpu/LivePixelDiff.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/GameLevelOptionsLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/ui/Button.hpp>
#include <Geode/binding/CheckpointObject.hpp>
#include <Geode/binding/CCAnimatedSprite.hpp>
#include <Geode/binding/CCPartAnimSprite.hpp>
#include <Geode/binding/OBB2D.hpp>
#include <Geode/binding/PlayerObject.hpp>
#include <Geode/binding/ShaderLayer.hpp>
#include <Geode/cocos/platform/CCGL.h>
#include <Geode/modify/AnimatedGameObject.hpp>
#include <Geode/modify/CCDirector.hpp>
#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/CCLightning.hpp>
#include <Geode/modify/CCParticleBatchNode.hpp>
#include <Geode/modify/CCParticleSystem.hpp>
#include <Geode/modify/CCParticleSystemQuad.hpp>
#include <Geode/modify/CCTextureCache.hpp>
#include <Geode/modify/FMODAudioEngine.hpp>
#include <Geode/modify/EnhancedGameObject.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <utility>
#include <vector>

using namespace geode::prelude;

namespace {
unsigned readSecond(const char* flag) {
    const auto argument = Mod::get()->getLaunchArgument(flag);
    if (!argument) return 0u;
    unsigned value = 0;
    const auto end = argument->data() + argument->size();
    const auto [next, error] = std::from_chars(argument->data(), end, value);
    return error == std::errc{} && next == end ? value : 0u;
}

unsigned captureSecond() {
    static const unsigned second = readSecond("snapshot-second");
    return second;
}

unsigned practiceCheckpointSecond() {
    static const unsigned second = readSecond("snapshot-practice-checkpoint");
    return second;
}

unsigned diffPracticeWindow() {
    static const unsigned seconds = readSecond("diff-practice-window");
    return seconds;
}

unsigned diffPracticeRepeats() {
    static const unsigned repeats = std::max(1u, readSecond("diff-practice-repeats"));
    return repeats;
}

bool diffPracticeAuto() {
    static const bool enabled = Mod::get()->getLaunchFlag("diff-practice-auto");
    return enabled;
}

unsigned diffPracticeSpill() {
    static const unsigned count = std::min(5u, readSecond("diff-practice-spill"));
    return count;
}

CheckpointObject* practiceCheckpoint = nullptr;
unsigned diffPracticeRestores = 0;
unsigned diffPracticeLaterCheckpoints = 0;
bool restoredPracticeCheckpoint = false;
bool discardedLaterCheckpoint = false;
bool practiceCheckpointQueued = false;
bool autoPracticeStarted = false;
double autoCheckpointStoredTime = -1.0;
double restoredCheckpointTime = -1.0;
std::map<std::pair<int, int>, unsigned> animateCalls;

unsigned gameplayCaptureEvent() {
    static const unsigned event = readSecond("snapshot-gameplay-event");
    return event;
}

bool gameplayAudit() {
    static const bool enabled = Mod::get()->getLaunchFlag("snapshot-gameplay-audit") || gameplayCaptureEvent();
    return enabled;
}

int gameplayEventAttempt = 0;

bool isBoundsFixtureTarget(const GameObject* obj) {
    if (!obj || obj->m_objectID != 211 || !obj->m_groups || obj->m_groupCount > obj->m_groups->size()) return false;
    const auto end = obj->m_groups->begin() + obj->m_groupCount;
    return std::find(obj->m_groups->begin(), end, 74) != end;
}

void reportPracticeBounds(PlayLayer* layer, std::string_view event) {
    if (!Mod::get()->getLaunchFlag("snapshot-scale-native-bounds")) return;
    size_t resolved = 0;
    for (auto* obj : CCArrayExt<GameObject*>(layer->m_objects)) {
        if (isBoundsFixtureTarget(obj) && obj->m_customBoxOffset != CCPoint{} && !obj->m_boxOffsetCalculated)
            ++resolved;
    }
    const auto* gpu = gdopti::gpu::activeRenderer();
    log::info("Visual practice bounds {} with {} pending GPU handoffs and {} resolved offsets",
              event, gpu ? gpu->pendingBoundsCount() : 0, resolved);
}

void recordPracticePlacement(PlayLayer* layer, CheckpointObject* checkpoint) {
    if (!checkpoint) return;
    practiceCheckpoint = checkpoint;
    log::info("Visual practice checkpoint placed at {:.6f} s on attempt {}", layer->m_gameState.m_levelTime,
              layer->m_attempts);
    reportPracticeBounds(layer, "placed");
}

float capturePercent() {
    static const float percent = [] {
        const auto argument = Mod::get()->getLaunchArgument("snapshot-percent");
        if (!argument) return 0.0f;
        float value = 0.0f;
        const auto end = argument->data() + argument->size();
        const auto [next, error] = std::from_chars(argument->data(), end, value);
        return error == std::errc{} && next == end && value > 0.0f && value <= 100.0f ? value : 0.0f;
    }();
    return percent;
}

bool reachedCheckpoint(PlayLayer* layer) {
    if (practiceCheckpointSecond() && !restoredPracticeCheckpoint) return false;
    if (visualCheck::afterRestart() && layer->m_attempts < 2) return false;
    if (gameplayCaptureEvent()) return gameplayEventAttempt == layer->m_attempts;
    if (const float percent = capturePercent(); percent > 0.0f) {
        return layer->getCurrentPercent() >= percent;
    }
    return layer->m_gameState.m_levelTime >= captureSecond();
}

bool captured = false;

bool fixedAudio() {
    static const bool enabled = Mod::get()->getLaunchFlag("snapshot-fixed-audio");
    return enabled;
}

bool pausedSnapshot() {
    static const bool enabled = Mod::get()->getLaunchFlag("snapshot-pause");
    return enabled;
}

bool levelOptionsSnapshot() {
    static const bool enabled = Mod::get()->getLaunchFlag("snapshot-level-options");
    return enabled;
}

void setFixedAudio(FMODAudioEngine* audio) {
    if (!audio) return;
    audio->m_pulse1 = 1.0f;
    audio->m_pulse2 = 1.0f;
    audio->m_pulse3 = 1.0f;
    audio->m_musicVisualizerPeak = 0.0f;
    audio->m_musicVisualizerVolume = 0.0f;
    audio->m_sfxVisualizerPeak = 0.0f;
    audio->m_sfxVisualizerVolume = 0.0f;
}

uint64_t* pairedParticleSeed() {

    auto* cocos = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"libcocos2d.dll"));
    constexpr std::array<uint8_t, 11> seedRead{0x4c, 0x69, 0x05, 0x2a, 0xa2, 0x14, 0x00, 0xfd, 0x43, 0x03, 0x00};
    if (!cocos || !std::equal(seedRead.begin(), seedRead.end(), cocos + 0x68223)) {
        log::warn("Paired visual comparison could not seed the Cocos particle generator");
        return nullptr;
    }
    return reinterpret_cast<uint64_t*>(cocos + 0x1b2458);
}

void requireCapture(auto& modification, bool enabled = true) {
    if (enabled && (captureSecond() || capturePercent()) && Mod::get()->hasLaunchArgument("level")) return;
    for (auto& [name, hook] : modification.m_hooks) hook->setAutoEnable(false);
}

bool saveFrame(double time) {
    std::array<GLint, 4> viewport{};
    glGetIntegerv(GL_VIEWPORT, viewport.data());
    const auto [x, y, width, height] = viewport;
    if (width <= 0 || height <= 0) return false;

    const auto stride = static_cast<size_t>(width) * 3;
    std::vector<char> pixels(stride * static_cast<size_t>(height));
    GLint alignment = 0;
    GLint readBuffer = 0;
    glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
    glGetIntegerv(GL_READ_BUFFER, &readBuffer);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadBuffer(GL_BACK);
    glReadPixels(x, y, width, height, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
    glReadBuffer(static_cast<GLenum>(readBuffer));
    glPixelStorei(GL_PACK_ALIGNMENT, alignment);

    const auto folder = std::filesystem::path(Mod::get()->getSaveDir().native()) / "visual-checks";
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    if (error) return false;

    const auto filename = fmt::format("{}.ppm", GetCurrentProcessId());
    std::ofstream output(folder / filename, std::ios::binary);
    output << "P6\n" << width << ' ' << height << "\n255\n";
    for (size_t row = static_cast<size_t>(height); row > 0; --row) {
        output.write(pixels.data() + (row - 1) * stride, static_cast<std::streamsize>(stride));
    }
    output.close();
    if (!output) return false;
    log::info("Saved visual check {} at level time {:.6f} ({}x{})", filename, time, width, height);
    return true;
}

void reportBoundsFixture(PlayLayer* layer) {
    const auto* renderer = gdopti::gpu::activeRenderer();
    const auto gpuActivity = renderer ? renderer->readBoundsFixtureActivity()
        : std::unordered_map<uint32_t, gdopti::gpu::BoundsFixtureActivity>{};
    const bool traceBounds = Mod::get()->getLaunchFlag("snapshot-trace-native-bounds");
    size_t targets = 0;
    size_t shifted = 0;
    size_t oriented = 0;
    size_t active = 0;
    size_t promoted = 0;
    uint64_t boundsHash = 0xcbf29ce484222325;
    uint64_t activityHash = 0xcbf29ce484222325;
    for (auto* obj : CCArrayExt<GameObject*>(layer->m_objects)) {
        if (!isBoundsFixtureTarget(obj)) continue;
        ++targets;
        const auto id = static_cast<uint32_t>(obj->m_uniqueID);
        const auto gpuObject = gpuActivity.find(id);
        const bool promotedObject = gpuObject != gpuActivity.end();
        const bool activated = promotedObject ? gpuObject->second.active : obj->m_isActivated;
        const auto rect = promotedObject ? gpuObject->second.rectangle : obj->getObjectRect();
        if (traceBounds) {
            log::info("Bounds target {} {} active={} rect=({:.6f},{:.6f},{:.6f},{:.6f})", id,
                promotedObject ? "gpu" : "gd", activated, rect.origin.x, rect.origin.y, rect.size.width, rect.size.height);
        }
        active += activated;
        activityHash = (activityHash ^ (static_cast<uint64_t>(id) * 2u + activated)) * 0x100000001b3;
        if (promotedObject) {
            ++promoted;
            continue;
        }
        const auto position = obj->getRealPosition();
        const auto offset = obj->getBoxOffset();
        if ((offset.x != 0.0f || offset.y != 0.0f) &&
            (std::abs(rect.getMidX() - position.x) > 0.01f || std::abs(rect.getMidY() - position.y) > 0.01f)) ++shifted;
        if (obj->m_shouldUseOuterOb && obj->m_orientedBox) {
            const auto ob = obj->m_orientedBox->getBoundingRect();
            if (rect.equals(ob)) ++oriented;
        }
        for (const float value : {rect.origin.x, rect.origin.y, rect.size.width, rect.size.height}) {
            boundsHash = (boundsHash ^ std::bit_cast<uint32_t>(value)) * 0x100000001b3;
        }
    }
    log::info("Visual bounds fixture: targets={} shifted={} oriented={} active={} fingerprint={:016x}",
              targets, shifted, oriented, active, boundsHash);
    log::info("Visual bounds activity: promoted={} fingerprint={:016x}", promoted, activityHash);
}

void reportSceneState(PlayLayer* layer) {
    if (!layer->m_objects) return;
    if (Mod::get()->getLaunchFlag("snapshot-scale-native-bounds")) reportBoundsFixture(layer);
    const bool auditAnimate = Mod::get()->getLaunchFlag("snapshot-animate-state");
    const bool auditGameplay = gameplayAudit();
    if (auditGameplay && layer->m_player1) {
        const auto position = layer->m_player1->getPosition();
        log::info("Visual gameplay player at ({:.6f}, {:.6f})", position.x, position.y);
    }
    std::array<bool, 2> animationReported{};
    unsigned triggeredAnimations = 0;
    uint64_t idlePartHash = 0xcbf29ce484222325;
    unsigned idleParts = 0;
    uint64_t transformHash = 0xcbf29ce484222325;
    for (auto* object : CCArrayExt<GameObject*>(layer->m_objects)) {
        if (auditGameplay && (object->m_objectType == GameObjectType::AnimatedHazard ||
            (object->m_objectType == GameObjectType::Hazard && object->getHasRotateAction())) && object->getParent()) {
            const float rotation = object->m_classType == GameObjectClassType::Enhanced
                ? static_cast<EnhancedGameObject*>(object)->m_rotationAngle : object->getRotationX();
            log::info("Visual gameplay hazard {} at x={:.6f} rotation={:.6f}", object->m_objectID,
                      object->getPositionX(), rotation);
        }
        if (auditAnimate && object->m_classType == GameObjectClassType::Enhanced) {
            auto* enhanced = static_cast<EnhancedGameObject*>(object);
            triggeredAnimations += enhanced->m_animateOnTrigger && enhanced->m_animationTriggered;
        }
        if (auditAnimate && (object->m_objectID == 1327 || object->m_objectID == 1584) &&
            object->m_classType == GameObjectClassType::Animated) {
            auto* animated = static_cast<AnimatedGameObject*>(object);
            if (object->m_objectID == 1327 && animated->m_animatedSprite) {
                auto* parts = animated->m_animatedSprite->m_paSprite;
                auto* children = parts ? parts->getChildren() : nullptr;
                if (children) {
                    for (auto* node : CCArrayExt<CCNode*>(children)) {
                        auto* part = typeinfo_cast<CCSprite*>(node);
                        if (!part) continue;
                        const auto& rect = part->getTextureRect();
                        const auto& position = part->getPosition();
                        for (float value : {part->getScaleX(), part->getScaleY(), part->getRotationX(), part->getRotationY(),
                                            position.x, position.y, rect.origin.x, rect.origin.y,
                                            rect.size.width, rect.size.height}) {
                            idlePartHash = (idlePartHash ^ std::bit_cast<uint32_t>(value)) * 0x100000001b3;
                        }
                        ++idleParts;
                    }
                }
            }
            auto& reported = animationReported[object->m_objectID == 1584];
            if (!reported) {
                log::info("Visual Animate sprite {}: id={} playing={} name={}", object->m_objectID,
                          animated->m_animationID, animated->m_playingAnimation, animated->m_currentAnimation);
                reported = true;
            }
        }
        const std::array<uint64_t, 8> fields = {
            static_cast<uint64_t>(object->m_objectID),
            std::bit_cast<uint64_t>(object->m_positionX),
            std::bit_cast<uint64_t>(object->m_positionY),
            std::bit_cast<uint32_t>(object->getRotationX()),
            std::bit_cast<uint32_t>(object->getRotationY()),
            std::bit_cast<uint32_t>(object->getScaleX()),
            std::bit_cast<uint32_t>(object->getScaleY()),
            static_cast<uint64_t>(object->m_isInvisible),
        };
        for (uint64_t field : fields) transformHash = (transformHash ^ field) * 0x100000001b3;
    }
    log::info("Visual check object transform fingerprint: {:016x} ({} objects)",
              transformHash, layer->m_objects->count());
    if (auditAnimate) {
        log::info("Visual Animate triggered Enhanced sprites: {}", triggeredAnimations);
        log::info("Visual Animate idle parts: {} tracked, fingerprint={:016x}", idleParts, idlePartHash);
        for (const auto& [key, calls] : animateCalls) {
            log::info("Visual Animate dispatch: sprite={} id={} calls={}", key.first, key.second, calls);
        }
    }
    if (Mod::get()->getLaunchFlag("snapshot-fixed-shake-rng")) {
        const auto& state = layer->m_gameState;
        log::info("Visual check camera shake: enabled={} x={:.9f} y={:.9f}",
                  state.m_cameraShakeEnabled, state.m_cameraShakeOffset.x, state.m_cameraShakeOffset.y);
    }
    if (auto* audio = FMODAudioEngine::get()) {
        log::info("Visual check music intensity: {:.6f}, {:.6f}, {:.6f}, {:.6f}",
                  audio->m_pulse1, audio->m_pulse2, audio->m_pulse3, audio->m_musicVisualizerPeak);
    }
    if (auto* gpu = gdopti::gpu::activeRenderer()) {
        gpu->dumpDiagnostics();
    }
    gdopti::reportStandaloneDraws();
    gdopti::gpu::reportParticleDraws();
    gdopti::logAreaTintCache();
    if (const auto* shader = layer->m_shaderLayer; shader && shader->m_state.m_usesShaders) {
        const auto& state = shader->m_state;
        log::info("Visual check shader time {:.9f}, previous {:.9f}, start {:.9f}, chromatic glitch {:.9f}",
                  state.m_time, state.m_prevTime, state.m_startTime, state.m_cGTime);
    }
}
}

bool visualCheck::afterRestart() {
    static const bool enabled = Mod::get()->getLaunchFlag("snapshot-after-restart") &&
        (captureSecond() || capturePercent());
    return enabled;
}

bool visualCheck::stockComparisonReady(PlayLayer* layer) {
    static const bool enabled = Mod::get()->getLaunchFlag("snapshot-check-stock");
    return enabled && (captureSecond() || capturePercent()) && reachedCheckpoint(layer);
}

unsigned visualCheck::practiceDiffSecond() {
    static const unsigned second = readSecond("diff-practice-checkpoint");
    return second;
}

void visualCheck::prepare() {
    if (gdopti::gpu::pairedDiffRequested()) {
        std::srand(53146);
        setFixedAudio(FMODAudioEngine::get());
        if (!gdopti::gpu::detachedDiffRequested()) GameToolbox::fast_srand(53146);
    }
    if (!captureSecond() && !capturePercent()) return;
    if (!Mod::get()->getLaunchFlag("snapshot-unseeded-rng")) std::srand(53146);
    CCDirector::get()->setDisplayStats(false);
    if (fixedAudio()) setFixedAudio(FMODAudioEngine::get());
}

class $modify(VisualCheckAudio, FMODAudioEngine) {
    static void onModify(auto& self) {
        if (!gdopti::gpu::pairedDiffRequested()) requireCapture(self, fixedAudio());
    }

    void update(float dt) {
        FMODAudioEngine::update(dt);
        if (benchmark::fullRun()) setFixedAudio(this);
    }
};

class $modify(VisualCheckAnimation, EnhancedGameObject) {
    static void onModify(auto& self) {
        if (!gdopti::gpu::pairedDiffRequested())
            requireCapture(self, Mod::get()->getLaunchFlag("snapshot-fixed-animation-rng"));
    }

    void updateSyncedAnimation(float totalTime, int frameIndex) {
        const bool fixedFrame = m_singleFrame > 0 && !m_animationOffset && !m_animateOnTrigger &&
            !m_usesSpecialAnimation;
        if (benchmark::fullRun() && !fixedFrame) {

            const auto seed = static_cast<uint32_t>(m_uniqueID) * 0x9e3779b9u;
            std::srand(seed);
        }
        EnhancedGameObject::updateSyncedAnimation(totalTime, frameIndex);
    }
};

class $modify(VisualCheckAnimatedObject, AnimatedGameObject) {
    static void onModify(auto& self) {
        if (!gdopti::gpu::pairedDiffRequested())
            requireCapture(self, Mod::get()->getLaunchFlag("snapshot-fixed-animation-rng"));
    }

    void updateObjectAnimation() {
        if (benchmark::fullRun()) {

            std::srand(static_cast<uint32_t>(m_uniqueID) * 0x9e3779b9u);
        }
        AnimatedGameObject::updateObjectAnimation();
    }
};

class $modify(DetachedDiffPickupAnimation, GameObject) {
    static void onModify(auto& self) {
        if (gdopti::gpu::detachedDiffRequested()) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void playPickupAnimation(CCSprite* target, float xOffset, float yOffset, float controlY1, float controlY2,
                             float endY, float duration, float fadeDelay, float fadeDuration, bool rotate,
                             float randomX, float randomY) {
        if (benchmark::fullRun() && m_objectID == 1275) {

            const auto seed = static_cast<uint32_t>(m_uniqueID) * 0x9e3779b9u;
            randomX = (static_cast<float>(seed & 32767u) / 32767.0f) * 2.0f - 1.0f;
            randomY = static_cast<float>(seed >> 17u) / 32767.0f;
        }
        GameObject::playPickupAnimation(target, xOffset, yOffset, controlY1, controlY2, endY, duration,
                                        fadeDelay, fadeDuration, rotate, randomX, randomY);
    }
};

class $modify(DetachedDiffLightning, CCLightning) {
    static void onModify(auto& self) {
        if (gdopti::gpu::detachedDiffRequested()) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void draw() {

        if (!benchmark::fullRun()) CCLightning::draw();
    }
};

class $modify(VisualCheckAnimateDispatch, AnimatedGameObject) {
    static void onModify(auto& self) {
        requireCapture(self, Mod::get()->getLaunchFlag("snapshot-animate-state"));
    }

    void playAnimation(int type) {
        if (benchmark::fullRun()) ++animateCalls[{m_objectID, type}];
        AnimatedGameObject::playAnimation(type);
    }
};

class $modify(VisualCheckShake, GJBaseGameLayer) {
    static void onModify(auto& self) {
        if (!gdopti::gpu::pairedDiffRequested())
            requireCapture(self, Mod::get()->getLaunchFlag("snapshot-fixed-shake-rng"));
    }

    void updateCamera(float dt) {
        if (benchmark::fullRun() && m_gameState.m_cameraShakeEnabled) {

            const auto tick = static_cast<uint32_t>(std::llround(m_gameState.m_levelTime * 240.0));
            std::srand(tick * 0x9e3779b9u + 53146u);
        }
        GJBaseGameLayer::updateCamera(dt);
    }
};

class $modify(PairedParticleInputs, CCParticleSystem) {
    static void onModify(auto& self) {
        if (gdopti::gpu::pairedDiffRequested() && !gdopti::gpu::detachedDiffRequested()) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void resetSystem() {
        CCParticleSystem::resetSystem();
        if (benchmark::fullRun() && Mod::get()->getLaunchFlag("diff-fixed-level-rng")) {

            m_fEmitCounter = 0.0f;
        }
    }

    void initParticle(tCCParticle* particle) {
        static auto* seed = pairedParticleSeed();
        if (!seed || !benchmark::fullRun()) return CCParticleSystem::initParticle(particle);

        const auto position = std::bit_cast<uint32_t>(m_tSourcePosition.x) ^
            std::rotl(std::bit_cast<uint32_t>(m_tSourcePosition.y), 13);
        const auto sample = (static_cast<uint64_t>(std::bit_cast<uint32_t>(m_fElapsed)) << 32) | position;
        const auto previous = std::exchange(*seed, sample ^ (53146ull + 0x9e3779b97f4a7c15ull * m_uParticleCount));
        CCParticleSystem::initParticle(particle);
        *seed = previous;
    }
};

class $modify(PairedTextureLoads, CCTextureCache) {
    static void onModify(auto& self) {
        if (gdopti::gpu::pairedDiffRequested()) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void addImageAsync(const char* path, CCObject* target, SEL_MenuHandler selector, int priority,
                       CCTexture2DPixelFormat format) {
        if (benchmark::fullRun() && path) {

            const auto previous = CCTexture2D::defaultAlphaPixelFormat();
            CCTexture2D::setDefaultAlphaPixelFormat(format);
            (void)addImage(path, false);
            CCTexture2D::setDefaultAlphaPixelFormat(previous);
        }
        CCTextureCache::addImageAsync(path, target, selector, priority, format);
    }
};

class $modify(PairedLevelInputs, GJBaseGameLayer) {
    static void onModify(auto& self) {
        if ((gdopti::gpu::pairedDiffRequested() || Mod::get()->getLaunchFlag("sweep-input")) &&
            Mod::get()->getLaunchFlag("diff-fixed-level-rng")) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void update(float dt) {
        if (benchmark::fullRun() && static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this) {

            const auto seed = 53146u + 0x9e3779b9u * static_cast<uint32_t>(m_gameState.m_currentProgress);
            std::srand(seed);
            GameToolbox::fast_srand(seed);
        }
        GJBaseGameLayer::update(dt);
    }
};

class $modify(VisualCheckGameplayEvent, GJBaseGameLayer) {
    static void onModify(auto& self) { requireCapture(self, gameplayAudit()); }

    void gameEventTriggered(GJGameEvent event, int material, int playerID) {
        GJBaseGameLayer::gameEventTriggered(event, material, playerID);
        if (!benchmark::fullRun()) return;
        if (auto* layer = PlayLayer::get(); static_cast<GJBaseGameLayer*>(layer) == this) {
            const auto id = static_cast<unsigned>(event);
            if (id == gameplayCaptureEvent()) gameplayEventAttempt = layer->m_attempts;
            if (id == gameplayCaptureEvent() || event == GJGameEvent::PadActivated ||
                event == GJGameEvent::OrbActivated || event == GJGameEvent::PortalMiniScale ||
                event == GJGameEvent::PortalNormalScale || event == GJGameEvent::UserCoin ||
                event == GJGameEvent::PickupItem || event == GJGameEvent::DestroyBlock) {
                log::info("Visual gameplay event {} at {:.9f} s on attempt {}", id, m_gameState.m_levelTime,
                          layer->m_attempts);
            }
        }
    }
};

class $modify(VisualCheckPractice, PlayLayer) {
    static void onModify(auto& self) {
        if (!visualCheck::practiceDiffSecond()) requireCapture(self, practiceCheckpointSecond() != 0);
    }

    void storeCheckpoint(CheckpointObject* checkpoint) {
        PlayLayer::storeCheckpoint(checkpoint);
        if ((practiceCheckpointQueued || (autoPracticeStarted && diffPracticeAuto())) &&
            !practiceCheckpoint && getLastCheckpoint() == checkpoint) {
            recordPracticePlacement(this, checkpoint);
            autoCheckpointStoredTime = m_gameState.m_levelTime;
        }
    }

    void loadFromCheckpoint(CheckpointObject* checkpoint) {
        PlayLayer::loadFromCheckpoint(checkpoint);
        if (checkpoint && checkpoint == practiceCheckpoint) {
            restoredPracticeCheckpoint = true;
            diffPracticeLaterCheckpoints = 0;
            restoredCheckpointTime = m_gameState.m_levelTime;
            log::info("Visual practice checkpoint restored at {:.6f} s on attempt {}", m_gameState.m_levelTime, m_attempts);
            if (visualCheck::practiceDiffSecond()) ++diffPracticeRestores;
            reportPracticeBounds(this, "restored");
        }
    }
};

class $modify(DiffPracticeDirector, CCDirector) {
    static void onModify(auto& self) {
        if (visualCheck::practiceDiffSecond() || readSecond("bench-reset-second") ||
            ((gdopti::gpu::pairedDiffRequested() || Mod::get()->getLaunchFlag("sweep-input")) &&
             readSecond("diff-restart-second"))) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void drawScene() {
        if (auto* layer = PlayLayer::get(); layer && benchmark::fullRun()) {
            const auto time = layer->m_gameState.m_levelTime;
            static const auto retry = readSecond("diff-restart-second");
            if (retry && (gdopti::gpu::pairedDiffRequested() || Mod::get()->getLaunchFlag("sweep-input"))) {
                if (layer->m_attempts == 1 && time >= retry) {
                    log::info("Live Pixel Diff restart at {:.6f} s", time);
                    layer->resetLevelFromStart();
                }
                return CCDirector::drawScene();
            }
            static const auto resetSecond = readSecond("bench-reset-second");
            if (resetSecond) {
                static const auto resetCount = readSecond("bench-reset-count");
                if (time >= resetSecond && (!resetCount || static_cast<unsigned>(layer->m_attempts) <= resetCount)) {
                    log::info("Benchmark timed reset at {:.9f} s", time);
                    layer->resetLevel();
                }
                return CCDirector::drawScene();
            }
            const auto checkpointTime = visualCheck::practiceDiffSecond();
            if (!practiceCheckpoint && time >= checkpointTime) {
                if (diffPracticeAuto()) {
                    if (!autoPracticeStarted) {
                        autoPracticeStarted = true;
                        GameManager::sharedState()->setGameVariable("0027", true);
                        layer->togglePracticeMode(true);
                        layer->removeAllCheckpoints();
                        if (layer->m_player1) layer->m_player1->removePendingCheckpoint();
                        if (layer->m_player2) layer->m_player2->removePendingCheckpoint();
                        log::info("Live Pixel Diff waiting for automatic practice checkpoint from {:.6f} s", time);
                    }
                } else {
                    layer->togglePracticeMode(true);
                    layer->removeAllCheckpoints();
                    recordPracticePlacement(layer, layer->markCheckpoint());
                    autoCheckpointStoredTime = time;
                    if (!practiceCheckpoint || layer->getLastCheckpoint() != practiceCheckpoint) {
                        log::error("Live Pixel Diff could not place its practice checkpoint");
                        benchmark::fullRunFinished(layer->m_level->m_levelName, "checkpoint placement failed");
                    }
                }
            } else if (practiceCheckpoint && diffPracticeRestores < diffPracticeRepeats() &&
                       diffPracticeLaterCheckpoints < diffPracticeSpill() && autoCheckpointStoredTime >= 0.0 &&
                       time >= autoCheckpointStoredTime + 0.5 * (diffPracticeLaterCheckpoints + 1)) {
                auto* later = layer->markCheckpoint();
                if (!later || layer->getLastCheckpoint() != later) {
                    log::error("Live Pixel Diff could not place a later practice checkpoint");
                    benchmark::fullRunFinished(layer->m_level->m_levelName, "checkpoint placement failed");
                } else {
                    ++diffPracticeLaterCheckpoints;
                    log::info("Live Pixel Diff later practice checkpoint {} placed at {:.9f} s",
                              diffPracticeLaterCheckpoints, time);
                }
            } else if (practiceCheckpoint && diffPracticeRestores < diffPracticeRepeats() &&
                       autoCheckpointStoredTime >= 0.0 && time >= autoCheckpointStoredTime + 3.0) {
                auto* checkpoints = layer->m_checkpointArray;
                if (checkpoints && checkpoints->containsObject(practiceCheckpoint)) {
                    for (auto remaining = checkpoints->count(); remaining && layer->getLastCheckpoint() != practiceCheckpoint; --remaining) {
                        layer->removeCheckpoint(false);
                    }
                }
                if (layer->getLastCheckpoint() != practiceCheckpoint) {
                    log::error("Live Pixel Diff selected practice checkpoint is no longer available");
                    benchmark::fullRunFinished(layer->m_level->m_levelName, "checkpoint selection failed");
                } else {
                    static const bool death = (gdopti::gpu::detachedDiffRequested() ||
                        Mod::get()->getLaunchFlag("sweep-input")) &&
                        Mod::get()->getLaunchFlag("diff-practice-death");
                    if (death) {
                        if (layer->m_player1 && !layer->m_player1->m_isDead) {

                            const auto seed = 53146u + 0x9e3779b9u * static_cast<uint32_t>(layer->m_gameState.m_currentProgress);
                            std::srand(seed);
                            GameToolbox::fast_srand(seed);
                            layer->destroyPlayer(layer->m_player1, nullptr);
                            log::info("Live Pixel Diff practice reset from {:.9f} s via death, dead={}", time, layer->m_player1->m_isDead);
                        }
                    } else {
                        log::info("Live Pixel Diff practice reset from {:.9f} s (step {})", time, layer->m_gameState.m_currentProgress);
                        layer->resetLevel();
                    }
                }
            } else if (diffPracticeRestores == diffPracticeRepeats() && diffPracticeWindow() &&
                       restoredCheckpointTime >= 0.0 && time - restoredCheckpointTime >= diffPracticeWindow()) {
                log::info("Live Pixel Diff practice window completed at {:.9f} s (step {})", time, layer->m_gameState.m_currentProgress);
                benchmark::fullRunFinished(layer->m_level->m_levelName, "practice window completed");
            }
        }
        CCDirector::drawScene();
    }
};

class $modify(VisualCheckDirector, CCDirector) {
    static void onModify(auto& self) { requireCapture(self); }

    void drawScene() {
        if (auto* layer = PlayLayer::get(); layer && benchmark::fullRun()) {
            m_fDeltaTime = 1.0f / 60.0f;
            static const unsigned jumpX = readSecond("snapshot-jump-x");
            if (jumpX && layer->m_player1 && !layer->m_player1->m_isDead) {
                static int jumpAttempt = 0;
                static bool releaseJump = false;
                if (releaseJump) {
                    layer->handleButton(false, static_cast<int>(PlayerButton::Jump), true);
                    releaseJump = false;
                } else if (jumpAttempt != layer->m_attempts && layer->m_player1->getPositionX() >= jumpX) {
                    layer->handleButton(true, static_cast<int>(PlayerButton::Jump), true);
                    jumpAttempt = layer->m_attempts;
                    releaseJump = true;
                }
            }
            const auto practiceTime = practiceCheckpointSecond();
            if (practiceTime && !practiceCheckpoint && !practiceCheckpointQueued &&
                layer->m_gameState.m_levelTime >= practiceTime) {
                layer->togglePracticeMode(true);
                if (Mod::get()->getLaunchFlag("snapshot-practice-queue-checkpoint")) {
                    practiceCheckpointQueued = true;
                    layer->queueCheckpoint();
                } else {
                    recordPracticePlacement(layer, layer->markCheckpoint());
                }
            }
            static const unsigned discardTime = readSecond("snapshot-practice-discard-checkpoint");
            if (discardTime && practiceCheckpoint && !discardedLaterCheckpoint &&
                layer->m_gameState.m_levelTime >= discardTime) {
                auto* later = layer->markCheckpoint();
                if (later && layer->getLastCheckpoint() == later) {
                    layer->removeCheckpoint(false);
                    discardedLaterCheckpoint = true;
                    log::info("Visual practice discarded later checkpoint at {:.6f} s", layer->m_gameState.m_levelTime);
                }
            }
            if (pausedSnapshot() && !layer->m_isPaused && reachedCheckpoint(layer)) {
                layer->pauseGame(false);
            }
            static bool optionsShown = false;
            static const auto graphicsPopup = Mod::get()->getLaunchArgument("snapshot-graphics");
            if (graphicsPopup && !optionsShown && layer->m_gameState.m_levelTime + 0.45 >= captureSecond()) {
                if (*graphicsPopup == "level-override") {
                    gdopti::openLevelOverridePopup(layer->m_level, true);
                } else {
                    auto* popup = openSettingsPopup(Mod::get(), false);
                    if (popup && *graphicsPopup == "advanced") {
                        if (auto* button = typeinfo_cast<Button*>(popup->getChildByIDRecursive("open-advanced-graphics"))) {
                            button->selected();
                            button->activate();
                        }
                    }
                }
                optionsShown = true;
            }
            if (levelOptionsSnapshot() && !optionsShown && layer->m_gameState.m_levelTime + 0.35 >= captureSecond()) {
                if (auto* popup = GameLevelOptionsLayer::create(layer->m_level)) {
                    popup->show();
                    const auto it = popup->m_toggleButtons.find(1);
                    if (it != popup->m_toggleButtons.end() && it->second) {
                        log::info("Level options LDM: checked={} enabled={} saved={} play={}", it->second->isOn(),
                            it->second->isEnabled(), layer->m_level->m_lowDetailModeToggled, layer->m_lowDetailMode);
                    }
                    optionsShown = true;
                }
            }
        }
        CCDirector::drawScene();
    }
};

class $modify(VisualCheckView, CCEGLView) {
    static void onModify(auto& self) { requireCapture(self); }

    void swapBuffers() {
        if (!captured && benchmark::fullRun()) {
            if (auto* layer = PlayLayer::get()) {
                const auto time = layer->m_gameState.m_levelTime;
                if (reachedCheckpoint(layer) && (!pausedSnapshot() || layer->m_isPaused)) {
                    captured = true;
                    if (saveFrame(time)) {
                        log::info("Visual check progress: {:.4f}%", layer->getCurrentPercent());
                        log::info("Visual check attempt: {}", layer->m_attempts);
                        reportSceneState(layer);
                    } else {
                        geode::log::error("Could not save the visual check framebuffer");
                    }
                    Loader::get()->queueInMainThread([] { utils::game::exit(true); });
                }
            }
        }
        CCEGLView::swapBuffers();
    }
};

class $modify(VisualCheckParticleSystem, CCParticleSystemQuad) {
    static void onModify(auto& self) {
        if (!gdopti::gpu::detachedDiffRequested()) requireCapture(self, Mod::get()->getLaunchFlag("snapshot-hide-particles"));
    }

    void draw() {
        if (!benchmark::fullRun()) CCParticleSystemQuad::draw();
    }
};

class $modify(VisualCheckParticleBatch, CCParticleBatchNode) {
    static void onModify(auto& self) {
        if (!gdopti::gpu::detachedDiffRequested()) requireCapture(self, Mod::get()->getLaunchFlag("snapshot-hide-particles"));
    }

    void draw() {
        if (!benchmark::fullRun()) CCParticleBatchNode::draw();
    }
};
