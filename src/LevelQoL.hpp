#pragma once

#include "GraphicsSettings.hpp"

#include <optional>
#include <string>

class GJGameLevel;
class PlayLayer;

namespace gdopti {

struct LevelOverride {
    int graphicsPreset = -1;
    std::string graphicsProfile;
    std::string visualFilter;

    bool hasAny() const { return graphicsPreset != -1 || !visualFilter.empty(); }
};

std::string levelOverrideKey(const GJGameLevel* level);
LevelOverride getLevelOverride(const GJGameLevel* level);
void setLevelOverride(const GJGameLevel* level, const LevelOverride& ov);
void clearLevelOverride(const GJGameLevel* level);

void openLevelOverridePopup(GJGameLevel* level, bool selectCustomPreview = false);

std::optional<Graphics> resolveLevelGraphicsOverride(const GJGameLevel* level);
std::string effectiveVisualFilter(const GJGameLevel* level);
bool hasActiveLevelOverride(const GJGameLevel* level);

void recordLevelDiagnostics(const PlayLayer& layer, const Graphics& graphics);

std::string buildDiagnosticsSummary();

}
