#include "Benchmark.hpp"
#include "../tools/BenchmarkFixtures.hpp"
#include "MiniStatsHud.hpp"
#include "MovementOptimization.hpp"
#include "VisualCheck.hpp"
#include "gpu/ParticleBatch.hpp"
#include "gpu/GpuStaticRenderer.hpp"
#include "gpu/EffectStudio.hpp"
#include "gpu/VisualFilters.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/AudioEffectsLayer.hpp>
#include <Geode/binding/PauseLayer.hpp>
#include <Geode/modify/EffectGameObject.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/binding/LevelInfoLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>

#include <array>
#include <bit>
#include <charconv>
#include <fstream>
#include <limits>

using namespace geode::prelude;

namespace {
using gdopti::benchmark::workloads;
constexpr unsigned repetitions = 5;
size_t workload = 0;
unsigned captures = 0;
unsigned touchMoves = 0;
bool started = false;
bool running = false;

const auto& selectedLevel() {
    static const auto selection = Mod::get()->getLaunchArgument("level");
    return selection;
}

bool requested() {
    const auto* mod = Mod::get();
    if ((!selectedLevel() && !mod->getLaunchFlag("benchmark")) ||
        (!mod->getLaunchFlag("profile") && !mod->getLaunchFlag("frame-only") &&
         !mod->getLaunchFlag("profile-load") && !mod->getLaunchFlag("setup-audit"))) {
        return false;
    }

    std::array<wchar_t, MAX_PATH> path{};
    const auto size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    return size && size < path.size() && std::wstring_view(path.data(), size).ends_with(L"\\GeometryDash-GD-Opti.exe");
}

void applyFrameLimit() {
    const auto setting = Mod::get()->getLaunchArgument("fps");
    if (!setting) return;

    unsigned limit = 0;
    const auto end = setting->data() + setting->size();
    const auto [next, error] = std::from_chars(setting->data(), end, limit);
    constexpr unsigned maxFps = 4800;
    if (error != std::errc{} || next != end || limit == 0 || limit > maxFps) {
        log::warn("Benchmark FPS override must be between 1 and {}", maxFps);
        return;
    }

    CCDirector::get()->setAnimationInterval(1.0 / limit);
    log::info("Benchmark FPS target for this run: {}", limit);
}

void playWorkload() {
    const std::string_view name = selectedLevel() ? std::string_view(*selectedLevel()) : workloads[workload];
    if (Mod::get()->getLaunchFlag("sweep-input")) {

        std::ifstream input("graphics/parity-sweep.dat");
        std::string data;
        if (std::getline(input, data) && !data.empty()) {
            visualCheck::prepare();
            auto* level = GJGameLevel::create();
            level->m_levelName = name;
            level->m_levelType = GJLevelType::Editor;
            if (Mod::get()->getLaunchFlag("sweep-platformer")) level->m_levelLength = 5;
            level->setLevelString(ZipUtils::compressString(data, false, 6, 11));
            if (auto* scene = PlayLayer::scene(level, false)) {
                log::info("Parity sweep {} bytes={}", name, data.size());
                CCDirector::get()->replaceScene(scene);
                applyFrameLimit();
                return;
            }
        }
    } else if (auto* levels = LocalLevelManager::get()->m_localLevels) {
        for (auto* level : CCArrayExt<GJGameLevel*>(levels)) {
            if (level->m_levelName == name) {
                log::info("Loading benchmark workload {}", name);
                visualCheck::prepare();
                if (Mod::get()->getLaunchFlag("load-screen")) {
                    auto* scene = LevelInfoLayer::scene(level, false);
                    CCDirector::get()->replaceScene(scene);
                    applyFrameLimit();
                    Loader::get()->queueInMainThread([scene] {
                        if (auto* info = scene->getChildByType<LevelInfoLayer>(0)) info->onPlay(nullptr);
                    });
                    return;
                }
                if (Mod::get()->getLaunchFlag("subframe-input")) {

                    auto data = ZipUtils::decompressString(level->m_levelString, false, 11);
                    data += ";1,1595,2,15,3,390,36,1,51,9981,82,1;"
                            "1,901,2,45,3,420,36,1,51,9982,57,9981,62,1,87,1,29,1,10,0.03;"
                            "1,1814,2,60,3,450,36,1,51,9983,90,0.55,10,8;";
                    for (int x = 150; x < 2400; x += 30) {
                        data += fmt::format("1,2042,2,{},3,165,57,9982,64,1,67,1;"
                                            "1,211,2,{},3,255,57,9983,64,1,67,1;", x, x);
                    }
                    level = GJGameLevel::create();
                    level->m_levelName = name;
                    level->m_levelType = GJLevelType::Editor;
                    level->setLevelString(ZipUtils::compressString(data, false, 6, 11));
                }
                auto* scene = PlayLayer::scene(level, false);

                if (scene) {
                    log::info("Starting benchmark workload {}", name);
                    CCDirector::get()->replaceScene(scene);
                    applyFrameLimit();
                    return;
                }
                break;
            }
        }
    }
    log::error("Could not start benchmark workload {} from the test profile", name);
    running = false;
    if (selectedLevel() && Mod::get()->getLaunchFlag("exit-after")) utils::game::exit(true);
    if (PlayLayer::get()) CCDirector::get()->replaceScene(MenuLayer::scene(false));
}

enum class AuditStage { Pause, PausedWithSettings, PausedWithoutFilter, Resume, Restart, Leave, CheckExit };
unsigned auditEntries = 0;
unsigned auditRemaining = 0;
WeakRef<PlayLayer> auditedLayer;

struct VisualAudit {
    std::string filter;
    bool hud;
    WeakRef<CCLabelBMFont> lastHud;

    std::string_view switchedFilter() const { return filter == "Neon Edge" ? "Diff Glitch" : "Neon Edge"; }
    std::string_view activeFilter() const { return filter; }

    void apply(std::string_view name, bool showHud) const {
        auto* mod = Mod::get();
        gdopti::gpu::setActiveVisualFilterSetting(name);
        if (showHud) mod->setSettingValue<bool>("debug-options", true);
        mod->setSettingValue<bool>("mini-stats-hud", showHud);
    }
};
std::optional<VisualAudit> visualAudit;

bool visualsMatch(const PlayLayer& layer, std::string_view filter, bool showHud) {
    auto* hud = gdopti::miniStatsHud(layer);
    const bool rendered = gdopti::gpu::visualFilterHasFrame(layer);
    if (rendered != (filter != "Off") || bool(hud) != showHud) {
        log::error("Load lifecycle: expected filter '{}' and HUD={}, got rendered filter={} and HUD={}",
                   filter, showHud, rendered, bool(hud));
        return false;
    }
    if (!hud) return true;
    const std::string_view text = hud->getString();
    const auto profile = gdopti::levelGraphics(layer).name();
    const auto prefix = profile == "Exact" ? "GPU | " : fmt::format("GPU ({}) | ", profile);
    return std::string_view(hud->getFntFile()).ends_with("bigFont.fnt") &&
        hud->getAnchorPoint() == CCPoint{0, 0} && hud->getPosition() == CCPoint{6, 6} &&
        text.starts_with(prefix) && (filter == "Off" || text.ends_with(filter));
}

void auditNext(AuditStage stage) {
    Loader::get()->queueInMainThread([stage] {
        auto layer = auditedLayer.lock();
        const auto fail = [] {
            benchmark::fullRunFinished(*selectedLevel(), "setup lifecycle failed");
        };
        if (visualAudit) {
            if (const auto error = glGetError(); error != GL_NO_ERROR) {
                log::error("Load lifecycle: OpenGL error {:#x} before stage {}", error, static_cast<int>(stage));
                return fail();
            }
        }
        if (stage == AuditStage::CheckExit) {
            if (layer || gdopti::gpu::activeRenderer()) return fail();
            if (visualAudit) {
                if (visualAudit->lastHud.lock()) return fail();
                log::info("Load lifecycle: Visual Filters and Mini Stats HUD survived pause and live changes, then released");
                visualAudit.reset();
            }
            log::info("Load lifecycle: entry {} paused, resumed, restarted, and released", auditEntries);
            if (--auditRemaining) playWorkload();
            else benchmark::fullRunFinished(*selectedLevel(), "setup lifecycle completed");
            return;
        }
        if (!layer || !gdopti::gpu::activeRenderer()) return fail();
        const auto& playLayer = *layer.data();
        const auto scene = CCDirector::get()->getRunningScene();
        switch (stage) {
            case AuditStage::Pause:
                if (visualAudit && !visualsMatch(playLayer, visualAudit->activeFilter(), visualAudit->hud)) return fail();
                layer->pauseGame(false);
                if (!layer->m_isPaused) return fail();
                if (visualAudit) {
                    visualAudit->apply(visualAudit->switchedFilter(), !visualAudit->hud);

                    Loader::get()->queueInMainThread([] { auditNext(AuditStage::PausedWithSettings); });
                } else {
                    auditNext(AuditStage::Resume);
                }
                break;
            case AuditStage::PausedWithSettings:
                if (!layer->m_isPaused ||
                    !visualsMatch(playLayer, visualAudit->switchedFilter(), !visualAudit->hud)) return fail();
                visualAudit->apply("Off", false);
                auditNext(AuditStage::PausedWithoutFilter);
                break;
            case AuditStage::PausedWithoutFilter:
                if (!layer->m_isPaused || !visualsMatch(playLayer, "Off", false)) return fail();
                visualAudit->apply(visualAudit->filter, visualAudit->hud);
                auditNext(AuditStage::Resume);
                break;
            case AuditStage::Resume:
                for (auto* node : CCArrayExt<CCNode*>(scene->getChildren())) {
                    if (auto* pause = typeinfo_cast<PauseLayer*>(node)) {
                        pause->onResume(nullptr);
                        if (layer->m_isPaused) return fail();
                        auditNext(AuditStage::Restart);
                        return;
                    }
                }
                fail();
                break;
            case AuditStage::Restart:
                layer->resetLevelFromStart();
                auditNext(AuditStage::Leave);
                break;
            case AuditStage::Leave:
                if (visualAudit) {
                    if (!visualsMatch(playLayer, visualAudit->activeFilter(), visualAudit->hud)) return fail();
                    if (auto* hud = gdopti::miniStatsHud(playLayer)) visualAudit->lastHud = WeakRef(hud);
                }
                CCDirector::get()->replaceScene(MenuLayer::scene(false));
                auditNext(AuditStage::CheckExit);
                break;
            case AuditStage::CheckExit:
                break;
        }
    });
}
}

bool benchmark::fullRun() {
    return running && selectedLevel().has_value();
}

void benchmark::fullRunFinished(std::string_view name, std::string_view reason) {
    running = false;
    gdopti::gpu::reportParticleDraws(true);
    log::info("Full profile finished for {} ({})", name, reason);
    if (Mod::get()->getLaunchFlag("exit-after")) {
        if (auto* renderer = gdopti::gpu::activeRenderer()) {
            renderer->reportStageProfile();
            renderer->reportOverdrawPass();
        }
        Loader::get()->queueInMainThread([] { utils::game::exit(true); });
    }
}

void benchmark::setupAuditReady(PlayLayer* layer) {
    const auto cycles = Mod::get()->getLaunchArgument("setup-audit-cycles");
    if (!cycles) return fullRunFinished(layer->m_level->m_levelName, "setup audit completed");
    if (!auditEntries) {
        const auto end = cycles->data() + cycles->size();
        const auto [next, error] = std::from_chars(cycles->data(), end, auditRemaining);
        if (error != std::errc{} || next != end || !auditRemaining) {
            return fullRunFinished(layer->m_level->m_levelName, "invalid setup lifecycle count");
        }
    }
    ++auditEntries;
    auditedLayer = WeakRef<PlayLayer>(layer);
    if (const auto* mod = Mod::get(); mod->getLaunchFlag("setup-audit-visuals")) {
        visualAudit.emplace(VisualAudit{gdopti::gpu::activeVisualFilterSetting(),
                                       mod->getSettingValue<bool>("mini-stats-hud")});
    }
    auditNext(AuditStage::Pause);
}

void benchmark::captureSaved(std::string_view name) {
    if (!running || name != workloads[workload] || ++captures != repetitions) return;
    captures = 0;
    ++workload;
    if (workload == workloads.size()) {
        running = false;
        log::info("Benchmark suite completed: {} captures", workloads.size() * repetitions);
        Loader::get()->queueInMainThread([] { CCDirector::get()->replaceScene(MenuLayer::scene(false)); });
    } else {
        Loader::get()->queueInMainThread(playWorkload);
    }
}

class $modify(BenchmarkMenuLayer, MenuLayer) {
    static void onModify(auto& modification) {
        if (requested()) return;
        for (auto& [name, hook] : modification.m_hooks) hook->setAutoEnable(false);
    }

    bool init() {
        if (!MenuLayer::init()) return false;
        if (!started) {
            started = true;
            running = true;
            Loader::get()->queueInMainThread(playWorkload);
        }
        return true;
    }
};

class $modify(BenchmarkHitboxes, PlayLayer) {
    static void onModify(auto& self) {
        if (requested() && Mod::get()->getLaunchFlag("show-hitboxes")) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        if (!benchmark::fullRun()) return;
        m_isDebugDrawEnabled = true;
        toggleDebugDraw();
        log::info("Benchmark Show Hitboxes: active={}", m_debugDrawNode->isVisible());
    }

    bool shouldDrawDebugHitboxes() {

        return (benchmark::fullRun() && m_isDebugDrawEnabled) || PlayLayer::shouldDrawDebugHitboxes();
    }
};

class $modify(BenchmarkHoldJump, PlayLayer) {
    struct Fields {
        bool heldThisAttempt = false;
    };

    static void onModify(auto& self) {
        if (requested() && Mod::get()->getLaunchFlag("hold-jump")) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void resetLevel() {
        m_fields->heldThisAttempt = false;
        PlayLayer::resetLevel();
    }

    void postUpdate(float dt) {
        if (benchmark::fullRun() && !m_fields->heldThisAttempt && !m_isPaused && !m_hasCompletedLevel &&
            m_player1 && m_gameState.m_levelTime > 0.0) {
            m_fields->heldThisAttempt = true;
            handleButton(true, static_cast<int>(PlayerButton::Jump), true);
            if (m_levelSettings && m_levelSettings->m_twoPlayerMode) {
                handleButton(true, static_cast<int>(PlayerButton::Jump), false);
            }
        }
        PlayLayer::postUpdate(dt);
    }
};

class $modify(BenchmarkTouchMove, EffectGameObject) {
    static void onModify(auto& self) {
        if (requested() && Mod::get()->getLaunchFlag("subframe-input")) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void triggerObject(GJBaseGameLayer* layer, int id, std::vector<int> const* remap) {
        if (m_objectID == 901 && m_targetGroupID == 9982 && m_isSpawnTriggered) ++touchMoves;
        EffectGameObject::triggerObject(layer, id, remap);
    }
};

class $modify(BenchmarkSubframe, GJBaseGameLayer) {
    struct Fields {
        double previous = 0;
        unsigned buttons = 0, zeroChecks = 0, frames = 0;
        uint64_t trajectory = 14695981039346656037ull;
    };

    static void onModify(auto& self) {
        if (requested() && Mod::get()->getLaunchFlag("subframe-input")) {
            (void)self.setHookPriority("GJBaseGameLayer::getModifiedDelta", Priority::First);
            return;
        }
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    double getModifiedDelta(float dt) {
        if (this == static_cast<GJBaseGameLayer*>(PlayLayer::get()) && dt > 0 && m_player1 && !m_playerDied) {

            static const double frequency = [] {
                LARGE_INTEGER f{};
                QueryPerformanceFrequency(&f);
                return static_cast<double>(f.QuadPart);
            }();
            const double now = static_cast<double>(*reinterpret_cast<const int64_t*>(
                base::getCocos() + 0x1b2518)) / frequency;
            auto& stats = *m_fields.self();
            const double start = std::exchange(stats.previous, now);
            if (start > 0 && now > start && m_gameState.m_levelTime > 0.25 && m_gameState.m_levelTime < 8) {

                bool push = true;
                for (double phase : {0.0, 0.0, 0.0625, 0.125, 0.24999, 0.25001, 0.375, 0.875}) {
                    m_queuedButtons.push_back({PlayerButton::Jump, push, false, m_currentStep,
                                               start + (now - start) * phase});
                    push = !push;
                }
            }
            const auto position = m_player1->getPosition();
            for (float v : {position.x, position.y}) {
                stats.trajectory ^= std::bit_cast<uint32_t>(v);
                stats.trajectory *= 1099511628211ull;
            }
            if (++stats.frames % 120 == 0) {
                log::info("Subframe input: buttons={} zeroChecks={} touchMoves={} trajectory={:x} y={}",
                          stats.buttons, stats.zeroChecks, touchMoves, stats.trajectory, position.y);
                if (gdopti::moveJournalActive()) {

                    auto* probe = GameObject::createWithKey(211);
                    auto* group = CCArray::createWithObject(probe);
                    probe->m_outerSectionIndex = -1;
                    probe->m_positionX = probe->m_positionY = 10.;
                    moveObjects(group, std::numeric_limits<double>::quiet_NaN(), 0.25, false);
                    moveObjects(group, -0.5, std::numeric_limits<double>::infinity(), false);
                    log::info("Subframe finite movement: {}", probe->m_positionX == 9.5 && probe->m_positionY == 10.25);
                }
            }
        }
        return GJBaseGameLayer::getModifiedDelta(dt);
    }

    int checkCollisions(PlayerObject* player, float dt, bool ignoreDamage) {
        if (ignoreDamage && dt == 0.f) ++m_fields->zeroChecks;
        return GJBaseGameLayer::checkCollisions(player, dt, ignoreDamage);
    }

    void handleButton(bool down, int button, bool playerOne) {
        ++m_fields->buttons;
        GJBaseGameLayer::handleButton(down, button, playerOne);
    }
};

class $modify(BenchmarkSweep, PlayLayer) {
    struct Fields {
        unsigned seen = 0;
        int direction = 0;
        int lastBeat = -1;
        bool lowPulse = false;
        unsigned attempt = 0;
        bool reversed = false;
        float lastX = 0;
        float farthest = 0;
    };

    static void onModify(auto& self) {
        if (requested() && Mod::get()->getLaunchFlag("sweep-input")) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        if (!benchmark::fullRun() || !m_player1 || m_isPaused || m_hasCompletedLevel) return;
        auto& f = *m_fields.self();
        const float x = m_player1->getPositionX();
        const auto t = m_gameState.m_levelTime;
        if (f.attempt != static_cast<unsigned>(m_attempts)) {
            f.attempt = m_attempts;
            f.direction = 0;
            f.lastBeat = -1;
            f.reversed = false;
            f.farthest = f.lastX = x;
        }
        auto observe = [&](unsigned bit, bool hit, const char* name) {
            if (!hit || (f.seen & bit)) return;
            f.seen |= bit;
            log::info("Sweep observed {} at {:.4f} x={:.1f}", name, t, x);
        };
        observe(1, m_isPlatformer, "platformer");
        observe(2, m_gameState.m_isDualMode, "dual");
        observe(4, m_player1->m_isUpsideDown, "gravity");
        observe(8, m_activeGradients > 0, "gradient");
        observe(16, x - f.lastX > 90.f && f.lastX > 0.f, "teleport");
        if (x < f.farthest - 65.f && x < f.lastX) f.reversed = true;
        observe(32, f.reversed, "reverse");
        observe(64, f.reversed && x > f.farthest, "revisit");
        observe(128, m_shaderLayer && m_shaderLayer->m_state.m_usesShaders, "shader");
        observe(256, m_customParticleCount > 0 || !m_customParticlesUIDs.empty(), "customParticles");
        static const bool pulse = Mod::get()->getLaunchFlag("sweep-pulse");
        if (pulse && t >= 0.0 && m_audioEffectsLayer && !m_skipAudioStep) {

            const int beat = static_cast<int>(t * 3.0);
            if (beat != f.lastBeat) {
                constexpr float strengths[] = {1.f, .8f, .9f};
                f.lastBeat = beat;
                m_audioEffectsLayer->triggerEffect(strengths[beat % 3]);
            }
            const float scale = m_audioEffectsLayer->m_audioScale;
            if (scale < .2f) f.lowPulse = true;
            observe(512, f.lowPulse && scale > .45f, "audioScale");
        }
        f.lastX = x;
        f.farthest = std::max(f.farthest, x);
        if (m_isPlatformer && t > 0.0) {
            const int direction = (t > 4.0 && t < 5.2) ? -1 : 1;
            if (direction != f.direction) {
                auto button = [](int d) { return static_cast<int>(d > 0 ? PlayerButton::Right : PlayerButton::Left); };
                if (f.direction) handleButton(false, button(f.direction), true);
                handleButton(true, button(direction), true);
                f.direction = direction;
            }
        }
    }
};

class $modify(BenchmarkTraversal, PlayLayer) {
    struct Fields {
        bool hit = false;
    };

    static void onModify(auto& self) {
        if (requested() && selectedLevel() && Mod::get()->getLaunchFlag("continue-after-hit")) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (!benchmark::fullRun() || !m_level || m_level->m_levelType != GJLevelType::Editor ||
            (!object && Mod::get()->getLaunchFlag("diff-practice-death")))
            return PlayLayer::destroyPlayer(player, object);
        if (!m_fields->hit) {
            m_fields->hit = true;
            log::info("Traversal first hit: step={} timeBits={:016x} x={} y={} object={}",
                      m_gameState.m_currentProgress, std::bit_cast<uint64_t>(m_gameState.m_levelTime),
                      player->getPositionX(), player->getPositionY(), object ? object->m_objectID : 0);
        }
        m_isTestMode = true;
    }
};
