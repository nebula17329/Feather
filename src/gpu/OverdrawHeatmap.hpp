#pragma once

#include <Geode/platform/cplatform.h>

namespace gdopti::gpu {
#ifdef GEODE_IS_WINDOWS
bool isOverdrawHeatmapActive();
#else
inline bool isOverdrawHeatmapActive() { return false; }
#endif
}
