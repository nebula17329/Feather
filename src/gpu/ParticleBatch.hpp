#pragma once

#include "AppleMetal.hpp"

class PlayLayer;

namespace gdopti::gpu {
struct GpuStageProfile;
#ifdef GEODE_IS_WINDOWS
void startParticleBatching(PlayLayer* layer, GpuStageProfile* profile, bool halfWorld, bool stripParticles, bool allowStreaming);
void resetParticleBatching(PlayLayer* layer);
void stopParticleBatching(PlayLayer* layer);
unsigned spriteStreamVertexArray();
void flushParticles();
void flushParticlesBeforeAtlasDraw();
extern thread_local bool particleBarrierPending;
void flushParticlesAtBarrier();
void reportParticleDraws(bool fullRun = false);
#elif defined(FEATHER_MOBILE_REPLAY)
void startParticleBatching(PlayLayer*, bool stripParticles, bool debug);
void resetParticleBatching(PlayLayer*);
void stopParticleBatching(PlayLayer*);
void pollParticleMemory(PlayLayer*);
void flushParticles();
inline void flushParticlesBeforeAtlasDraw() { flushParticles(); }
#else
inline void startParticleBatching(PlayLayer*, GpuStageProfile*, bool, bool, bool) {}
inline void resetParticleBatching(PlayLayer*) {}
inline void stopParticleBatching(PlayLayer*) {}
inline void flushParticles() {}
inline void flushParticlesBeforeAtlasDraw() {}
inline void reportParticleDraws(bool = false) {}
#endif
}
