#pragma once

#include <Geode/platform/cplatform.h>

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

class DS_Dictionary;

namespace feather::saves {
using Clock = std::chrono::steady_clock;

inline double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

struct CodecTimes {
    double serialize = 0;
    double write = 0;
    double flush = 0;
    double verify = 0;
    double backupCopy = 0;
    double backupFlush = 0;
    double backupMove = 0;
    double backupWait = 0;
    double roundTrip = 0;
    bool literal = false;
    double primaryMove = 0;
    size_t xmlBytes = 0;
    size_t encodedBytes = 0;
    double file = 0;
    double xml = 0;
    double codec = 0;
    double base64 = 0;
    double xorTime = 0;
    double compression = 0;
    int compressionLevel = 0;
    bool fastPath = false;
};

bool isPrimary(std::string_view file);
bool isSave(std::string_view file);
std::optional<std::string> decode(const unsigned char* data, int size, CodecTimes* timing);
std::optional<std::string> decodeLevelString(std::string_view data);
std::optional<std::string> encodeLevelString(std::string_view data);
#ifdef GEODE_IS_WINDOWS
bool save(DS_Dictionary& dict, const char* name, CodecTimes* timing);
#endif
}
