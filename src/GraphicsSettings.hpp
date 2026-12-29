#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace gdopti {
enum class UpscaleFilter : int { Bilinear = 0, Nearest = 1 };
enum class AntiAliasing : int { Off = 0, Low = 1, High = 2 };

struct CustomGraphics {
    int shaderPercent = 100;
    int worldPercent = 100;
    UpscaleFilter upscale = UpscaleFilter::Bilinear;
    int sharpness = 0;
    AntiAliasing aa = AntiAliasing::Off;
    bool skipGuards = false;
    bool tightSprites = false;
    bool halfResAdditive = false;
    bool stripParticles = false;
    bool stripGlow = false;
    bool cullDeco = false;
    bool fp32Math = false;

    bool operator==(const CustomGraphics&) const = default;
};

struct GraphicsProfile {
    std::string name = "Custom";
    CustomGraphics settings{};

    bool operator==(const GraphicsProfile&) const = default;
};

struct Graphics {
    static constexpr int kPotato = 0;
    static constexpr int kPerf = 1;
    static constexpr int kExact = 2;
    static constexpr int kCustom = 3;

    int preset = kExact;
    int shaderPercent = 100;
    int worldPercent = 100;
    UpscaleFilter upscale = UpscaleFilter::Bilinear;
    int sharpness = 0;
    AntiAliasing aa = AntiAliasing::Off;
    bool skipGuards = false;
    bool tightSprites = false;
    bool halfResAdditive = false;
    bool stripParticles = false;
    bool stripGlow = false;
    bool cullDeco = false;
    bool fp32Math = false;

    static constexpr Graphics fromPreset(int step) {
        switch (step) {
            case kPotato: return {kPotato, 50, 50, UpscaleFilter::Bilinear, 0, AntiAliasing::Off, true, true, false, true, true, true, false};
            case kPerf:   return {kPerf, 50, 100, UpscaleFilter::Bilinear, 0, AntiAliasing::Off, true, true, false, false, false, false, false};
            default:      return {kExact, 100, 100, UpscaleFilter::Bilinear, 0, AntiAliasing::Off, false, false, false, false, false, false, false};
        }
    }
    static constexpr Graphics fromCustom(const CustomGraphics& c) {
        return {kCustom, c.shaderPercent, c.worldPercent, c.upscale, c.sharpness, c.aa,
                c.skipGuards, c.tightSprites, c.halfResAdditive,
                c.stripParticles, c.stripGlow, c.cullDeco, c.fp32Math};
    }
    static constexpr CustomGraphics customFromPreset(int step) {
        const auto g = fromPreset(step);
        return {g.shaderPercent, g.worldPercent, g.upscale, g.sharpness, g.aa,
                g.skipGuards, g.tightSprites, g.halfResAdditive,
                g.stripParticles, g.stripGlow, g.cullDeco, g.fp32Math};
    }
    constexpr bool isCustom() const { return preset == kCustom; }
    constexpr bool needsWorldTarget() const {
        return worldPercent < 100 || sharpness > 0 || aa != AntiAliasing::Off;
    }
    constexpr std::string_view name() const {
        constexpr std::string_view names[]{"Potato", "Perf", "Exact", "Custom"};
        return names[(preset >= 0 && preset <= kCustom) ? preset : kExact];
    }
    bool operator==(const Graphics&) const = default;
};

struct GraphicsSettingValue {
    int preset = Graphics::kExact;
    CustomGraphics custom{};
    bool customInitialized = false;
    std::string customProfile;

    Graphics resolved() const {
        return preset == Graphics::kCustom ? Graphics::fromCustom(custom) : Graphics::fromPreset(preset);
    }
    bool operator==(const GraphicsSettingValue&) const = default;
};

Graphics graphicsSettings();
CustomGraphics savedCustomGraphics();

std::vector<GraphicsProfile> allCustomGraphicsProfiles();
std::vector<std::string> allCustomGraphicsProfileNames();
std::string activeGlobalCustomProfileName();
bool hasCustomGraphicsProfile(std::string_view name);
CustomGraphics customGraphicsForProfile(std::string_view name);

void openCustomGraphicsPopup(std::string_view profileName = {},
                             std::function<void(const std::string&)> onSaved = {});

void onGraphicsProfilesChanged(std::function<void()> callback);
void notifyGraphicsProfilesChanged();
}
