#pragma once

#include <libdeflate.h>

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

namespace feather::saves::literal {

struct Code {
    unsigned bits;
    unsigned length;
};

inline constexpr auto codes = [] {
    std::array<Code, 257> table{};

    unsigned rare = 0;
    for (unsigned i = 0; i < table.size(); ++i) {
        const bool common = (i >= 'a' && i <= 'z') || (i >= 'A' && i <= 'Z') || (i >= '0' && i <= '9');
        table[i].length = common ? 6 : (i == '-' || i == '_') ? 7 : rare++ < 63 ? 13 : 14;
    }

    unsigned next = 0;
    for (unsigned length = 1; length <= 14; ++length) {
        next <<= 1;
        for (auto& c : table) {
            if (c.length != length) continue;
            for (unsigned i = 0; i < length; ++i) c.bits = (c.bits << 1) | ((next >> i) & 1);
            ++next;
        }
    }
    return table;
}();

inline bool suitable(std::string_view xml) {
    if (xml.size() < 4 * 1024 * 1024 || xml.size() > 512 * 1024 * 1024) return false;
    constexpr size_t stride = 4096;
    std::array<char, 16 * stride> sample;
    for (size_t i = 0; i < 16; ++i)
        std::memcpy(sample.data() + i * stride, xml.data() + (2 * i + 1) * (xml.size() / 32), stride);
    size_t common = 0;
    for (unsigned char c : sample) common += codes[c].length <= 7;
    if (common < sample.size() * 98 / 100) return false;
    std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)>
        compressor(libdeflate_alloc_compressor(1), libdeflate_free_compressor);
    if (!compressor) return false;
    auto trial = std::make_unique_for_overwrite<char[]>(sample.size());
    return libdeflate_deflate_compress(compressor.get(), sample.data(), sample.size(),
        trial.get(), sample.size()) >= sample.size() * 73 / 100;
}

inline std::string gzip(std::string_view xml) {
    static_assert(std::endian::native == std::endian::little);
    if (!suitable(xml)) return {};

    std::string packed;

    packed.resize_and_overwrite(xml.size() / 100 * 77 + 32, [&](char* out, size_t capacity) -> size_t {
        std::memcpy(out, "\x1f\x8b\x08\0\0\0\0\0\0\xff", 10);
        size_t pos = 10;
        uint64_t bits = 0;
        unsigned used = 0;
        auto put = [&](Code c) {
            bits |= uint64_t(c.bits) << used;
            used += c.length;
        };
        auto drain = [&] {
            std::memcpy(out + pos, &bits, sizeof(bits));
            pos += used / 8;
            bits >>= used & ~7u;
            used &= 7;
        };
        put({5, 3});
        put({0, 5});
        put({0, 5});
        put({14, 4});
        for (unsigned n : {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1}) {
            put({n == 1 || n == 6 || n == 7 ? 2u : n == 13 || n == 14 ? 3u : 0u, 3});
            drain();
        }
        for (auto c : codes) {
            put(c.length == 6 ? Code{2, 2} : c.length == 7 ? Code{1, 2} :
                c.length == 13 ? Code{3, 3} : Code{7, 3});
            drain();
        }
        put({0, 2});
        drain();

        const auto* bytes = reinterpret_cast<const unsigned char*>(xml.data());
        size_t i = 0;

        for (; i + 4 <= xml.size(); i += 4) {
            if (pos > capacity - 24) return 0;
            put(codes[bytes[i]]);
            put(codes[bytes[i + 1]]);
            put(codes[bytes[i + 2]]);
            put(codes[bytes[i + 3]]);
            drain();
        }
        for (; i < xml.size(); ++i) put(codes[bytes[i]]);
        put(codes[256]);
        used = (used + 7) & ~7u;
        std::memcpy(out + pos, &bits, sizeof(bits));
        pos += used / 8;
        const uint32_t trailer[] = {libdeflate_crc32(0, xml.data(), xml.size()), uint32_t(xml.size())};
        std::memcpy(out + pos, trailer, sizeof(trailer));
        return pos + sizeof(trailer);
    });
    return packed;
}

inline bool matches(std::string_view packed, std::string_view xml) {
    if (packed.empty()) return false;
    std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)>
        decoder(libdeflate_alloc_decompressor(), libdeflate_free_decompressor);
    if (!decoder) return false;
    auto check = std::make_unique_for_overwrite<char[]>(xml.size());
    size_t consumed = 0;
    return libdeflate_gzip_decompress_ex(decoder.get(), packed.data(), packed.size(), check.get(),
            xml.size(), &consumed, nullptr) == LIBDEFLATE_SUCCESS && consumed == packed.size() &&
            std::memcmp(check.get(), xml.data(), xml.size()) == 0;
}
}
