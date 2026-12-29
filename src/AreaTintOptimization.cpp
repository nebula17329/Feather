#include "AreaTintOptimization.hpp"
#include "Benchmark.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GameToolbox.hpp>

#include <array>
#include <bit>
#include <cstdint>
#include <utility>

using namespace geode::prelude;

namespace {
constexpr size_t cacheBits = 12;

struct ColorKey {
    uint32_t h;
    uint32_t s;
    uint32_t v;
    uint32_t rgbAndModes;

    bool operator==(const ColorKey&) const = default;
};

struct ColorEntry {
    ColorKey key;
    ccColor3B color;
    bool valid;
};

thread_local std::array<ColorEntry, 1u << cacheBits> colors{};
thread_local uint64_t hits = 0;
thread_local uint64_t misses = 0;
thread_local bool inAreaTint = false;

bool requested() {
    return Mod::get()->getLaunchFlag("area-tint-test-cache");
}

struct TintScope {
    explicit TintScope(bool enabled) : previous(std::exchange(inAreaTint, enabled)) {}
    ~TintScope() { inAreaTint = previous; }

    bool previous;
};
}

void gdopti::logAreaTintCache() {
    if (hits || misses) log::info("Area Tint HSV cache: hits={}, misses={}", hits, misses);
}

class $modify(CachedAreaTintGameLayer, GJBaseGameLayer) {
    static void onModify(auto& self) {
        if (requested()) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    void processAreaTintGroupAction(CCArray* objects, EnterEffectInstance* instance, CCPoint position, bool targetGroups) {
        static const bool enabled = Mod::get()->getSettingValue<bool>("enabled");
        const TintScope scope(enabled && benchmark::fullRun());
        GJBaseGameLayer::processAreaTintGroupAction(objects, instance, position, targetGroups);
    }
};

class $modify(CachedAreaTintColor, GameToolbox) {
    static void onModify(auto& self) {
        if (requested()) return;
        for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
    }

    static ccColor3B transformColor(const ccColor3B& color, ccHSVValue hsv) {
        if (!inAreaTint) return GameToolbox::transformColor(color, hsv);

        const ColorKey key{
            std::bit_cast<uint32_t>(hsv.h),
            std::bit_cast<uint32_t>(hsv.s),
            std::bit_cast<uint32_t>(hsv.v),
            static_cast<uint32_t>(color.r) | (static_cast<uint32_t>(color.g) << 8) |
                (static_cast<uint32_t>(color.b) << 16) |
                (static_cast<uint32_t>(hsv.absoluteSaturation) << 24) |
                (static_cast<uint32_t>(hsv.absoluteBrightness) << 25),
        };
        const uint32_t hash = (std::rotl(key.h, 7) ^ std::rotl(key.s, 13) ^ std::rotl(key.v, 19) ^
            key.rgbAndModes) * 0x9e3779b1u;
        auto& entry = colors[hash >> (32 - cacheBits)];
        if (entry.valid && entry.key == key) {
            ++hits;
            return entry.color;
        }

        ++misses;
        const auto result = GameToolbox::transformColor(color, hsv);
        entry = {key, result, true};
        return result;
    }
};
