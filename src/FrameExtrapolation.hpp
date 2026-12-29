#pragma once

class PlayLayer;
class PlayerObject;

namespace gdopti::extrap {

enum class ExtrapStatus {
    Off,
    Active,
    YieldedMhClassic,
    YieldedMhPro,
    YieldedExternal,
};

bool isEnabled();

ExtrapStatus currentStatus();

const char* megaHackConfiguredMode();

bool isActiveForDraw();

double currentAlpha();

double currentSubTickSec();

bool isExternalActive();

void notifyExternalMovingShift();

void onLevelEnter(PlayLayer* layer);
void onLevelExit(PlayLayer* layer);
void onLevelReset(PlayLayer* layer);
void onCheckpointRestore(PlayLayer* layer);
void onPause(PlayLayer* layer);
void onResume(PlayLayer* layer);
void onVisibilityFinished(PlayLayer* layer);

}
