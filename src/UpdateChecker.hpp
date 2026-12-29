#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gdopti::updates {
bool startupPending();
using Bytes = std::span<const uint8_t>;
constexpr size_t maxPackage = 64 * 1024 * 1024;
constexpr std::string_view repository = "https://github.com/nebula17329/Feather/";
constexpr std::string_view packageName = "nebula17329.feather.geode";

enum class Platform { Windows, IOS, Mac, Android32, Android64 };

constexpr std::string_view binaryName(Platform platform) {
    switch (platform) {
        case Platform::Windows: return "nebula17329.feather.dll";
        case Platform::IOS: return "nebula17329.feather.ios.dylib";
        case Platform::Mac: return "nebula17329.feather.dylib";
        case Platform::Android32: return "nebula17329.feather.android32.so";
        case Platform::Android64: return "nebula17329.feather.android64.so";
    }
    return {};
}

template <typename Version>
std::optional<Version> stableVersion(std::string const& tag) {
    auto result = Version::parse(tag);
    if (!result) return std::nullopt;
    auto const& version = result.unwrap();
    if (version.getTag() || (tag != version.toVString() && tag != version.toNonVString())) return std::nullopt;
    return version;
}

inline bool skipped(std::string_view tag, std::string_view saved, bool manual) {
    return !manual && tag == saved;
}

inline bool trustedUrl(std::string_view url, bool asset) {
    if (url.find_first_of("\\ \t\r\n") != url.npos || url.find('\0') != url.npos ||
        url.find("/../") != url.npos || url.find("%2e") != url.npos || url.find("%2E") != url.npos)
        return false;
    return url.starts_with(repository) || (asset && (
        url.starts_with("https://release-assets.githubusercontent.com/") ||
        url.starts_with("https://objects.githubusercontent.com/github-production-release-asset-")));
}

struct Asset {
    std::string name;
    std::string url;
    uint64_t size = 0;
};

inline bool matches(std::string_view name, Platform platform) {
    while (!name.empty()) {
        auto end = name.find_first_of(".-_ ");
        auto part = name.substr(0, end);
        switch (platform) {
            case Platform::Windows: if (part == "win" || part == "windows") return true; break;
            case Platform::IOS: if (part == "ios") return true; break;
            case Platform::Mac: if (part == "mac" || part == "macos") return true; break;
            case Platform::Android32: if (part == "android" || part == "android32") return true; break;
            case Platform::Android64: if (part == "android" || part == "android64") return true; break;
        }
        if (end == name.npos) break;
        name.remove_prefix(end + 1);
    }
    return false;
}

inline std::optional<Asset> selectAsset(std::span<const Asset> assets, Platform platform) {
    std::optional<Asset> fallback;
    for (auto const& asset : assets) {
        if (asset.size > maxPackage || !trustedUrl(asset.url, true)) continue;
        auto name = asset.name;
        for (char& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (!name.ends_with(".geode")) continue;
        if (matches(name, platform)) return asset;
        if (asset.name == packageName) fallback = asset;
    }
    return fallback;
}

struct Entry {
    std::string_view name;
    Bytes compressed;
    uint32_t size;
    uint32_t crc;
    bool deflated;
};

template <typename CheckEntry>
bool verifyArchive(Bytes data, Platform platform, CheckEntry check) {
    auto u16 = [data](size_t i) -> uint16_t { return data[i] | (data[i + 1] << 8); };
    auto u32 = [u16](size_t i) -> uint32_t { return u16(i) | (uint32_t(u16(i + 2)) << 16); };
    auto text = [data](size_t i, size_t n) {
        return std::string_view(reinterpret_cast<char const*>(data.data() + i), n);
    };
    if (data.size() < 22 || data.size() > maxPackage || u32(0) != 0x04034b50) return false;
    size_t end = data.size() - 22;
    while (u32(end) != 0x06054b50 || u16(end + 20) != data.size() - end - 22) {
        if (!end || data.size() - end - 22 == 65535) return false;
        --end;
    }
    size_t directory = u32(end + 16);
    unsigned count = u16(end + 10);
    if (u32(end + 4) || count != u16(end + 8) || count > 4096 ||
        directory > end || u32(end + 12) != end - directory) return false;

    size_t pos = directory;
    bool manifest = false, binary = false;
    uint64_t unpacked = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (end - pos < 46 || u32(pos) != 0x02014b50 || u16(pos + 34)) return false;
        auto flags = u16(pos + 8), method = u16(pos + 10);
        if ((flags & ~0x080e) || (method != 0 && method != 8)) return false;
        size_t length = u16(pos + 28);
        size_t record = 46 + length + u16(pos + 30) + u16(pos + 32);
        if (!length || record > end - pos) return false;
        auto name = text(pos + 46, length);
        if (name.starts_with('/') || name.starts_with("../") || name.find("/../") != name.npos ||
            name == ".." || name.ends_with("/..") || name.starts_with("./") || name.find("/./") != name.npos ||
            name.find_first_of("\\:") != name.npos || name.find('\0') != name.npos) return false;

        size_t local = u32(pos + 42);
        if (local > directory || directory - local < 30 || u32(local) != 0x04034b50 ||
            u16(local + 6) != flags || u16(local + 8) != method || u16(local + 26) != length) return false;
        size_t header = 30 + length + u16(local + 28);
        if (header > directory - local || text(local + 30, length) != name) return false;
        auto crc = u32(pos + 16), packed = u32(pos + 20), size = u32(pos + 24);
        if (packed > directory - local - header || (!method && packed != size) ||
            size > maxPackage || (unpacked += size) > 4 * maxPackage) return false;

        size_t fields = local + 14;
        if (flags & 8) {
            fields = local + header + packed;
            if (directory - fields < 12) return false;
            if (u32(fields) == 0x08074b50) fields += 4;
        }
        if (directory - fields < 12 || u32(fields) != crc ||
            u32(fields + 4) != packed || u32(fields + 8) != size) return false;
        if (name == "mod.json") {
            if (manifest || !size || size > 1024 * 1024) return false;
            manifest = true;
        }
        if (name == binaryName(platform)) {
            if (binary || !size) return false;
            binary = true;
        }
        if (!check(Entry{name, data.subspan(local + header, packed), size, crc, method == 8})) return false;
        pos += record;
    }
    return pos == end && manifest && binary;
}
}
