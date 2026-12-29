#include "EditorSpeedup.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/GJSpriteColor.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>

#include <array>
#include <bit>
#include <cfenv>
#include <charconv>
#include <cstring>
#include <memory>

using namespace geode::prelude;
using feather::editor::matchesNativeCode;

namespace {

struct ColorKey {
    int channel = 0;
    bool main = false;
    bool custom = false;
    bool hsv = false;
    uint8_t hsvFlags = 0;
    std::array<uint32_t, 3> components{};
    std::array<short, 10> groups{};
    short count = 0;

    bool operator==(const ColorKey&) const = default;
};

struct ColorKeyEntry {
    ColorKey key;
    std::string text;
};

struct NumberEntry {
    uint64_t bits;
    std::array<char, 32> text;
    size_t size = 0;
};

struct Serialization {
    static constexpr size_t colorSlots = 8192;
    std::array<ColorKeyEntry, colorSlots> colors;
    std::array<NumberEntry, 8192> numbers;
    size_t hits = 0;
    size_t misses = 0;
    size_t numberHits = 0;
    bool cacheNumbers = std::fegetround() == FE_TONEAREST;
};

thread_local Serialization* serializing = nullptr;
Hook* colorKeyHook = nullptr;

struct LegacyWriter {
    size_t size;
    size_t capacity;
    char* data;
};

struct LegacyStringRef {
    const char* data;
    size_t size;
};

template<class Argument>
using Write = LegacyWriter* (*)(LegacyWriter*, Argument);

template<class Argument>
struct WriterImport {
    Write<Argument> native = nullptr;
    Patch* patch = nullptr;
    uintptr_t slot;

    bool enable(uintptr_t first, uintptr_t end, uint64_t signature, Write<Argument> callback) {
        auto* address = reinterpret_cast<Write<Argument>*>(base::get() + slot);
        if (patch) return *address == native && patch->enable().isOk();
        const auto cocos = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"libcocos2d.dll"));
        if (!cocos || reinterpret_cast<uintptr_t>(*address) != cocos + first ||
            !matchesNativeCode(cocos + first, cocos + end, signature)) return false;
        native = *address;
        std::array<uint8_t, sizeof(callback)> bytes;
        std::memcpy(bytes.data(), &callback, bytes.size());
        auto result = Mod::get()->patch(address, bytes);
        if (result.isErr()) return false;
        patch = result.unwrap();
        return true;
    }

    void disable() {
        if (patch && patch->isEnabled()) (void)patch->disable();
    }
};

WriterImport<int> intWriter{.slot = 0x6d0040};
WriterImport<double> doubleWriter{.slot = 0x6ced20};
WriterImport<const LegacyStringRef*> stringWriter{.slot = 0x6d0038};

bool fits(const LegacyWriter& writer, size_t count) {
    return writer.size < writer.capacity && count < writer.capacity - writer.size;
}

LegacyWriter* writeInt(LegacyWriter* writer, int value) {
    if (!serializing || !fits(*writer, 11)) return intWriter.native(writer, value);
    auto* start = writer->data + writer->size;
    writer->size += std::to_chars(start, start + 11, value).ptr - start;
    return writer;
}

LegacyWriter* writeString(LegacyWriter* writer, const LegacyStringRef* value) {
    if (!serializing || !value->data) return stringWriter.native(writer, value);
    const auto size = value->size ? value->size : std::strlen(value->data);
    if (!fits(*writer, size)) return stringWriter.native(writer, value);
    std::memmove(writer->data + writer->size, value->data, size);
    writer->size += size;
    return writer;
}

LegacyWriter* writeDouble(LegacyWriter* writer, double value) {
    auto* cache = serializing;
    if (!cache || !cache->cacheNumbers) return doubleWriter.native(writer, value);
    const auto bits = std::bit_cast<uint64_t>(value);
    const auto index = (bits ^ (bits >> 27) ^ (bits >> 41) ^ (bits >> 51)) & (cache->numbers.size() - 1);
    auto& entry = cache->numbers[index];
    if (entry.size && entry.bits == bits && fits(*writer, entry.size)) {
        std::memcpy(writer->data + writer->size, entry.text.data(), entry.size);
        writer->size += entry.size;
        ++cache->numberHits;
        return writer;
    }
    const auto start = writer->size;
    const auto result = doubleWriter.native(writer, value);
    const auto length = writer->size - start;
    if (length && length <= entry.text.size()) {
        std::memcpy(entry.text.data(), writer->data + start, length);
        entry.bits = bits;
        entry.size = length;
    }
    return result;
}

struct ScopedWriters {
    bool integer = false, floating = false, string = false;

    ScopedWriters() {
        const auto cocos = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"libcocos2d.dll"));
        if (!cocos || !matchesNativeCode(cocos + 0x16590, cocos + 0x165ab, 0xb56cca6ecc3e0b33ull)) return;
        integer = intWriter.enable(0x17ec0, 0x17edc, 0x83d4b5ef1445a28ull, &writeInt);
        floating = doubleWriter.enable(0x17ee0, 0x17f20, 0xb0b61b5d52dd3e69ull, &writeDouble);
        string = stringWriter.enable(0x41380, 0x413ee, 0x7c5dcfb1cd279131ull, &writeString);
    }

    ~ScopedWriters() {
        if (integer) intWriter.disable();
        if (floating) doubleWriter.disable();
        if (string) stringWriter.disable();
    }
};

size_t indexFor(const ColorKey& key) {
    uint64_t hash = std::hash<int>{}(key.channel);
    const auto mix = [&](uint32_t value) { hash = std::rotl(hash, 19) ^ (value * 0x9e3779b185ebca87ull); };
    mix(key.main | (key.custom << 1) | (key.hsv << 2) | (key.hsvFlags << 3) | (key.count << 5));
    if (key.hsv) for (const auto value : key.components) mix(value);
    for (int i = 0; i < key.count; ++i) mix(static_cast<uint16_t>(key.groups[i]));
    return (hash ^ (hash >> 33) ^ (hash >> 17)) & (Serialization::colorSlots - 1);
}
}

class $modify(EditorColorKey, GameObject) {
    static void onModify(auto& self) {
        const auto baseAddress = base::get();
        const bool stock = matchesNativeCode(baseAddress + 0x299db0, baseAddress + 0x29a207, 0x5b4b8986ede6fa92ull);
        for (auto& [name, hook] : self.m_hooks) {
            hook->setAutoEnable(false);
            if (stock) colorKeyHook = hook.get();
        }
    }

    std::string getColorKey(bool main, bool colorGroups) {
        auto* cache = serializing;
        if (!cache || !colorGroups || m_colorGroupCount < 0 || m_colorGroupCount > 10 ||
            (m_colorGroupCount && !m_colorGroups)) {
            return GameObject::getColorKey(main, colorGroups);
        }
        const bool useMain = main || m_customSpriteColor;
        const auto* color = useMain ? m_baseColor : m_detailColor;
        if (!color) return GameObject::getColorKey(main, colorGroups);
        const auto channel = color->m_colorID ? color->m_colorID : color->m_defaultColorID;

        if (!useMain && channel == 1012) return GameObject::getColorKey(main, colorGroups);
        ColorKey key{.channel = channel, .main = useMain, .custom = m_customSpriteColor, .hsv = color->m_usesHSV};
        if (key.hsv) {
            const auto& hsv = color->m_hsv;
            key.components = {std::bit_cast<uint32_t>(hsv.h), std::bit_cast<uint32_t>(hsv.s),
                              std::bit_cast<uint32_t>(hsv.v)};
            key.hsvFlags = hsv.absoluteSaturation | (hsv.absoluteBrightness << 1);
        }
        key.count = m_colorGroupCount;
        if (key.count) std::memcpy(key.groups.data(), m_colorGroups, key.count * sizeof(short));
        auto& entry = cache->colors[indexFor(key)];
        if (entry.key == key && !entry.text.empty()) {
            ++cache->hits;
            return entry.text;
        }
        ++cache->misses;
        auto result = GameObject::getColorKey(main, colorGroups);
        entry = {.key = key, .text = result};
        return result;
    }
};

class $modify(EditorSerializationLayer, LevelEditorLayer) {
    std::string getLevelString() {
        if (serializing || !feather::editor::enabled(this) || !m_objects || m_objects->data->num < 12000) {
            return LevelEditorLayer::getLevelString();
        }
        auto cache = std::unique_ptr<Serialization>(new (std::nothrow) Serialization);
        if (!cache) return LevelEditorLayer::getLevelString();
        const ScopedWriters writers;
        struct Scope {
            bool colorKeys;
            ~Scope() {
                serializing = nullptr;
                if (colorKeys) (void)colorKeyHook->disable();
            }
        } scope{colorKeyHook && colorKeyHook->enable().isOk()};
        serializing = cache.get();
        auto result = LevelEditorLayer::getLevelString();
        if (Mod::get()->getLaunchFlag("profile-editor")) {
            log::info("Level editor serializer fast path: colorKeyHits={} colorKeyMisses={} numberHits={} "
                      "intWriter={} floatWriter={} stringWriter={}", cache->hits, cache->misses, cache->numberHits,
                      writers.integer, writers.floating, writers.string);
        }
        return result;
    }
};
