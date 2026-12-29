#pragma once

#include <chrono>

class PlayLayer;

namespace gdopti::load {
using Clock = std::chrono::steady_clock;

inline double milliseconds(Clock::duration elapsed) {
    return std::chrono::duration<double, std::milli>(elapsed).count();
}

bool requested();

class Timer {
public:
    void switchTo(double* next) {
        if (!current_ && !next) return;
        const auto now = Clock::now();
        if (current_) *current_ += milliseconds(now - start_);
        start_ = now;
        current_ = next;
    }

    explicit Timer(double* elapsed = nullptr) { switchTo(elapsed); }
    ~Timer() { switchTo(nullptr); }
    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;

private:
    double* current_ = nullptr;
    Clock::time_point start_;
};

double* stockSetupTime(PlayLayer* layer);
void deferSetup(PlayLayer* layer);
void finishSetup(PlayLayer* layer, bool cancelled);
}
