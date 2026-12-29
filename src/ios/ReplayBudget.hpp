#pragma once

#include <cstdint>

namespace gdopti::ios {

inline constexpr uint64_t jetsamFloorMb = 160;

constexpr uint64_t replayAllowance(uint64_t available) {
    return available > jetsamFloorMb ? (available - jetsamFloorMb) << 18 : 0;
}

struct ReplayBudget {
    uint32_t slots, visible, page;

    constexpr uint64_t estimatedBytes() const {
        return (8ull << 20) + slots * 640ull + visible * 320ull + page * 224ull;
    }
};

constexpr ReplayBudget replayBudget(uint64_t ram, uint64_t available, uint32_t spriteBytes) {
    const uint64_t bytes = replayAllowance(available);
    if (!bytes) return {};
    const ReplayBudget tier = ram <= 2560 ? ReplayBudget{(24u << 20) / spriteBytes, 24576, 16384}
        : ram <= 3584 ? ReplayBudget{(40u << 20) / spriteBytes, 40960, 24576}
                      : ReplayBudget{(60u << 20) / spriteBytes, 65536, 32768};
    if (bytes >= tier.estimatedBytes()) return tier;
    constexpr auto fixed = ReplayBudget{}.estimatedBytes();
    if (bytes <= fixed) return {};
    const auto fit = [&](uint32_t n) {
        return uint32_t(n * (bytes - fixed) / (tier.estimatedBytes() - fixed));
    };
    if (fit(tier.visible) < 1024) return {};
    return {fit(tier.slots), fit(tier.visible), fit(tier.page)};
}

enum class Pressure { Normal, Trim, Shutdown };
struct WarningState {
    uint32_t seen = 0;
    bool trimmed = false;

    Pressure poll(uint32_t count, uint64_t available) {
        const uint32_t delta = count - seen;
        seen = count;
        if (available < 64 || delta > 1 || (delta && trimmed)) return Pressure::Shutdown;
        if (!delta) return Pressure::Normal;
        trimmed = true;
        return Pressure::Trim;
    }
};

}
