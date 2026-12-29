#pragma once

#include <functional>
#include <string_view>

class PlayLayer;

namespace gdopti::gpu {
struct CustomEffect;

std::string_view setVisualFilter(PlayLayer& layer, std::string_view name);
void refreshGlobalVisualFilter();
void resetVisualFilterHistory(const PlayLayer& layer);
bool visualFilterHasFrame(const PlayLayer& layer);

unsigned renderFilterPreview(const CustomEffect& effect, bool hasEffect, int width, int height,
                             const std::function<void()>& drawStage);
void releaseFilterPreview();

void excludeRectFromGlobalVisualFilter(int x0, int y0, int x1, int y1);
}
