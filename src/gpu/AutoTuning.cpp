#include "AutoTuning.hpp"

#include <algorithm>
#include <cmath>

namespace gdopti::gpu {
namespace {
constexpr size_t kShaderVarietyThreshold = 6;
constexpr size_t kMinRelaxReplayObjects = 30000;
constexpr size_t kMaxShaderCoverageRelax = 25;

constexpr AutoTimings kReference{16.3, 7.7, 1.98};

double relativeCost(AutoTimings t) {

    return (t.gpuOverheadUs + 2 * t.gpuUsPer1k) / (2 * t.cpuUsPer1k);
}

bool agree(double a, double b) {
    return std::max(a, b) <= 1.15 * std::min(a, b);
}

bool integrated(std::string_view adapter) {
    if (adapter.contains("intel")) {
        return adapter.contains("iris") || adapter.contains("uhd") ||
               adapter.contains("arc(tm) graphics") || adapter.contains("arc graphics") ||
               adapter.contains("arc(tm) 1") || adapter.contains("arc 1") ||
               adapter.contains("intel(r) graphics");
    }
    return adapter.contains("radeon(tm) graphics") || adapter.contains("radeon graphics") ||
           (adapter.contains("vega") && !adapter.contains("rx vega")) ||
           (adapter.contains("radeon") && adapter.contains("m graphics") && !adapter.contains("rx "));
}
}

bool softwareRasterizer(std::string_view adapter) {
    return adapter.contains("microsoft basic render driver") || adapter.contains("llvmpipe") ||
           adapter.contains("softpipe") || adapter.contains("swiftshader") ||
           adapter.contains("gdi generic") || adapter.contains("software rasterizer");
}

bool AutoTimings::valid() const {
    const auto plausible = [](double us) { return us > 0 && us < 100000; };
    return plausible(cpuUsPer1k) && plausible(gpuOverheadUs) && plausible(gpuUsPer1k);
}

void AutoProfile::observe(AutoTimings sample, bool clean) {
    if (locked || !sample.valid()) return;
    if (!best.valid()) best = sample;
    best.cpuUsPer1k = std::min(best.cpuUsPer1k, sample.cpuUsPer1k);
    best.gpuOverheadUs = std::min(best.gpuOverheadUs, sample.gpuOverheadUs);
    best.gpuUsPer1k = std::min(best.gpuUsPer1k, sample.gpuUsPer1k);
    if (!clean) return;

    if (++cleanSessions == 1) firstClean = sample;
    else locked = cleanSessions >= 3 ||
        (agree(firstClean.cpuUsPer1k, sample.cpuUsPer1k) &&
         agree(firstClean.gpuOverheadUs, sample.gpuOverheadUs) &&
         agree(firstClean.gpuUsPer1k, sample.gpuUsPer1k));
}

AutoThresholds computeAutoThresholds(size_t shaderTypes, bool potato, std::string_view adapter, AutoTimings timings) {
    double scale = 1;
    if (timings.valid()) {
        const double ratio = relativeCost(timings) / relativeCost(kReference);

        if (!agree(ratio, 1.0)) scale = std::clamp(std::round(ratio * 20) / 20, 0.5, 3.0);
    } else if (adapter.contains("intel") && adapter.contains("hd graphics") && !adapter.contains("uhd")) {
        return {2000, 6000, 85, false};
    } else if (integrated(adapter)) {
        scale = 2;
    }

    AutoThresholds t;
    const double density = scale * (potato ? 0.5 : 1.0);
    t.minimumAverageDensity = std::round(t.minimumAverageDensity * density);
    t.minimumPeakDensity = static_cast<size_t>(std::round(t.minimumPeakDensity * density));
    const double base = shaderTypes > kShaderVarietyThreshold ? 65 : 45;
    t.minimumCoverage = static_cast<size_t>(std::clamp(std::round(base + 20 * (scale - 1)), 35.0, 85.0));
    t.allowHighDensityCoverageRelax = scale < 1.75;
    return t;
}

AutoThresholds androidAutoThresholds(size_t shaderTypes, bool potato, std::string_view adapter) {

    auto t = computeAutoThresholds(shaderTypes, potato, adapter);
    bool mobile = adapter.contains("adreno") || adapter.contains("mali") ||
                  adapter.contains("xclipse") || adapter.contains("powervr") || adapter.contains("tegra");
    const double scale = mobile ? 1.5 : 2.0;
    t.minimumAverageDensity = std::round(t.minimumAverageDensity * scale);
    t.minimumPeakDensity = size_t(std::round(t.minimumPeakDensity * scale));
    t.minimumCoverage = std::min<size_t>(85, t.minimumCoverage + (mobile ? 10 : 20));
    t.allowHighDensityCoverageRelax = false;
    return t;
}

AutoThresholds appleAutoThresholds(size_t shaderTypes, bool potato, int family,
                                   std::string_view adapter) {

    if (!family && !adapter.empty()) return computeAutoThresholds(shaderTypes, potato, adapter);
    auto t = computeAutoThresholds(shaderTypes, potato, "apple");
    if (family >= 1 && family <= 5) {
        t.minimumAverageDensity = std::round(t.minimumAverageDensity * 0.70);
        t.minimumPeakDensity = size_t(std::round(t.minimumPeakDensity * 0.70));
    }
    return t;
}

size_t effectiveMinimumCoverage(const AutoThresholds& thresholds, size_t replayCount,
                                double averageDensity, size_t peakDensity, size_t shaderTypes) {
    size_t required = thresholds.minimumCoverage;
    if (!thresholds.allowHighDensityCoverageRelax || shaderTypes <= kShaderVarietyThreshold ||
        replayCount < kMinRelaxReplayObjects || averageDensity < thresholds.minimumAverageDensity ||
        thresholds.minimumPeakDensity == 0) {
        return required;
    }
    const double peakRatio = static_cast<double>(peakDensity) / static_cast<double>(thresholds.minimumPeakDensity);
    if (peakRatio <= 2.5) return required;
    const double ramp = std::clamp((peakRatio - 2.5) / 1.0, 0.0, 1.0);
    const size_t reduction = static_cast<size_t>(std::round(static_cast<double>(kMaxShaderCoverageRelax) * ramp));
    return required > reduction ? std::max<size_t>(40, required - reduction) : 40;
}
}
