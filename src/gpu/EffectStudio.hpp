#pragma once

#include <array>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace gdopti::gpu {

inline constexpr std::array<std::string_view, 9> kBuiltInFilterNames{
    "Off", "Diff Glitch", "Rainbow Wash", "Chromatic Wave", "Neon Edge",
    "Thermal", "Game Boy", "Inverted", "Noir"
};

struct CustomEffect {
    std::string name = "My Effect";
    int hueShift = 0;
    int rainbowSpeed = 0;
    int saturation = 100;
    int contrast = 100;
    int palette = 0;
    bool invert = false;
    int waveHeight = 0;
    int waveSpeed = 40;
    int chromatic = 0;
    int diffGlitch = 0;
    int pixelate = 0;
    int neonEdge = 0;
    int scanlines = 0;
    int vignette = 0;
    int grain = 0;
    int audioReact = 0;

    void clamp();
    bool operator==(const CustomEffect&) const = default;
};

void loadCustomEffects();
const std::vector<CustomEffect>& customEffects();
const CustomEffect* findCustomEffect(std::string_view name);
std::vector<std::string> allVisualFilterNames();
bool isKnownVisualFilter(std::string_view name);
bool isBuiltInFilter(std::string_view name);

std::string activeVisualFilterSetting();
void setActiveVisualFilterSetting(std::string_view name);

void onVisualFilterConfigChanged(std::function<void()> callback);
void notifyVisualFilterConfigChanged();
void openEffectStudio(std::string_view initialSelect = {});

}
