#pragma once

class PlayLayer;
namespace cocos2d { class CCNode; class CCRenderTexture; }
class GameObject;

namespace gdopti::gpu {

bool reducedShaderStorage(const cocos2d::CCRenderTexture& render, int& width, int& height);
bool matchesReducedShaderViewport(int width, int height);
bool isWorldComposite(const cocos2d::CCNode* node);
bool canStripPotatoDecoration(const GameObject& object);
void stripPotatoNativeDecorations(PlayLayer& layer);
void startPotatoShader(PlayLayer& layer);
void stopPotatoShader(const PlayLayer& layer);
}
