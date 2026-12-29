#pragma once

#include "AutoTuning.hpp"

#include <string>

namespace gdopti::gpu {
AutoThresholds levelAutoThresholds(size_t shaderTypes, bool potato);
std::string autoCalibrationSummary();
}
