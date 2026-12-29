#pragma once

#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_WINDOWS
#include "GLFunctions.hpp"
#endif
#include <cstddef>

#include <array>
#include <cstdint>
#include <vector>

namespace gdopti::gpu {

class GpuElapsedQueries {
public:
    enum class Stage { compute, draw, stitch, arrival };
    using Times = std::array<uint64_t, 4>;

    struct Window {
        unsigned start, end;
        uint64_t frames = 0;
        Times ns{};
        uint64_t draws = 0, chunks = 0;

        double meanUs(Stage stage) const {
            return frames ? ns[static_cast<size_t>(stage)] / (1000.0 * frames) : 0.0;
        }
    };
    std::vector<Window> windows;

#ifdef GEODE_IS_WINDOWS

    void markDraw(unsigned frame, double time) {
        drawFrame_ = frame;
        drawTime_ = time;
        if (current_ && current_->frame == frame) current_->time = time;
    }

    bool init() {
        getResult_ = reinterpret_cast<PFNGLGETQUERYOBJECTUI64VPROC>(
            wglGetProcAddress("glGetQueryObjectui64v"));
        if (!getResult_ || !glGenQueries || !glDeleteQueries || !glBeginQuery ||
            !glEndQuery || !glGetQueryiv || !glGetQueryObjectiv) return false;
        GLint active = 0, bits = 0;
        glGetQueryiv(GL_TIME_ELAPSED, GL_CURRENT_QUERY, &active);
        glGetQueryiv(GL_TIME_ELAPSED, GL_QUERY_COUNTER_BITS, &bits);
        return !active && bits > 0;
    }

    void begin(unsigned frame, Stage stage) {
        if (!haveFrame_ || frame != frame_) {
            haveFrame_ = true;
            frame_ = frame;
            for (auto& slot : slots_) {
                if (slot.stages.empty() || frame - slot.frame < 2) continue;

                GLint ready = GL_FALSE;
                glGetQueryObjectiv(slot.ids[slot.stages.size() - 1], GL_QUERY_RESULT_AVAILABLE, &ready);
                if (!ready) continue;
                Times elapsed{};
                for (size_t i = 0; i < slot.stages.size(); ++i) {
                    GLuint64 ns = 0;
                    getResult_(slot.ids[i], GL_QUERY_RESULT, &ns);
                    elapsed[static_cast<size_t>(slot.stages[i])] += ns;
                }

                elapsed[static_cast<size_t>(Stage::compute)] += elapsed[static_cast<size_t>(Stage::stitch)] +
                    elapsed[static_cast<size_t>(Stage::arrival)];
                for (size_t i = 0; i < elapsed.size(); ++i) nanoseconds[i] += elapsed[i];
                for (auto& window : windows) {
                    if (!(slot.time >= window.start && slot.time < window.end)) continue;
                    ++window.frames;
                    for (size_t i = 0; i < elapsed.size(); ++i) window.ns[i] += elapsed[i];
                }
                ++resolvedFrames;
                slot.stages.clear();
            }
            auto& next = slots_[frame % slots_.size()];
            current_ = next.stages.empty() ? &next : nullptr;
            if (current_) {
                current_->frame = frame;
                current_->time = frame == drawFrame_ ? drawTime_ : -1.0;
            } else ++skippedFrames;
        }
        if (!current_) return;

        const auto index = current_->stages.size();
        if (index == current_->ids.size()) {
            constexpr GLsizei batchSize = 32;
            current_->ids.resize(index + batchSize);
            current_->stages.reserve(index + batchSize);
            glGenQueries(batchSize, current_->ids.data() + index);
        }
        current_->stages.push_back(stage);
        glBeginQuery(GL_TIME_ELAPSED, current_->ids[index]);
    }

    void end() {
        if (current_) glEndQuery(GL_TIME_ELAPSED);
    }

    void reset() {
        for (auto& slot : slots_) {
            if (!slot.ids.empty()) glDeleteQueries(static_cast<GLsizei>(slot.ids.size()), slot.ids.data());
            slot.ids.clear();
            slot.stages.clear();
        }
        current_ = nullptr;
        haveFrame_ = false;
        drawTime_ = -1.0;
        windows.clear();
        nanoseconds = {};
        resolvedFrames = skippedFrames = 0;
    }

    double meanUs(Stage stage) const {
        return resolvedFrames ? nanoseconds[static_cast<size_t>(stage)] / (1000.0 * resolvedFrames) : 0.0;
    }

    unsigned pendingFrames() const {
        unsigned count = 0;
        for (const auto& slot : slots_) count += !slot.stages.empty();
        return count;
    }

    uint64_t resolvedFrames = 0;
    uint64_t skippedFrames = 0;

private:
    struct Slot {
        std::vector<GLuint> ids;
        std::vector<Stage> stages;
        unsigned frame = 0;
        double time = -1.0;
    };

    std::array<Slot, 12> slots_;
    Times nanoseconds{};
    unsigned drawFrame_ = 0;
    double drawTime_ = -1.0;
    PFNGLGETQUERYOBJECTUI64VPROC getResult_ = nullptr;
    Slot* current_ = nullptr;
    unsigned frame_ = 0;
    bool haveFrame_ = false;
#else
    bool init() { return false; }
    void markDraw(unsigned, double) {}
    void begin(unsigned, Stage) {}
    void end() {}
    void reset() { windows.clear(); }
    double meanUs(Stage) const { return 0; }
    unsigned pendingFrames() const { return 0; }
    uint64_t resolvedFrames = 0, skippedFrames = 0;
#endif
};

class GpuElapsedScope {
public:
    GpuElapsedScope(GpuElapsedQueries* queries, unsigned frame, GpuElapsedQueries::Stage stage) :
        queries_(queries) {
        if (queries_) queries_->begin(frame, stage);
    }
    ~GpuElapsedScope() { stop(); }
    GpuElapsedScope(const GpuElapsedScope&) = delete;
    GpuElapsedScope& operator=(const GpuElapsedScope&) = delete;

    void next(unsigned frame, GpuElapsedQueries::Stage stage) {
        if (!queries_) return;
        queries_->end();
        queries_->begin(frame, stage);
    }

    void stop() {
        if (!queries_) return;
        queries_->end();
        queries_ = nullptr;
    }

private:
    GpuElapsedQueries* queries_;
};

}
