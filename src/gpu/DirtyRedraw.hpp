#pragma once

#include "AppleMetal.hpp"

#ifdef GEODE_IS_WINDOWS
namespace cocos2d {
class CCParticleSystemQuad;
}

namespace gdopti::gpu {

void noteDirtyRedrawParticleEmitter(cocos2d::CCParticleSystemQuad* emitter);

bool isDirtyRedrawScissorActive();

}
#else
namespace gdopti::gpu {
inline void noteDirtyRedrawParticleEmitter(void*) {}
inline constexpr bool isDirtyRedrawScissorActive() { return false; }
}
#endif
