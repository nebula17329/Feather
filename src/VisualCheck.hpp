#pragma once

class PlayLayer;

namespace visualCheck {
void prepare();
bool afterRestart();
bool stockComparisonReady(PlayLayer* layer);
unsigned practiceDiffSecond();
}
