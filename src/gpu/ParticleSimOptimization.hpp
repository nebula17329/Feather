#pragma once

class GJBaseGameLayer;

namespace gdopti::gpu {
void startParticleWorkers();
void stopParticleWorkers();
void reportParticleWorkers();
bool stageParticles(GJBaseGameLayer* layer, float dt);
void endParticleStage();
}
