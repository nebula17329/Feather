#pragma once

#include <string_view>

class PlayLayer;

namespace benchmark {
bool fullRun();
void fullRunFinished(std::string_view name, std::string_view reason);
void setupAuditReady(PlayLayer* layer);
void captureSaved(std::string_view name);
}
