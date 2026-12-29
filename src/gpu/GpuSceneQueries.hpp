#pragma once

#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_WINDOWS
#include "GLFunctions.hpp"
#include <Geode/loader/Log.hpp>

#include <array>
#include <charconv>
#include <cstdint>
#include <string_view>
#include <vector>

namespace gdopti::gpu {

class GpuSceneQueries {
    struct Totals {
        unsigned start = 0, end = 0;
        uint64_t frames = 0, visits = 0, frameNs = 0, postNs = 0;

        uint64_t hits = 0, misses = 0, pending = 0;

        void logResult(std::string_view label) const {
            geode::log::info("GPU shader {}: frames={}, visits={}, frameUs={:.3f}, postUs={:.3f}, visitUs={:.3f}, hits={}, misses={}, pending={}",
                label, frames, visits, frames ? frameNs / (1000.0 * frames) : 0.,
                frames ? postNs / (1000.0 * frames) : 0., visits ? postNs / (1000.0 * visits) : 0.,
                hits, misses, pending);
        }
    };

    struct Slot {
        std::vector<GLuint> ids;
        size_t used = 0;
        double time = 0;
    };
    std::array<Slot, 16> slots_;
    size_t next_ = 0;
    Slot* current_ = nullptr;
    HGLRC context_ = nullptr;
    PFNGLQUERYCOUNTERPROC stamp_ = nullptr;
    PFNGLGETQUERYOBJECTUI64VPROC result_ = nullptr;
    Totals all_;
    std::vector<Totals> windows_;
    unsigned dropped_ = 0;
    bool reported_ = false;
    bool timing_ = false;

    void resolve(Slot& slot) {
        auto read = [&](size_t index) {
            GLuint64 value = 0;
            result_(slot.ids[index], GL_QUERY_RESULT, &value);
            return value;
        };
        const auto frame = read(slot.used - 1) - read(0);
        uint64_t post = 0;
        for (size_t i = 1; i + 1 < slot.used; i += 2) post += read(i + 1) - read(i);
        auto add = [&](Totals& totals) {
            ++totals.frames;
            totals.visits += (slot.used - 2) / 2;
            totals.frameNs += frame;
            totals.postNs += post;
        };
        add(all_);
        for (auto& w : windows_) if (slot.time >= w.start && slot.time < w.end) add(w);
        slot.used = 0;
    }

public:
    void init(std::string_view ranges, bool timeGpu) {
        stamp_ = reinterpret_cast<PFNGLQUERYCOUNTERPROC>(wglGetProcAddress("glQueryCounter"));
        result_ = reinterpret_cast<PFNGLGETQUERYOBJECTUI64VPROC>(wglGetProcAddress("glGetQueryObjectui64v"));
        if (!stamp_ || !result_ || !glGetQueryObjectiv || !glGenQueries || !glDeleteQueries || !glGetQueryiv) return;
        GLint bits = 0;
        glGetQueryiv(GL_TIMESTAMP, GL_QUERY_COUNTER_BITS, &bits);
        if (bits < 64) return;
        context_ = wglGetCurrentContext();
        timing_ = timeGpu;
        if (timing_) {
            GLint viewport[4]{};
            glGetIntegerv(GL_VIEWPORT, viewport);
            geode::log::info("GPU shader viewport={}x{}", viewport[2], viewport[3]);
        }
        const auto* next = ranges.data();
        const auto* end = next + ranges.size();
        while (next != end) {
            unsigned start = 0, stop = 0;
            const auto [dash, firstError] = std::from_chars(next, end, start);
            if (firstError != std::errc{} || dash == end || *dash != '-') break;
            const auto [comma, lastError] = std::from_chars(dash + 1, end, stop);
            if (lastError != std::errc{} || stop <= start || (comma != end && *comma != ',')) break;
            windows_.push_back({start, stop});
            next = comma == end ? end : comma + 1;
        }
    }

    void visit(double time, bool hit, bool miss) {
        for (auto& w : windows_) if (time >= w.start && time < w.end) {
            w.hits += hit;
            w.misses += miss;
            w.pending += !hit && !miss;
        }
        all_.hits += hit;
        all_.misses += miss;
        all_.pending += !hit && !miss;
    }

    void mark() {
        if (!current_) return;
        auto& slot = *current_;
        if (slot.used == slot.ids.size()) {
            slot.ids.resize(slot.used + 4);
            glGenQueries(4, slot.ids.data() + slot.used);
        }
        stamp_(slot.ids[slot.used++], GL_TIMESTAMP);
    }

    void begin(double time) {
        if (!timing_ || !context_ || reported_ || context_ != wglGetCurrentContext()) return;
        auto& slot = slots_[next_++ % slots_.size()];
        if (slot.used) {
            GLint ready = 0;
            glGetQueryObjectiv(slot.ids[slot.used - 1], GL_QUERY_RESULT_AVAILABLE, &ready);
            if (!ready) {
                ++dropped_;
                return;
            }
            resolve(slot);
        }
        slot.time = time;
        current_ = &slot;
        mark();
    }

    void end() {
        mark();
        current_ = nullptr;
    }

    void report() {
        if (!context_ || context_ != wglGetCurrentContext() || reported_) return;
        reported_ = true;

        for (auto& slot : slots_) if (slot.used && &slot != current_) resolve(slot);
        if (timing_) all_.logResult(fmt::format("full dropped={}", dropped_));
        for (const auto& w : windows_) {
            if (timing_) w.logResult(fmt::format("[{}..{})", w.start, w.end));
            else geode::log::info("GPU shader lookups [{}..{}): hits={}, misses={}, pending={}",
                w.start, w.end, w.hits, w.misses, w.pending);
        }
    }

    void reset() {
        if (context_ && context_ == wglGetCurrentContext()) {
            for (auto& slot : slots_) if (!slot.ids.empty())
                glDeleteQueries(static_cast<GLsizei>(slot.ids.size()), slot.ids.data());
        }
        *this = {};
    }
};

}

#endif
