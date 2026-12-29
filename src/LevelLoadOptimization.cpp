#include "LoadProfile.hpp"
#include "EditorSpeedup.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/GJSpriteColor.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <clocale>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <emmintrin.h>
#include <iterator>
#include <limits>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

using namespace geode::prelude;

extern "C" {
void gd_opti_tokenizer_entry();
void gd_opti_editor_tokenizer_entry();
void gd_opti_static_group_entry();
void gd_opti_property_groups_entry();
void gd_opti_base_hsv_entry();
void gd_opti_detail_hsv_entry();
uintptr_t gd_opti_tokenizer_native = 0;
uintptr_t gd_opti_tokenizer_resume = 0;
uintptr_t gd_opti_editor_tokenizer_native = 0;
uintptr_t gd_opti_editor_tokenizer_resume = 0;
uintptr_t gd_opti_static_group_resume = 0;
uintptr_t gd_opti_property_groups_absent = 0;
uintptr_t gd_opti_property_groups_present = 0;
uintptr_t gd_opti_property_groups_resume = 0;
uintptr_t gd_opti_base_hsv_absent = 0;
uintptr_t gd_opti_base_hsv_present = 0;
uintptr_t gd_opti_base_hsv_resume = 0;
uintptr_t gd_opti_detail_hsv_absent = 0;
uintptr_t gd_opti_detail_hsv_present = 0;
uintptr_t gd_opti_detail_hsv_resume = 0;
}

namespace {
constexpr size_t kMinParallelBytes = 2 * 1024 * 1024;
constexpr size_t kMaxSplitWorkers = 4;
constexpr uintptr_t kSplitOffset = 0x502d90;
constexpr uintptr_t kTokenizerStart = 0x50bc2c;
constexpr uintptr_t kTokenizerNative = 0x50bc40;
constexpr uintptr_t kTokenizerResume = 0x50be90;
constexpr uintptr_t kEditorSplitOffset = 0x1c5360;
constexpr uintptr_t kEditorTokenizerStart = 0x3efc90;
constexpr uintptr_t kEditorTokenizerNative = 0x3efc9d;
constexpr uintptr_t kEditorTokenizerResume = 0x3eff10;
constexpr size_t kPropertySlots = 606;
constexpr uintptr_t kStaticGroupTransfer = 0x33a013;
constexpr uintptr_t kStaticGroupResume = 0x33a03e;
constexpr uintptr_t kAtofImport = 0x6ce3d8;
constexpr uintptr_t kAtoiImport = 0x6ce3e8;
using ObjectStrings = std::vector<std::string>;
using Split = void(const std::string&, uintptr_t, ObjectStrings&);
using EditorSplit = void(const std::string&, const char*, ObjectStrings&);

struct EditorSetup {
    LevelEditorLayer* layer;
    const std::string* source;
    bool tokenizer;
    bool split = false;
    bool propertyReaders = false;
};

thread_local ObjectStrings* levelObjects = nullptr;
thread_local PlayLayer* tokenizerLayer = nullptr;
thread_local EditorSetup* editorSetup = nullptr;
thread_local bool useAsciiDecimals = false;
Hook* splitHook = nullptr;
bool triedSplitHook = false;

struct SplitScope {
    explicit SplitScope(ObjectStrings* output) : previous(std::exchange(levelObjects, output)) {}
    ~SplitScope() { levelObjects = previous; }
    ObjectStrings* previous;
};

void splitRange(std::string_view input, ObjectStrings& output) {
    while (!input.empty()) {
        const auto separator = input.find(';');
        output.emplace_back(input.substr(0, separator));
        if (separator == std::string_view::npos) break;
        input.remove_prefix(separator + 1);
    }
}

bool splitInParallel(std::string_view input, ObjectStrings& output) {
    const auto workers = std::min({kMaxSplitWorkers, input.size() / kMinParallelBytes + 1,
                                   static_cast<size_t>(std::thread::hardware_concurrency())});
    if (workers < 2) return false;

    std::array<size_t, kMaxSplitWorkers + 1> boundary{};
    for (size_t i = 1; i < workers; ++i) {
        const auto separator = input.find(';', input.size() * i / workers);
        boundary[i] = separator == std::string_view::npos ? input.size() : separator + 1;
    }
    boundary[workers] = input.size();

    std::array<ObjectStrings, kMaxSplitWorkers> parts;
    std::array<std::exception_ptr, kMaxSplitWorkers> failures;
    const auto splitPart = [&](size_t i) {
        try {
            const auto range = input.substr(boundary[i], boundary[i + 1] - boundary[i]);
            splitRange(range, parts[i]);
        } catch (...) {
            failures[i] = std::current_exception();
        }
    };

    try {
        {
            std::array<std::jthread, kMaxSplitWorkers - 1> threads;
            for (size_t i = 1; i < workers; ++i) threads[i - 1] = std::jthread(splitPart, i);
            splitPart(0);
        }
        if (std::ranges::any_of(failures, [](const auto& failure) { return static_cast<bool>(failure); })) return false;
        size_t count = 0;
        for (const auto& part : parts) count += part.size();
        output.reserve(count);
        for (auto& part : parts) {
            output.insert(output.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
        }
    } catch (const std::exception&) {
        output.clear();
        return false;
    }
    return true;
}

void splitObjectStrings(const std::string& input, uintptr_t unused, ObjectStrings& output) {
    if (&output == levelObjects && output.empty() && input.size() >= kMinParallelBytes &&
        splitInParallel(input, output)) {
        if (gdopti::load::requested()) {
            log::info("Load split: {} bytes, {} strings", input.size(), output.size());
        }
        return;
    }
    reinterpret_cast<Split*>(base::get() + kSplitOffset)(input, unused, output);
}

void enableSplitHook() {
    if (triedSplitHook) return;
    triedSplitHook = true;

    constexpr std::array<uint8_t, 16> prologue{0x48, 0x89, 0x5c, 0x24, 0x10, 0x55, 0x56, 0x57,
                                              0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x60};
    const auto* address = reinterpret_cast<const uint8_t*>(base::get() + kSplitOffset);
    if (!std::ranges::equal(prologue, std::span(address, prologue.size()))) {
        log::warn("The level string splitter requires the stock Geometry Dash 2.2091 Win64 implementation");
        return;
    }
    auto hook = Mod::get()->hook(const_cast<uint8_t*>(address), &splitObjectStrings,
                                "PlayLayer object string splitter");
    if (hook.isOk()) splitHook = hook.unwrap();
    else log::warn("Could not hook the level string splitter: {}", hook.unwrapErr());
}

void reserveObjects(CCArray* objects, size_t count) {
    if (!objects || !objects->data || objects->data->num || count <= objects->data->max ||
        count > std::numeric_limits<unsigned>::max()) return;

    if (auto* storage = CCArray::createWithCapacity(static_cast<unsigned>(count)); storage && storage->data) {
        std::swap(objects->data->arr, storage->data->arr);
        std::swap(objects->data->max, storage->data->max);
    }
}

bool matchesCode(uintptr_t first, uintptr_t end, uint64_t expected) {
    const auto* code = reinterpret_cast<const uint8_t*>(base::get() + first);
    uint64_t fingerprint = 0xcbf29ce484222325ull;
    for (const auto byte : std::span(code, end - first)) {
        fingerprint = (fingerprint ^ byte) * 0x100000001b3ull;
    }
    return fingerprint == expected;
}

void splitEditorObjects(const std::string& input, const char* separator, ObjectStrings& output) {
    if (editorSetup && editorSetup->source == &input && output.empty() &&
        std::string_view(separator) == ";" && splitInParallel(input, output)) {
        editorSetup->split = true;
        reserveObjects(editorSetup->layer->m_objects, output.size());
        return;
    }
    reinterpret_cast<EditorSplit*>(base::get() + kEditorSplitOffset)(input, separator, output);
}

void enableEditorSplitHook() {
    static const bool installed = [] {

        if (!matchesCode(kEditorSplitOffset, 0x1c551a, 0xa2f72f974d58835cull)) return false;
        auto result = Mod::get()->hook(reinterpret_cast<void*>(base::get() + kEditorSplitOffset),
                                      &splitEditorObjects, "Editor object string splitter");
        return result.isOk();
    }();
    (void)installed;
}

template<size_t Size>
bool installJump(uintptr_t offset, void (*callback)()) {
    static_assert(Size >= 12);
    std::array<uint8_t, Size> jump;
    jump.fill(0x90);
    jump[0] = 0x48;
    jump[1] = 0xb8;
    const auto entry = reinterpret_cast<uintptr_t>(callback);
    std::memcpy(jump.data() + 2, &entry, sizeof(entry));
    jump[10] = 0xff;
    jump[11] = 0xe0;
    auto patch = Mod::get()->patch(reinterpret_cast<void*>(base::get() + offset), jump);
    if (patch.isOk()) return true;
    log::warn("Could not install the level-load optimization at {:#x}: {}", offset, patch.unwrapErr());
    return false;
}

bool enableTokenizer() {
    static const bool installed = [] {
        if (!matchesCode(0x50bc22, 0x50bea6, 0x45c648dfb46b649dull)) {
            log::warn("The level property tokenizer requires the stock Geometry Dash 2.2091 Win64 implementation");
            return false;
        }
        const auto baseAddress = base::get();
        gd_opti_tokenizer_native = baseAddress + kTokenizerNative;
        gd_opti_tokenizer_resume = baseAddress + kTokenizerResume;
        return installJump<kTokenizerNative - kTokenizerStart>(kTokenizerStart, &gd_opti_tokenizer_entry);
    }();
    return installed;
}

bool enableEditorTokenizer() {
    static const bool installed = [] {

        if (!matchesCode(0x3efc90, 0x3eff24, 0xd913d15d7e92fad6ull)) return false;
        const auto address = base::get();
        gd_opti_editor_tokenizer_native = address + kEditorTokenizerNative;
        gd_opti_editor_tokenizer_resume = address + kEditorTokenizerResume;
        return installJump<kEditorTokenizerNative - kEditorTokenizerStart>(
            kEditorTokenizerStart, &gd_opti_editor_tokenizer_entry);
    }();
    return installed;
}

bool enablePropertyReaders() {
    static const bool installed = [] {
        if (!matchesCode(0x29a885, 0x29aa24, 0x1a800c204cece46dull) ||
            !matchesCode(0x299b20, 0x299d23, 0xc7ff57a753db70e0ull) ||
            !matchesCode(0x29b779, 0x29bee8, 0xc7d55d9e6557eae2ull)) {
            log::warn("Fast group and HSV properties require the stock Geometry Dash 2.2091 Win64 parser");
            return false;
        }
        const auto address = base::get();
        gd_opti_property_groups_absent = address + 0x29a892;
        gd_opti_property_groups_present = address + 0x29a8b5;
        gd_opti_property_groups_resume = address + 0x29aa24;
        gd_opti_base_hsv_absent = address + 0x29b7b9;
        gd_opti_base_hsv_present = address + 0x29b7de;
        gd_opti_base_hsv_resume = address + 0x29bb2c;
        gd_opti_detail_hsv_absent = address + 0x29bb7a;
        gd_opti_detail_hsv_present = address + 0x29bb9f;
        gd_opti_detail_hsv_resume = address + 0x29bee8;
        const bool groups = installJump<13>(0x29a885, &gd_opti_property_groups_entry);
        const bool baseHsv = installJump<13>(0x29b7ac, &gd_opti_base_hsv_entry);
        const bool detailHsv = installJump<13>(0x29bb6d, &gd_opti_detail_hsv_entry);
        return groups || baseHsv || detailHsv;
    }();
    return installed;
}

template<bool Terminated>
bool parseAsciiDecimal(const char* text, const char* end, double& value) noexcept {
    if (text == end) return false;
    const bool negative = *text == '-';
    const auto* cursor = text + (negative || *text == '+');
    uint64_t numerator = 0;
    size_t digits = 0, integral = 0;
    bool dot = false;
    for (; Terminated ? *cursor != '\0' : cursor != end; ++cursor) {
        const char character = *cursor;
        const auto digit = static_cast<unsigned>(character - '0');
        if (digit <= 9 && digits < 15) {
            numerator = numerator * 10 + digit;
            ++digits;
        } else if (character == '.' && !dot) {
            integral = digits;
            dot = true;
        } else {
            return false;
        }
    }
    if (!digits) return false;
    static constexpr std::array powers{1., 10., 100., 1000., 10000., 100000., 1e6, 1e7,
                                       1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};

    const double magnitude = static_cast<double>(numerator) / powers[dot ? digits - integral : 0];
    value = negative ? -magnitude : magnitude;
    return true;
}

double fastLevelAtof(const char* text) noexcept {
    double value;
    if (useAsciiDecimals && text && parseAsciiDecimal<true>(text, nullptr, value)) return value;
    return std::atof(text);
}

int fastLevelAtoi(const char* text) noexcept {
    if (useAsciiDecimals && text) {
        const bool negative = *text == '-';
        const auto* first = text + (negative || *text == '+');
        const auto* cursor = first;
        int value = 0;
        for (int digits = 0; digits != 9; ++digits, ++cursor) {
            const auto digit = static_cast<unsigned>(*cursor - '0');
            if (digit > 9) break;
            value = value * 10 + static_cast<int>(digit);
        }
        if (!*cursor && cursor != first) return negative ? -value : value;
    }
    return std::atoi(text);
}

template<class Original, class Replacement>
bool replaceLoadImport(uintptr_t offset, Original original, Replacement callback) {
    auto* import = reinterpret_cast<Original*>(base::get() + offset);
    if (*import != original) return false;
    const auto* entry = reinterpret_cast<const uint8_t*>(original);

    if (entry[0] == 0xe9 || entry[0] == 0xeb || (entry[0] == 0xff && entry[1] == 0x25)) return false;
    std::array<uint8_t, sizeof(callback)> bytes;
    std::memcpy(bytes.data(), &callback, bytes.size());
    return Mod::get()->patch(import, bytes).isOk();
}

bool enableAsciiDecimals() {
    static const bool installed = [] {
        const bool floating = replaceLoadImport(kAtofImport, &std::atof, &fastLevelAtof);
        const bool integer = replaceLoadImport(kAtoiImport, &std::atoi, &fastLevelAtoi);
        if (gdopti::load::requested()) {
            log::info("Load numeric conversions: atof={}, atoi={}", floating, integer);
        }
        return floating || integer;
    }();
    return installed;
}

bool numericParserAvailable() {
    return std::fegetround() == FE_TONEAREST && std::string_view(std::localeconv()->decimal_point) == "." &&
        enableAsciiDecimals();
}

bool enableStaticGroupTransfer() {
    static const bool installed = [] {

        if (!matchesCode(0x339530, 0x339efc, 0x49dbf8a70f7397a5ull) ||
            !matchesCode(0x339f10, 0x33a087, 0xc76a5446c803e07eull)) {
            log::warn("Static group transfer requires the stock Geometry Dash 2.2091 Win64 implementation");
            return false;
        }
        gd_opti_static_group_resume = base::get() + kStaticGroupResume;
        return installJump<kStaticGroupResume - kStaticGroupTransfer>(kStaticGroupTransfer, &gd_opti_static_group_entry);
    }();
    return installed;
}

constexpr unsigned kMinBatchedGroupSize = 512;

struct StaticGroupTransfer {
    struct Group {
        std::unordered_map<CCObject*, unsigned> removals;
    };
    struct StaticMembers {
        std::unordered_set<CCObject*> items;
        unsigned indexed = 0;
    };
    std::unordered_map<CCArray*, Group> groups;
    std::unordered_map<CCArray*, StaticMembers> staticGroups;
    bool enabled = true;

    void flush() {
        for (auto& [array, group] : groups) {
            auto& data = *array->data;
            unsigned write = 0;
            for (unsigned read = 0; read < data.num; ++read) {
                auto* obj = data.arr[read];
                const auto found = group.removals.find(obj);
                if (found != group.removals.end() && found->second) {
                    --found->second;
                    obj->release();
                } else {
                    data.arr[write++] = obj;
                }
            }
            data.num = write;
        }
        groups.clear();
    }
};

thread_local StaticGroupTransfer* staticGroupTransfer = nullptr;

bool separateGroupArrays(const GJBaseGameLayer& layer) {
    std::unordered_set<const CCArray*> seen;
    for (const auto* arrays : {&layer.m_groups, &layer.m_staticGroups, &layer.m_optimizedGroups}) {
        for (const auto* array : *arrays) {
            if (array && !seen.insert(array).second) return false;
        }
    }
    return true;
}

int propertyKey(std::string_view token) {
    if (token.size() <= 3) {
        unsigned value = 0;
        for (const auto character : token) {
            const auto digit = static_cast<unsigned>(character - '0');
            if (digit > 9) return std::atoi(std::string(token).c_str());
            value = value * 10 + digit;
        }
        return static_cast<int>(value);
    }
    return std::atoi(std::string(token).c_str());
}

class CommaScanner {
public:
    CommaScanner(const char* first, const char* end) : next_(first), end_(end) {}

    const char* find() noexcept {
        while (!commas_) {
            if (end_ - next_ < 16) {
                while (next_ != end_ && *next_ != ',') ++next_;
                return next_ == end_ ? end_ : next_++;
            }
            const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(next_));
            commas_ = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(bytes, _mm_set1_epi8(','))));
            next_ += 16;
        }
        const auto index = std::countr_zero(commas_);
        commas_ &= commas_ - 1;
        return next_ - 16 + index;
    }

private:
    const char* next_;
    const char* end_;
    unsigned commas_ = 0;
};
}

extern "C" bool gd_opti_read_group_property(GameObject* object, const std::string* input) noexcept {
    if (!tokenizerLayer && !(editorSetup && editorSetup->propertyReaders)) return false;
    if (!input || input->empty()) return true;
    if (object->m_isTrigger || object->m_groups || object->m_groupCount != 0) return false;

    std::array<short, 10> groups;
    size_t count = 0;
    const char* cursor = input->data();
    const char* end = cursor + input->size();
    do {
        unsigned id = 0;
        const auto* first = cursor;
        for (; cursor != end && *cursor != '.'; ++cursor) {
            const auto digit = static_cast<unsigned>(*cursor - '0');
            if (digit > 9 || id >= 1000) return false;
            id = id * 10 + digit;
        }
        if (cursor == first || id == 0 || count == groups.size()) return false;
        groups[count++] = static_cast<short>(id);
        if (cursor == end) break;
        ++cursor;
    } while (true);

    try {
        object->createGroupContainer(object->m_editorEnabled ? static_cast<int>(groups.size()) : static_cast<int>(count));
    } catch (const std::exception&) {
        return false;
    }
    std::memcpy(object->m_groups, groups.data(), count * sizeof(groups[0]));
    object->m_groupCount = static_cast<short>(count);
    return true;
}

extern "C" bool gd_opti_read_hsv_property(GJSpriteColor* color, const std::string* input) noexcept {
    if ((!tokenizerLayer && !(editorSetup && editorSetup->propertyReaders)) ||
        !useAsciiDecimals || !color || !input || input->empty() ||
        *reinterpret_cast<decltype(&fastLevelAtof)*>(base::get() + kAtofImport) != &fastLevelAtof) return false;

    std::string_view tokens(*input);
    std::array<float, 3> components;
    for (auto& component : components) {
        const auto separator = tokens.find('a');
        double value;
        if (separator == std::string_view::npos ||
            !parseAsciiDecimal<false>(tokens.data(), tokens.data() + separator, value)) return false;
        component = static_cast<float>(value);
        tokens.remove_prefix(separator + 1);
    }
    if (tokens.size() != 3 || tokens[1] != 'a' ||
        (tokens[0] != '0' && tokens[0] != '1') || (tokens[2] != '0' && tokens[2] != '1')) return false;

    const bool saturation = tokens[0] == '1';
    const bool brightness = tokens[2] == '1';
    const auto [hue, sat, value] = components;
    if (hue != 0.0f || sat != 1.0f || value != 1.0f || saturation || brightness) {
        color->m_hsv = {hue, sat, value, saturation, brightness};
        color->m_usesHSV = true;
    }
    return true;
}

extern "C" bool gd_opti_tokenize_properties(const std::string& input, ObjectStrings& values,
                                          std::vector<void*>& present, GJBaseGameLayer* layer) noexcept {
    const bool editor = editorSetup && editorSetup->tokenizer && editorSetup->layer == layer;
    if ((!editor && tokenizerLayer != layer) || present.size() != kPropertySlots || values.size() < kPropertySlots ||
        input.size() > static_cast<size_t>(std::numeric_limits<int>::max())) return false;

    if (editor && (input.starts_with('k') || input.find(",k") != std::string::npos)) return false;
    std::ranges::fill(present, nullptr);
    const auto* cursor = input.data();
    const auto* end = cursor + input.size();
    CommaScanner commas(cursor, end);
    try {
        while (cursor != end) {
            const auto* keyEnd = commas.find();
            if (keyEnd == end || keyEnd + 1 == end) break;
            const int key = propertyKey({cursor, static_cast<size_t>(keyEnd - cursor)});
            const auto* value = keyEnd + 1;
            const auto* valueEnd = commas.find();
            if (key > 0 && key < kPropertySlots) {
                values[key].assign(value, static_cast<size_t>(valueEnd - value));
                present[key] = layer;
            }
            if (valueEnd == end) break;
            cursor = valueEnd + 1;
        }
    } catch (const std::exception&) {
        return false;
    }
    return true;
}

extern "C" void gd_opti_transfer_static_group(CCArray* stationary, CCArray* moving, CCObject* object) noexcept {
    auto* transfer = staticGroupTransfer;
    if (transfer && transfer->enabled && moving->data->num >= kMinBatchedGroupSize) {
        try {
            auto& members = transfer->staticGroups[stationary];
            const auto& data = *stationary->data;
            for (; members.indexed < data.num; ++members.indexed) {
                members.items.insert(data.arr[members.indexed]);
            }
            auto& count = transfer->groups[moving].removals[object];
            if (!members.items.contains(object)) stationary->addObject(object);
            ++count;
            return;
        } catch (const std::exception&) {
            transfer->flush();
            transfer->enabled = false;
        }
    }
    if (!stationary->containsObject(object)) stationary->addObject(object);
    moving->removeObject(object, true);
}

class $modify(OptimizedLoadBaseGameLayer, GJBaseGameLayer) {
    void optimizeMoveGroups() {
        if (static_cast<GJBaseGameLayer*>(tokenizerLayer) != this ||
            !enableStaticGroupTransfer() || !separateGroupArrays(*this)) {
            return GJBaseGameLayer::optimizeMoveGroups();
        }
        StaticGroupTransfer transfer;
        struct Scope {
            StaticGroupTransfer* previous;
            StaticGroupTransfer& transfer;
            ~Scope() {
                staticGroupTransfer = previous;
                transfer.flush();
            }
        } scope{std::exchange(staticGroupTransfer, &transfer), transfer};
        GJBaseGameLayer::optimizeMoveGroups();
    }
};

class $modify(OptimizedLoadPlayLayer, PlayLayer) {
    struct Fields {
        bool useTokenizer = false;
    };

    void prepareCreateObjectsFromSetup(std::string& levelString) {
        const bool enabled = Mod::get()->getSettingValue<bool>("enabled") && levelString.size() >= kMinParallelBytes;
        if (enabled) enableSplitHook();
        const SplitScope scope(enabled && splitHook ? &m_objectStrings : nullptr);
        PlayLayer::prepareCreateObjectsFromSetup(levelString);
        if (enabled) reserveObjects(m_objects, m_objectStrings.size());
        m_fields->useTokenizer = enabled;
    }

    void processCreateObjectsFromSetup() {
        if (!m_fields->useTokenizer || !Mod::get()->getSettingValue<bool>("enabled") || !enableTokenizer()) {
            return PlayLayer::processCreateObjectsFromSetup();
        }
        enablePropertyReaders();
        struct Scope {
            PlayLayer* previous;
            bool previousDecimals;
            ~Scope() {
                tokenizerLayer = previous;
                useAsciiDecimals = previousDecimals;
            }
        } scope{std::exchange(tokenizerLayer, this), std::exchange(useAsciiDecimals, numericParserAvailable())};
        PlayLayer::processCreateObjectsFromSetup();
    }
};

class $modify(OptimizedLoadEditor, LevelEditorLayer) {
    void createObjectsFromSetup(std::string& setup) {
        if (setup.size() < kMinParallelBytes || !feather::editor::enabled(this)) {
            return LevelEditorLayer::createObjectsFromSetup(setup);
        }

        enableEditorSplitHook();
        EditorSetup load{this, &setup, enableEditorTokenizer()};
        load.propertyReaders = load.tokenizer && enablePropertyReaders();
        struct Scope {
            EditorSetup* previous;
            bool previousDecimals;
            ~Scope() {
                editorSetup = previous;
                useAsciiDecimals = previousDecimals;
            }
        } scope{std::exchange(editorSetup, &load), std::exchange(useAsciiDecimals,
            load.tokenizer && numericParserAvailable())};
        LevelEditorLayer::createObjectsFromSetup(setup);
        if (Mod::get()->getLaunchFlag("profile-editor")) {
            log::info("Level editor loader fast path: split={} tokenizer={} ascii={} propertyReaders={}",
                      load.split, load.tokenizer, useAsciiDecimals, load.propertyReaders);
        }
    }
};
