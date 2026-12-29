#pragma once

#include <cstddef>

namespace gdopti {

enum class TriggerOverrideMode : int {
    Normal = 0,
    Off = 1,
    Instant = 2,
};

bool isSafeModeActive();

size_t activeTriggerOverrideCount();

}
