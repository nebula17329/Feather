#pragma once

#include <Geode/platform/cplatform.h>
#include <cstdint>
#include <string>

namespace gdopti::ios {

struct DeviceProfile {
    uint64_t physicalMemoryMb;
    int appleGpuFamily;
};
DeviceProfile deviceProfile();
#ifdef GEODE_IS_ANDROID
std::string androidAdapter();
#endif
#ifdef GEODE_IS_MACOS
std::string macAdapter();
#endif
uint64_t availableMemoryMb();
uint32_t memoryWarningCount();

#ifdef GEODE_IS_IOS

void setDirectorInterval(double seconds);
void logDisplayCadence(const std::string& summary);
void configureHighRefresh(bool enabled);
#endif
std::string hardwareProbeSummary();

}
