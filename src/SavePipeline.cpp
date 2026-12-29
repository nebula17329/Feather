#include "SavePipeline.hpp"

#include <libdeflate.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>

#ifdef GEODE_IS_WINDOWS
#include <Geode/Geode.hpp>
#include <Geode/loader/Dirs.hpp>
#include <Geode/cocos/support/zip_support/ZipUtils.h>
#include "SaveLiterals.hpp"
#include <atomic>
#include <future>
#include <filesystem>
#include <mutex>
#include <utility>

using namespace geode::prelude;
#endif

namespace feather::saves {
namespace {
constexpr unsigned char xorKey = 11;
constexpr size_t maxFastXmlBytes = 512 * 1024 * 1024;
constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
template<unsigned char Key>
constexpr unsigned char padding = '=' ^ Key;
template<unsigned char Key>
constexpr auto encodeTable = [] {
    std::array<char, 64> table{};
    for (size_t i = 0; i < table.size(); ++i) table[i] = alphabet[i] ^ Key;
    return table;
}();
template<unsigned char Key>
constexpr auto decodeTable = [] {
    std::array<unsigned char, 256> table{};
    table.fill(0xff);
    for (size_t i = 0; i < alphabet.size(); ++i) table[alphabet[i] ^ Key] = static_cast<unsigned char>(i);
    return table;
}();

struct Timer {
    double* total;
    Clock::time_point start;
    explicit Timer(double* value) : total(value), start(value ? Clock::now() : Clock::time_point{}) {}
    ~Timer() { if (total) *total += elapsed(start); }
};

template<unsigned char Key>
std::string encode64(const unsigned char* bytes, size_t size) {
    std::string encoded;
    encoded.resize_and_overwrite((size + 2) / 3 * 4, [&](char* out, size_t length) {
        while (size >= 3) {
            out[0] = encodeTable<Key>[bytes[0] >> 2];
            out[1] = encodeTable<Key>[((bytes[0] & 3) << 4) | (bytes[1] >> 4)];
            out[2] = encodeTable<Key>[((bytes[1] & 15) << 2) | (bytes[2] >> 6)];
            out[3] = encodeTable<Key>[bytes[2] & 63];
            bytes += 3;
            size -= 3;
            out += 4;
        }
        if (size) {
            const unsigned second = size == 2 ? bytes[1] : 0;
            out[0] = encodeTable<Key>[bytes[0] >> 2];
            out[1] = encodeTable<Key>[((bytes[0] & 3) << 4) | (second >> 4)];
            out[2] = size == 2 ? encodeTable<Key>[(second & 15) << 2] : padding<Key>;
            out[3] = padding<Key>;
        }
        return length;
    });
    return encoded;
}

template<unsigned char Key>
std::string decode64(const unsigned char* input, size_t size) {
    const auto* last = input + size - 4;
    const size_t padCount = (last[3] == padding<Key>) + (last[2] == padding<Key>);
    std::string compressed;
    compressed.resize_and_overwrite(size / 4 * 3 - padCount, [&](char* out, size_t length) -> size_t {
        unsigned invalid = 0;
        for (; input != last; input += 4, out += 3) {
            const unsigned a = decodeTable<Key>[input[0]];
            const unsigned b = decodeTable<Key>[input[1]];
            const unsigned c = decodeTable<Key>[input[2]];
            const unsigned d = decodeTable<Key>[input[3]];
            invalid |= a | b | c | d;
            out[0] = static_cast<char>((a << 2) | (b >> 4));
            out[1] = static_cast<char>((b << 4) | (c >> 2));
            out[2] = static_cast<char>((c << 6) | d);
        }
        const unsigned a = decodeTable<Key>[last[0]];
        const unsigned b = decodeTable<Key>[last[1]];
        const unsigned c = padCount < 2 ? decodeTable<Key>[last[2]] : 0;
        const unsigned d = padCount == 0 ? decodeTable<Key>[last[3]] : 0;
        if ((invalid | a | b | c | d) > 63 ||
            (padCount == 2 && (last[3] != padding<Key> || (b & 15))) ||
            (padCount == 1 && (c & 3))) return 0;
        out[0] = static_cast<char>((a << 2) | (b >> 4));
        if (padCount < 2) out[1] = static_cast<char>((b << 4) | (c >> 2));
        if (padCount == 0) out[2] = static_cast<char>((c << 6) | d);
        return length;
    });
    return compressed;
}

template<unsigned char Key>
std::string compress(std::string_view input, int level, CodecTimes* timing) {
    std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)>
        compressor(libdeflate_alloc_compressor(level), libdeflate_free_compressor);
    if (!compressor) return {};
    const size_t bound = libdeflate_gzip_compress_bound(compressor.get(), input.size());
    const auto buffer = std::make_unique_for_overwrite<unsigned char[]>(bound);
    size_t size;
    {
        Timer timer(timing ? &timing->compression : nullptr);
        size = libdeflate_gzip_compress(compressor.get(), input.data(), input.size(), buffer.get(), bound);
    }
    if (!size) return {};
    Timer timer(timing ? &timing->base64 : nullptr);
    return encode64<Key>(buffer.get(), size);
}

template<unsigned char Key>
std::optional<std::string> decodeGzip(const unsigned char* data, size_t size, CodecTimes* timing) {
    if (!data || size < 28 || size % 4) return std::nullopt;
    try {
        std::string packed;
        {
            Timer timer(timing ? &timing->base64 : nullptr);
            packed = decode64<Key>(data, size);
        }
        if (packed.size() < 20 || !std::string_view(packed).starts_with("\x1f\x8b\x08")) return std::nullopt;
        uint32_t outputSize;
        std::memcpy(&outputSize, packed.data() + packed.size() - sizeof(outputSize), sizeof(outputSize));
        if (!outputSize || outputSize > maxFastXmlBytes) return std::nullopt;

        Timer timer(timing ? &timing->compression : nullptr);
        std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)>
            decompressor(libdeflate_alloc_decompressor(), libdeflate_free_decompressor);
        if (!decompressor) return std::nullopt;
        std::string decoded;
        decoded.resize_and_overwrite(outputSize, [&](char* out, size_t length) -> size_t {
            size_t consumed = 0;
            const auto result = libdeflate_gzip_decompress_ex(decompressor.get(), packed.data(), packed.size(),
                out, length, &consumed, nullptr);
            return result == LIBDEFLATE_SUCCESS && consumed == packed.size() ? length : 0;
        });
        if (decoded.empty()) return std::nullopt;
        if (timing) timing->fastPath = true;
        return decoded;
    } catch (const std::bad_alloc&) {
        return std::nullopt;
    }
}

#ifdef GEODE_IS_WINDOWS
std::atomic_uint nextFile = 0;
namespace fs = std::filesystem;

struct TemporaryFile {
    fs::path path;
    bool owned = false;
    ~TemporaryFile() { if (owned) DeleteFileW(path.c_str()); }
};

struct FileHandle {
    HANDLE handle;
    void close() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(std::exchange(handle, INVALID_HANDLE_VALUE));
    }
    ~FileHandle() { close(); }
};

bool writeAndVerify(HANDLE file, std::string_view bytes, CodecTimes* timing) {
    constexpr size_t writeChunk = 4 * 1024 * 1024;
    auto start = timing ? Clock::now() : Clock::time_point{};
    for (size_t offset = 0; offset < bytes.size();) {
        const auto count = static_cast<DWORD>(std::min(writeChunk, bytes.size() - offset));
        DWORD written = 0;
        if (!WriteFile(file, bytes.data() + offset, count, &written, nullptr) || written != count) return false;
        offset += written;
    }
    if (timing) timing->write = elapsed(start);
    {
        Timer timer(timing ? &timing->flush : nullptr);
        if (!FlushFileBuffers(file)) return false;
    }
    Timer timer(timing ? &timing->verify : nullptr);
    if (!SetFilePointerEx(file, LARGE_INTEGER{}, nullptr, FILE_BEGIN)) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || std::cmp_not_equal(size.QuadPart, bytes.size())) return false;
    std::array<char, 64 * 1024> buffer;
    for (size_t offset = 0; offset < bytes.size();) {
        const auto count = static_cast<DWORD>(std::min(buffer.size(), bytes.size() - offset));
        DWORD read = 0;
        if (!ReadFile(file, buffer.data(), count, &read, nullptr) || read != count ||
            std::memcmp(bytes.data() + offset, buffer.data(), count) != 0) return false;
        offset += read;
    }
    return true;
}

std::mutex publishMutex;

bool prepareBackup(const fs::path& live, TemporaryFile& backup, CodecTimes* timing) {
    {
        const FileHandle reserve{CreateFileW(backup.path.c_str(), GENERIC_WRITE, 0,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
        if (reserve.handle == INVALID_HANDLE_VALUE) return false;
        backup.owned = true;
    }
    {
        Timer timer(timing ? &timing->backupCopy : nullptr);
        if (!CopyFileW(live.c_str(), backup.path.c_str(), FALSE)) return false;
    }
    {
        const FileHandle copy{CreateFileW(backup.path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
        Timer timer(timing ? &timing->backupFlush : nullptr);
        if (copy.handle == INVALID_HANDLE_VALUE || !FlushFileBuffers(copy.handle)) return false;
    }
    return true;
}

std::string encodeSave(const std::string& xml, CodecTimes* timing) {
    constexpr int compressionLevel = 1;
    std::string encoded;
    if (xml.size() <= maxFastXmlBytes) {
        Timer timer(timing ? &timing->codec : nullptr);
        try {
            std::string packed;
            {
                Timer gzip(timing ? &timing->compression : nullptr);
                packed = literal::gzip(xml);
            }
            if (!packed.empty()) {
                Timer verify(timing ? &timing->roundTrip : nullptr);
                if (!literal::matches(packed, xml)) packed.clear();
            }
            if (!packed.empty()) {
                Timer base64(timing ? &timing->base64 : nullptr);
                encoded = encode64<xorKey>(reinterpret_cast<const unsigned char*>(packed.data()), packed.size());
                if (timing) timing->literal = true;
            }
        } catch (const std::bad_alloc&) {

        }
        if (encoded.empty()) encoded = compress<xorKey>(xml, compressionLevel, timing);
    }
    if (encoded.empty()) {
        if (timing) timing->codec = timing->compression = timing->base64 = 0;
        return ZipUtils::compressString(xml, true, compressionLevel, xorKey);
    }
    if (timing) {
        timing->compressionLevel = timing->literal ? -1 : compressionLevel;
        timing->fastPath = true;
    }
    return encoded;
}

bool publish(std::string_view name, const std::string& xml, CodecTimes* timing) {
    const fs::path directory(dirs::getSaveDir().native());
    if (directory.empty()) return false;
    const auto live = directory / name;
    auto previous = live;
    previous.replace_filename(live.stem().wstring() + L"2.dat");
    const auto id = std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(nextFile++);
    TemporaryFile stage{directory / (L"FeatherSave-" + id + L".tmp")};
    const FileHandle file{CreateFileW(stage.path.c_str(), GENERIC_WRITE | GENERIC_READ,
        FILE_SHARE_DELETE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
    if (file.handle == INVALID_HANDLE_VALUE) return false;
    stage.owned = true;

    const std::lock_guard lock(publishMutex);
    TemporaryFile backup{directory / (L"FeatherSave-" + id + L".bak.tmp")};

    FileHandle source{CreateFileW(live.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    const bool exists = source.handle != INVALID_HANDLE_VALUE;
    if (!exists && GetLastError() != ERROR_FILE_NOT_FOUND) return false;
    std::future<bool> pending;
    if (exists && xml.size() >= 1024 * 1024) {
        try {
            pending = std::async(std::launch::async, [&] { return prepareBackup(live, backup, timing); });
        } catch (const std::system_error&) {

        }
    }
    const auto bytes = encodeSave(xml, timing);
    if (timing) timing->encodedBytes = bytes.size();
    if (bytes.empty() || !writeAndVerify(file.handle, bytes, timing)) return false;

    constexpr DWORD replace = MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH;
    if (exists) {
        {
            Timer timer(timing ? &timing->backupWait : nullptr);
            const bool ready = pending.valid() ? pending.get() : prepareBackup(live, backup, timing);
            if (!ready) return false;
        }
        Timer timer(timing ? &timing->backupMove : nullptr);
        if (!MoveFileExW(backup.path.c_str(), previous.c_str(), replace)) return false;
        backup.owned = false;
        source.close();
    }
    Timer timer(timing ? &timing->primaryMove : nullptr);
    if (!MoveFileExW(stage.path.c_str(), live.c_str(), exists ? replace : MOVEFILE_WRITE_THROUGH)) return false;
    stage.owned = false;
    return true;
}
#endif
}

bool isPrimary(std::string_view file) {
    return file == "CCGameManager.dat" || file == "CCLocalLevels.dat";
}

bool isSave(std::string_view file) {
    return isPrimary(file) || file == "CCGameManager2.dat" || file == "CCLocalLevels2.dat";
}

std::optional<std::string> decode(const unsigned char* data, int size, CodecTimes* timing) {
    if (size < 0) return std::nullopt;
    return decodeGzip<xorKey>(data, static_cast<size_t>(size), timing);
}

std::optional<std::string> decodeLevelString(std::string_view data) {
    if (data.size() > maxFastXmlBytes || !data.starts_with("H4sI")) return std::nullopt;
    return decodeGzip<0>(reinterpret_cast<const unsigned char*>(data.data()), data.size(), nullptr);
}

std::optional<std::string> encodeLevelString(std::string_view data) {
    constexpr int levelCompression = 6;
    if (data.size() > maxFastXmlBytes || data.empty()) return std::nullopt;
    try {
        auto encoded = compress<0>(data, levelCompression, nullptr);
        if (!encoded.empty()) return encoded;
    } catch (const std::bad_alloc&) {
    }
    return std::nullopt;
}

#ifdef GEODE_IS_WINDOWS
bool save(DS_Dictionary& dict, const char* name, CodecTimes* timing) {
    try {
        const auto start = timing ? Clock::now() : Clock::time_point{};
        auto xml = dict.saveRootSubDictToString();
        if (timing) {
            timing->serialize = elapsed(start);
            timing->xmlBytes = xml.size();
        }
        if (xml.empty()) return false;
        if (publish(name, xml, timing)) return true;
    } catch (const std::exception& error) {
        log::error("Could not prepare {} for safe replacement: {}", name, error.what());
        return false;
    }
    log::error("Could not stage, verify or replace {}", name);
    return false;
}
#endif
}
