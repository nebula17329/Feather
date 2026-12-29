#pragma once

#include <cstddef>
#include <string_view>

namespace gdopti::gpu {

struct AutoTimings {
    double cpuUsPer1k = 0;
    double gpuOverheadUs = 0;
    double gpuUsPer1k = 0;

    bool valid() const;
};

struct AutoProfile {
    AutoTimings best;
    AutoTimings firstClean;
    int cleanSessions = 0;
    bool locked = false;

    void observe(AutoTimings sample, bool clean);
};

struct AutoThresholds {
    double minimumAverageDensity = 800.0;
    size_t minimumPeakDensity = 2000;
    size_t minimumCoverage = 45;
    bool allowHighDensityCoverageRelax = true;
};

bool softwareRasterizer(std::string_view adapter);
AutoThresholds computeAutoThresholds(size_t shaderTypes, bool potato, std::string_view adapter,
                                     AutoTimings timings = {});

AutoThresholds androidAutoThresholds(size_t shaderTypes, bool potato, std::string_view adapter);

AutoThresholds appleAutoThresholds(size_t shaderTypes, bool potato, int family,
                                   std::string_view adapter = {});

size_t effectiveMinimumCoverage(const AutoThresholds& thresholds, size_t replayCount,
                                double averageDensity, size_t peakDensity, size_t shaderTypes);

}
