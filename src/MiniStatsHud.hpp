#pragma once

#include "GraphicsSettings.hpp"

class PlayLayer;
namespace cocos2d { class CCLabelBMFont; }

namespace gdopti {
void beginLevelLoad(PlayLayer& layer);
void finishLevelLoad(PlayLayer& layer);
void clearLevelVisuals(const PlayLayer& layer);
void refreshMiniStatsHud();
Graphics levelGraphics(const PlayLayer& layer);
cocos2d::CCLabelBMFont* miniStatsHud(const PlayLayer& layer);
}
