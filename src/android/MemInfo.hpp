#pragma once

#include <charconv>
#include <cstdint>
#include <istream>
#include <string>
#include <string_view>

namespace gdopti::android {
struct Memory {
    uint64_t totalMiB, availableMiB;
};

inline Memory parseMemInfo(std::istream& file) {
    uint64_t total = 0, free = 0, cached = 0, available = 0;
    bool haveAvailable = false;
    std::string line;
    while (std::getline(file, line)) {
        const std::string_view row(line);
        const auto colon = row.find(':');
        if (colon == row.npos) continue;
        auto key = row.substr(0, colon);
        auto pos = row.find_first_not_of(" \t", colon + 1);
        if (pos == row.npos) continue;
        uint64_t value;
        auto [end, ec] = std::from_chars(row.data() + pos, row.data() + row.size(), value);
        if (ec != std::errc{} || value > UINT64_MAX / 2) continue;
        std::string_view suffix(end, row.data() + row.size());
        if (!suffix.ends_with("kB") || suffix.find_first_not_of(" \t") != suffix.size() - 2) continue;
        if (key == "MemTotal") total = value;
        else if (key == "MemFree") free = value;
        else if (key == "Cached") cached = value;
        else if (key == "MemAvailable") {
            available = value;
            haveAvailable = true;
        }
        if (total && haveAvailable) break;
    }
    return {total / 1024, (haveAvailable ? available : free + cached) / 1024};
}
}
