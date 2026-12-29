#pragma once

#include <Geode/platform/cplatform.h>

class PlayLayer;
namespace cocos2d { class CCSprite; }

namespace gdopti::gpu {
#ifdef GEODE_IS_WINDOWS
bool startLivePixelDiff(PlayLayer& layer, bool& standaloneRenderEnabled);
void stopLivePixelDiff();
bool isLivePixelDiffActive();
bool isLivePixelDiffStockPass();
bool isDiffBackground(cocos2d::CCSprite* sprite);
void useFrameBackgroundCrop(cocos2d::CCSprite* sprite);
bool pairedDiffRequested();
bool detachedDiffRequested();
#else
inline bool startLivePixelDiff(PlayLayer&, bool&) { return false; }
inline void stopLivePixelDiff() {}
inline bool isLivePixelDiffActive() { return false; }
inline bool isLivePixelDiffStockPass() { return false; }
inline bool isDiffBackground(cocos2d::CCSprite*) { return false; }
inline void useFrameBackgroundCrop(cocos2d::CCSprite*) {}
inline bool pairedDiffRequested() { return false; }
inline bool detachedDiffRequested() { return false; }
#endif
}
