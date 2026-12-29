#pragma once

class GJBaseGameLayer;
class EnterEffectInstance;
enum class GJAreaActionType;
namespace cocos2d {
class CCArray;
class CCPoint;
}

namespace gdopti {
bool linkedAreaTransformsCompatible();

struct AreaRange {
    int left, right, bottom, top;
};

bool fastDirectArea(GJBaseGameLayer* layer, cocos2d::CCArray* group, EnterEffectInstance* instance,
                    const cocos2d::CCPoint& center, GJAreaActionType type, AreaRange range, int start, bool reset);

bool replayLinkedMove(GJBaseGameLayer* layer, cocos2d::CCArray* group, EnterEffectInstance* instance,
                      const cocos2d::CCPoint& center, AreaRange range, int start, bool reset);

bool fastActiveTint(GJBaseGameLayer* layer, cocos2d::CCArray* group, EnterEffectInstance* instance,
                    const cocos2d::CCPoint& center);
}
