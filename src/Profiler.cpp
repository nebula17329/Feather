#include "AreaTintOptimization.hpp"
#include "Benchmark.hpp"
#include "PlayLayerLifecycle.hpp"
#include "VisualCheck.hpp"
#include "gpu/LivePixelDiff.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/CCDirector.hpp>
#include <Geode/modify/CCDrawNode.hpp>
#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/CCNode.hpp>
#include <Geode/modify/FMODAudioEngine.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GJEffectManager.hpp>
#include <Geode/modify/PlayLayer.hpp>

#include <bit>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <locale>
#include <vector>

using namespace geode::prelude;

namespace {
using Clock = std::chrono::steady_clock;
using Seconds = std::chrono::duration<double>;
using Milliseconds = std::chrono::duration<double, std::milli>;

constexpr auto warmup = std::chrono::seconds(3);
constexpr auto sampleDuration = std::chrono::seconds(8);
constexpr auto chunkDuration = std::chrono::seconds(12);
constexpr size_t maximumFrames = 24'000;

unsigned benchmarkSampleSeconds() {
    static const auto seconds = [] {
        const auto argument = Mod::get()->getLaunchArgument("bench-sample-seconds");
        if (!argument) return 0u;
        unsigned value = 0;
        const auto end = argument->data() + argument->size();
        const auto [next, error] = std::from_chars(argument->data(), end, value);
        return error == std::errc{} && next == end ? value : 0u;
    }();
    return seconds;
}

struct Timing {
    double ms = 0;
    unsigned calls = 0;
};

struct Frame {
    double elapsedMs = 0;
    double intervalMs = 0;
    double drawSceneMs = 0;
    double levelTime = 0;
    Timing update;
    Timing sceneVisit;
    Timing swapBuffers;
    Timing visibility;
    Timing movement;
    Timing rotation;
    Timing moveActions;
    Timing transformActions;
    Timing followActions;
    Timing areaActions;
    Timing areaTint;
    Timing dynamicActions;
    Timing playerFollow;
    Timing advFollow;
    Timing effectUpdate;
    Timing debugDraw;
    Timing debugDrawSubmit;
    Timing fmodUpdate;
};

struct Capture {
    PlayLayer* layer = nullptr;
    std::string levelName;
    size_t generation = 0;
    unsigned attempt = 0;
    unsigned threadId = 0;
    double levelInitMs = 0;
    bool fullRun = false;
    bool profileDrawSplit = false;
    bool profileUpdate = false;
    bool untilComplete = false;
    bool samplingFrame = false;
    bool finished = false;
    Clock::time_point firstFrame;
    Clock::time_point previousFrame;
    Clock::time_point chunkStart;
    Frame frame;
    std::vector<Frame> frames;

    void restart() {
        ++generation;
        firstFrame = {};
        previousFrame = {};
        chunkStart = {};
        frames.clear();
        samplingFrame = false;
        finished = false;
    }

    void write() const {
        if (frames.empty()) return;

        std::error_code error;
        const auto folder = std::filesystem::path(Mod::get()->getSaveDir().native()) / "captures";
        std::filesystem::create_directories(folder, error);
        if (error) {
            log::error("Could not create capture directory: {}", error.message());
            return;
        }

        const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
        const auto filename = fmt::format("{}-{}.csv", GetCurrentProcessId(), stamp);
        std::ofstream stream(folder / filename, std::ios::binary);
        stream.imbue(std::locale::classic());
        std::string csvLevel = "\"";
        for (char c : levelName) {
            if (c == '"') csvLevel += '"';
            csvLevel += c;
        }
        csvLevel += '"';
        stream << "level,phase,elapsed_ms,frame_interval_ms,draw_scene_ms,update_ms,update_calls,"
                  "visibility_ms,visibility_calls,movement_ms,movement_calls,rotation_ms,rotation_calls,"
                  "thread_id,attempt,level_init_ms,level_time_s,"
                  "move_actions_ms,transform_actions_ms,follow_actions_ms,area_actions_ms,"
                  "dynamic_actions_ms,player_follow_ms,adv_follow_ms,area_tint_ms,area_tint_calls";
        if (profileDrawSplit) stream << ",scene_visit_ms,swap_buffers_ms,other_draw_scene_ms";
        if (profileUpdate) stream << ",effect_update_ms,debug_draw_ms,debug_draw_submit_ms,fmod_update_ms";
        stream << '\n';
        for (const auto& row : frames) {
            const auto phase = row.elapsedMs < Milliseconds(warmup).count() ? "warmup" : "sample";
            stream << csvLevel << ',' << phase << ',' << row.elapsedMs << ',' << row.intervalMs << ','
                   << row.drawSceneMs << ','
                   << row.update.ms << ',' << row.update.calls << ',' << row.visibility.ms << ','
                   << row.visibility.calls << ',' << row.movement.ms << ',' << row.movement.calls << ','
                   << row.rotation.ms << ',' << row.rotation.calls << ',' << threadId << ','
                   << attempt << ',' << levelInitMs << ',' << row.levelTime << ','
                   << row.moveActions.ms << ',' << row.transformActions.ms << ',' << row.followActions.ms << ','
                   << row.areaActions.ms << ',' << row.dynamicActions.ms << ',' << row.playerFollow.ms << ','
                   << row.advFollow.ms << ',' << row.areaTint.ms << ',' << row.areaTint.calls;
            if (profileDrawSplit) {
                stream << ',' << row.sceneVisit.ms << ',' << row.swapBuffers.ms << ','
                       << row.drawSceneMs - row.update.ms - row.sceneVisit.ms - row.swapBuffers.ms;
            }
            if (profileUpdate) {
                stream << ',' << row.effectUpdate.ms << ',' << row.debugDraw.ms + row.debugDrawSubmit.ms
                       << ',' << row.debugDrawSubmit.ms << ',' << row.fmodUpdate.ms;
            }
            stream << '\n';
        }
        stream.close();
        if (stream) {
            gdopti::logAreaTintCache();
            log::info("Saved {} frames for {} (attempt {}) to {}", frames.size(), levelName, attempt, filename);
            if (!fullRun) benchmark::captureSaved(levelName);
        } else {
            log::error("Failed to write capture {}", filename);
        }
    }

    void finishFullRun(std::string_view reason) {
        if (!fullRun || finished) return;
        finished = true;
        samplingFrame = false;
        ++generation;
        write();
        frames.clear();
        benchmark::fullRunFinished(levelName, reason);
    }
};

// All samples belong to the thread driving drawScene. An off-thread game call sees inactive state.
thread_local Capture capture;

void enableWhenRequested(auto& modification, auto frameTimingHook) {
    if (Mod::get()->getLaunchFlag("profile")) return;
    const bool frameOnly = Mod::get()->getLaunchFlag("frame-only");
    for (auto& [name, hook] : modification.m_hooks) {
        if (!frameOnly || !frameTimingHook(name)) hook->setAutoEnable(false);
    }
}

void measure(GJBaseGameLayer* layer, Timing Frame::*metric, auto&& callback) {
    if (!capture.samplingFrame || layer != capture.layer) {
        callback();
        return;
    }
    const auto generation = capture.generation;
    const auto start = Clock::now();
    callback();
    if (generation == capture.generation) {
        auto& timing = capture.frame.*metric;
        timing.ms += Milliseconds(Clock::now() - start).count();
        ++timing.calls;
    }
}

void enableDrawSplit(auto& modification) {
    const auto* mod = Mod::get();
    if (mod->getLaunchFlag("profile") && mod->getLaunchFlag("profile-gpu-stages")) return;
    for (auto& [name, hook] : modification.m_hooks) hook->setAutoEnable(false);
}

bool updateDetailRequested() {
    const auto* mod = Mod::get();
    return mod->getLaunchFlag("profile") &&
        (mod->getLaunchFlag("profile-update") || mod->getLaunchFlag("profile-gpu-stages"));
}

void enableUpdateDetail(auto& modification) {
    if (updateDetailRequested()) return;
    for (auto& [name, hook] : modification.m_hooks) hook->setAutoEnable(false);
}
}

class $modify(ProfilingPlayLayer, PlayLayer) {
    static void onModify(auto& self) {
        enableWhenRequested(self, [](auto name) { return !name.ends_with("::updateVisibility"); });
    }

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        const auto start = Clock::now();
        if (!PlayLayer::init(level, dontCreateObjects)) return false;

        capture.restart();
        capture.layer = this;
        capture.levelName = level->m_levelName.c_str();
        capture.fullRun = benchmark::fullRun();
        capture.profileDrawSplit = Mod::get()->getLaunchFlag("profile-gpu-stages");
        capture.profileUpdate = updateDetailRequested();
        capture.untilComplete = capture.fullRun && Mod::get()->getLaunchFlag("until-complete");
        capture.attempt = 1;
        capture.threadId = GetCurrentThreadId();
        capture.levelInitMs = Milliseconds(Clock::now() - start).count();
        capture.frames.reserve(maximumFrames);
        return true;
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        if (capture.layer == this && capture.firstFrame != Clock::time_point{}) {
            if (capture.untilComplete && capture.finished) return;
            if (capture.fullRun && !capture.untilComplete && !visualCheck::afterRestart()) {
                capture.finishFullRun("attempt reset");
            } else {
                if (capture.untilComplete) capture.write();
                ++capture.attempt;
                capture.restart();
            }
        }
    }

    void levelComplete() {
        if (capture.layer == this && capture.fullRun && !capture.finished) {
            log::info("Benchmark level complete at {:.9f} s (step {}, attempt {}) timeBits={:016x}",
                      m_gameState.m_levelTime, m_gameState.m_currentProgress, m_attempts,
                      std::bit_cast<uint64_t>(m_gameState.m_levelTime));
            capture.finishFullRun("level completed");
        }
        PlayLayer::levelComplete();
    }

    void onExit() {
        if (capture.layer == this && !gdopti::isPausing(this)) {
            capture.finishFullRun("left level");
            capture.restart();
            capture.layer = nullptr;
        }
        PlayLayer::onExit();
    }

    void updateVisibility(float dt) {
        measure(this, &Frame::visibility, [&] { PlayLayer::updateVisibility(dt); });
    }
};

class $modify(ProfilingSceneVisit, CCNode) {
    static void onModify(auto& self) {
        enableDrawSplit(self);
        // Include the end-of-scene particle flush in the visit measurement.
        (void)self.setHookPriority("cocos2d::CCNode::visit", -100);
    }

    void visit() {
        if (capture.samplingFrame && !m_pParent && static_cast<CCNode*>(this) == CCDirector::get()->getRunningScene()) {
            return measure(capture.layer, &Frame::sceneVisit, [this] { CCNode::visit(); });
        }
        CCNode::visit();
    }
};

class $modify(ProfilingSwapBuffers, CCEGLView) {
    static void onModify(auto& self) { enableDrawSplit(self); }

    void swapBuffers() {
        measure(::capture.layer, &Frame::swapBuffers, [this] { CCEGLView::swapBuffers(); });
    }
};

class $modify(ProfilingGameLayer, GJBaseGameLayer) {
    static void onModify(auto& self) {
        enableWhenRequested(self, [](auto name) { return name.ends_with("::update"); });
    }

    void update(float dt) {
        measure(this, &Frame::update, [&] { GJBaseGameLayer::update(dt); });
    }

    void processMoveActionsStep(float dt, bool visibleFrame) {
        measure(this, &Frame::movement, [&] { GJBaseGameLayer::processMoveActionsStep(dt, visibleFrame); });
    }

    void processRotationActions() {
        measure(this, &Frame::rotation, [&] { GJBaseGameLayer::processRotationActions(); });
    }

    void processMoveActions() {
        measure(this, &Frame::moveActions, [&] { GJBaseGameLayer::processMoveActions(); });
    }

    void processTransformActions(bool visibleFrame) {
        measure(this, &Frame::transformActions, [&] { GJBaseGameLayer::processTransformActions(visibleFrame); });
    }

    void processFollowActions() {
        measure(this, &Frame::followActions, [&] { GJBaseGameLayer::processFollowActions(); });
    }

    void processAreaActions(float dt, bool visibleFrame) {
        measure(this, &Frame::areaActions, [&] { GJBaseGameLayer::processAreaActions(dt, visibleFrame); });
    }

    void processAreaTintGroupAction(CCArray* objects, EnterEffectInstance* instance, CCPoint position, bool targetGroups) {
        measure(this, &Frame::areaTint, [&] {
            GJBaseGameLayer::processAreaTintGroupAction(objects, instance, position, targetGroups);
        });
    }

    void processDynamicObjectActions(int type, float dt) {
        measure(this, &Frame::dynamicActions, [&] { GJBaseGameLayer::processDynamicObjectActions(type, dt); });
    }

    void processPlayerFollowActions(float dt) {
        measure(this, &Frame::playerFollow, [&] { GJBaseGameLayer::processPlayerFollowActions(dt); });
    }

    void processAdvancedFollowActions(float dt) {
        measure(this, &Frame::advFollow, [&] { GJBaseGameLayer::processAdvancedFollowActions(dt); });
    }
};

class $modify(ProfilingEffectManager, GJEffectManager) {
    static void onModify(auto& self) { enableUpdateDetail(self); }

    void updateEffects(float dt) {
        if (!capture.layer || capture.layer->m_effectManager != this) {
            return GJEffectManager::updateEffects(dt);
        }
        measure(capture.layer, &Frame::effectUpdate, [&] { GJEffectManager::updateEffects(dt); });
    }
};

class $modify(ProfilingDebugGameLayer, GJBaseGameLayer) {
    static void onModify(auto& self) { enableUpdateDetail(self); }

    void updateDebugDraw() {
        measure(this, &Frame::debugDraw, [this] { GJBaseGameLayer::updateDebugDraw(); });
    }
};

class $modify(ProfilingDebugDrawNode, CCDrawNode) {
    static void onModify(auto& self) { enableUpdateDetail(self); }

    void draw() {
        if (capture.samplingFrame && (this == capture.layer->m_debugDrawNode || this == capture.layer->m_debugDrawNode2)) {
            return measure(capture.layer, &Frame::debugDrawSubmit, [this] { CCDrawNode::draw(); });
        }
        CCDrawNode::draw();
    }
};

class $modify(ProfilingAudio, FMODAudioEngine) {
    static void onModify(auto& self) { enableUpdateDetail(self); }

    void update(float dt) {
        measure(capture.layer, &Frame::fmodUpdate, [this, dt] { FMODAudioEngine::update(dt); });
    }
};

class $modify(ProfilingDirector, CCDirector) {
    static void onModify(auto& self) {
        enableWhenRequested(self, [](auto) { return true; });
    }

    void drawScene() {
        if (!capture.layer || !capture.layer->isRunning() || capture.finished || capture.layer->m_hasCompletedLevel) {
            return CCDirector::drawScene();
        }
        if (capture.layer->m_isPaused) {
            if (capture.fullRun) {
                capture.previousFrame = {};
            } else if (capture.firstFrame != Clock::time_point{}) {
                capture.restart();
            }
            return CCDirector::drawScene();
        }

        // Use VisualCheck's fixed simulation step for automated parity and completion controls.
        static const bool liveDiffDelta = Mod::get()->getLaunchFlag("diff-live-dt");
        static const bool diff480Hz = Mod::get()->getLaunchFlag("diff-480hz");
        static const bool fixedBenchmarkStep = Mod::get()->getLaunchFlag("bench-fixed-step");
        if (capture.fullRun && (fixedBenchmarkStep || (!liveDiffDelta && gdopti::gpu::isLivePixelDiffActive()))) {
            m_fDeltaTime = diff480Hz && !fixedBenchmarkStep ? (1.0f / 480.0f) : (1.0f / 60.0f);
        }

        const auto start = Clock::now();
        if (capture.firstFrame == Clock::time_point{}) capture.firstFrame = start;
        if (capture.chunkStart == Clock::time_point{}) capture.chunkStart = start;
        const auto generation = capture.generation;
        capture.frame = {};
        capture.frame.elapsedMs = Milliseconds(start - capture.firstFrame).count();
        if (capture.previousFrame != Clock::time_point{}) {
            capture.frame.intervalMs = Milliseconds(start - capture.previousFrame).count();
        }
        capture.previousFrame = start;
        capture.samplingFrame = true;
        CCDirector::drawScene();
        if (generation != capture.generation) return;

        capture.samplingFrame = false;
        capture.frame.drawSceneMs = Milliseconds(Clock::now() - start).count();
        capture.frame.levelTime = capture.layer->m_gameState.m_levelTime;
        capture.frames.push_back(capture.frame);
        if (capture.fullRun) {
            if (const auto end = benchmarkSampleSeconds(); end && capture.frame.levelTime >= end) {
                capture.finishFullRun("timed sample completed");
                return;
            }
            if (start - capture.chunkStart >= chunkDuration || capture.frames.size() == maximumFrames) {
                capture.write();
                capture.frames.clear();
                capture.chunkStart = {};
                capture.previousFrame = {};
            }
            return;
        }
        if (start - capture.firstFrame >= warmup + sampleDuration || capture.frames.size() == maximumFrames) {
            capture.finished = true;
            if (start - capture.firstFrame >= warmup + sampleDuration) {
                capture.write();
            } else {
                log::warn("Capture reached the frame limit before the sample window completed");
            }
        }
    }
};
