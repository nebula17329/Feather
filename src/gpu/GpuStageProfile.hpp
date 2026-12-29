#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace gdopti::gpu {

enum class GpuStage {
    frameSetup, colors, comboInputs, comboUpload, prepChunks, chunkUploads, inputUploads,
    compute, drawHook, drawChunks, visHooks, visCompute, particleSubmit, particleFlush,
    atlasTransforms, atlasMerge, quadCompare, comboAnchors, comboVisibility, comboArea,
    vaoQuery, programQuery, particleState, particleUpload, particleDraw, sectionTransforms,
    standaloneDraw, nativeAtlasDraw, resetLevel, particleReset,
    resetBegin, resetFinish, checkpointSave, checkpointRestore, checkpointCreate,
    checkpointLoad, resetSubmit, comboCopy, resetBounds, count
};

struct GpuStageProfile {
    struct Sample {
        std::chrono::steady_clock::duration elapsed{};
        uint64_t calls = 0;
    };
    std::array<Sample, static_cast<size_t>(GpuStage::count)> samples{};
    uint64_t drawFrames = 0;
    uint64_t replayCacheHits = 0;
    std::array<uint64_t, 8> replayCacheMisses{};
    uint64_t groupsDrawn = 0;
    uint64_t groupsSkipped = 0;
    uint64_t directStockHits = 0;
    uint64_t promotedChunksDispatched = 0;
    uint64_t promotedChunksTotal = 0;
    uint64_t colorUploadBytes = 0;
    uint64_t particleBarrierFlushes = 0;
    uint64_t particleProgramQueries = 0;
};

class GpuStageTimer {
public:
    GpuStageTimer(GpuStageProfile* profile, GpuStage stage) :
        profile_(profile) {
        next(stage);
    }

    ~GpuStageTimer() { stop(); }

    GpuStageTimer(const GpuStageTimer&) = delete;
    GpuStageTimer& operator=(const GpuStageTimer&) = delete;

    void stop() {
        if (!sample_) return;
        sample_->elapsed += Clock::now() - start_;
        sample_ = nullptr;
    }

    void next(GpuStage stage, bool newCall = true) {
        if (!profile_) return;
        const auto now = Clock::now();
        if (sample_) {
            sample_->elapsed += now - start_;
        }
        sample_ = &profile_->samples[static_cast<size_t>(stage)];
        sample_->calls += newCall;
        start_ = now;
    }

private:
    using Clock = std::chrono::steady_clock;
    GpuStageProfile* profile_;
    GpuStageProfile::Sample* sample_ = nullptr;
    Clock::time_point start_;
};

}
