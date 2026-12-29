#include "SavePipeline.hpp"
#include "UpdateChecker.hpp"
#include <Geode/loader/GameEvent.hpp>

#include <Geode/Geode.hpp>
#include <Geode/modify/AppDelegate.hpp>
#include <Geode/modify/DS_Dictionary.hpp>
#include <Geode/modify/GManager.hpp>
#include <Geode/modify/GameManager.hpp>
#include <Geode/modify/LoadingLayer.hpp>
#include <Geode/modify/LocalLevelManager.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/ZipUtils.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/utils/crypto.hpp>

#include <atomic>
#include <chrono>
#include <cstring>

using namespace geode::prelude;

namespace {
using feather::saves::Clock;
using feather::saves::CodecTimes;
using feather::saves::elapsed;

bool requested() {
    static const bool enabled = [] {
        if (!Mod::get()->getLaunchFlag("profile-lifecycle")) return false;
        wchar_t path[MAX_PATH]{};
        const auto size = GetModuleFileNameW(nullptr, path, MAX_PATH);
        return size && size < MAX_PATH &&
            std::wstring_view(path, size).ends_with(L"\\GeometryDash-GD-Opti.exe");
    }();
    return enabled;
}

double sinceProcessLaunch() {
    FILETIME created{}, exited{}, kernel{}, user{}, now{};
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    GetSystemTimePreciseAsFileTime(&now);
    auto ticks = [](FILETIME ft) { return (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; };
    return (ticks(now) - ticks(created)) / 10000.0;
}

struct Timer {
    double& total;
    Clock::time_point start = Clock::now();
    ~Timer() { total += elapsed(start); }
};

thread_local CodecTimes* activeCodec = nullptr;
thread_local bool decodeSave = false;
std::atomic_bool saveOptimizationEnabled = false;

struct CodecScope {
    CodecTimes* previous;
    explicit CodecScope(CodecTimes& times) : previous(std::exchange(activeCodec, &times)) {}
    ~CodecScope() { activeCodec = previous; }
};

void logStage(std::string_view stage, double ms) {
    log::info("Lifecycle stage={} ms={:.3f}", stage, ms);
}

std::string_view managerName(std::string_view path) {
    if (const auto slash = path.find_last_of("/\\"); slash != path.npos) path.remove_prefix(slash + 1);
    if (path == "CCGameManager.dat" || path == "CCGameManager2.dat") return "GM";
    if (path == "CCLocalLevels.dat" || path == "CCLocalLevels2.dat") return "LLM";
    return {};
}

template <class Modify>
void enableProfileHooks(Modify& modification) {
    if (requested()) return;
    for (auto& [name, hook] : modification.m_hooks) hook->setAutoEnable(false);
}

template <class Fn>
void profileExport(const char* symbol, Fn*& original, Fn* replacement) {
    auto address = GetProcAddress(GetModuleHandleW(L"libcocos2d.dll"), symbol);
    if (!address) {
        log::error("Lifecycle timing export missing: {}", symbol);
        return;
    }
    original = reinterpret_cast<Fn*>(address);
    if (auto hook = Mod::get()->hook(reinterpret_cast<void*>(address), replacement, symbol); hook.isErr()) {
        log::error("Lifecycle timing hook failed: {}", hook.unwrapErr());
    }
}

using Base64 = int(unsigned char*, unsigned int, unsigned char**, bool);
Base64* nativeDecode = nullptr;
Base64* nativeEncode = nullptr;

int decode64(unsigned char* data, unsigned int size, unsigned char** output, bool url) {
    if (!activeCodec) return nativeDecode(data, size, output, url);
    Timer timer{activeCodec->base64};
    return nativeDecode(data, size, output, url);
}

int encode64(unsigned char* data, unsigned int size, unsigned char** output, bool url) {
    if (!activeCodec) return nativeEncode(data, size, output, url);
    Timer timer{activeCodec->base64};
    return nativeEncode(data, size, output, url);
}

using ParseXML = pugi::xml_parse_result*(pugi::xml_document*, pugi::xml_parse_result*,
    const void*, size_t, unsigned int, pugi::xml_encoding);
using WriteXML = std::string*(const pugi::xml_document*, std::string*, const char*,
    unsigned int, pugi::xml_encoding);
ParseXML* nativeParseXML = nullptr;
WriteXML* nativeWriteXML = nullptr;

pugi::xml_parse_result* parseXML(pugi::xml_document* doc, pugi::xml_parse_result* result,
    const void* data, size_t size, unsigned int options, pugi::xml_encoding encoding) {
    if (!activeCodec) return nativeParseXML(doc, result, data, size, options, encoding);
    Timer timer{activeCodec->xml};
    return nativeParseXML(doc, result, data, size, options, encoding);
}

std::string* writeXML(const pugi::xml_document* doc, std::string* result, const char* indent,
    unsigned int flags, pugi::xml_encoding encoding) {
    if (!activeCodec) return nativeWriteXML(doc, result, indent, flags, encoding);
    Timer timer{activeCodec->xml};
    return nativeWriteXML(doc, result, indent, flags, encoding);
}

using ReadFile = unsigned char*(CCFileUtils*, const char*, const char*, unsigned long*);
ReadFile* nativeReadFile = nullptr;

unsigned char* readFile(CCFileUtils* files, const char* path, const char* mode, unsigned long* size) {
    if (!activeCodec) return nativeReadFile(files, path, mode, size);
    Timer timer{activeCodec->file};
    return nativeReadFile(files, path, mode, size);
}

using Inflate = int(unsigned char*, unsigned int, unsigned char**, unsigned int*, unsigned int);
Inflate* nativeInflate = nullptr;

int inflate(unsigned char* data, unsigned int size, unsigned char** output,
    unsigned int* outputSize, unsigned int hint) {
    if (!activeCodec) return nativeInflate(data, size, output, outputSize, hint);
    Timer timer{activeCodec->compression};
    return nativeInflate(data, size, output, outputSize, hint);
}

using XorBytes = std::string*(std::string*, const std::string&, int);
XorBytes* nativeXor = nullptr;

std::string* xorBytes(std::string* output, const std::string& input, int key) {
    if (!activeCodec) return nativeXor(output, input, key);
    Timer timer{activeCodec->xorTime};
    return nativeXor(output, input, key);
}

double assetsMs = 0;
unsigned assetCalls = 0;
bool menuSeen = false;

void closeGameWindow() {
    log::info("Lifecycle update_pending={}", gdopti::updates::startupPending());
    logStage("exit_begin", sinceProcessLaunch());
    bool posted = false;
    EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM param) -> BOOL {
        wchar_t name[32]{};
        if (!GetClassNameW(window, name, 32) || std::wcscmp(name, L"GLFW30") != 0) return TRUE;
        *reinterpret_cast<bool*>(param) = PostMessageW(window, WM_CLOSE, 0, 0) != FALSE;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&posted));
    if (!posted) log::error("Lifecycle could not post WM_CLOSE to the GD Test window");
}

void closeDuringPlay() {
    auto* player = PlayLayer::get();
    if (player && player->m_gameState.m_levelTime < 1.0) {
        Loader::get()->queueInMainThread(closeDuringPlay);
        return;
    }
    if (player) log::info("Lifecycle mid_level={}", player->m_gameState.m_levelTime);
    closeGameWindow();
}

void verifyLoadedLevels() {
    const auto* mod = Mod::get();
    const auto selection = mod->getLaunchArgument("lifecycle-enter-level");
    if (!selection && !mod->getLaunchFlag("lifecycle-verify-levels")) return closeGameWindow();
    auto* levels = LocalLevelManager::get()->m_localLevels;
    if (!levels) {
        log::error("Lifecycle local level array is missing");
        return closeGameWindow();
    }
    log::info("Lifecycle level_count={}", levels->count());
    GJGameLevel* selected = nullptr;
    for (auto* level : CCArrayExt<GJGameLevel*>(levels)) {
        log::info("Lifecycle level id={} name_sha256={} k4_sha256={}", level->m_levelID.value(),
            sha256(std::string_view(level->m_levelName)), sha256(std::string_view(level->m_levelString)));
        if (selection && !selected && level->m_levelName == *selection) selected = level;
    }
    if (!selection) return closeGameWindow();
    if (selected) {
        if (auto* scene = PlayLayer::scene(selected, false)) {
            CCDirector::get()->replaceScene(scene);
            Loader::get()->queueInMainThread([selected] {
                if (auto* player = PlayLayer::get(); player && player->m_level == selected) {
                    log::info("Lifecycle entered level {}", selected->m_levelName);
                    if (Mod::get()->getLaunchFlag("lifecycle-mid-level")) return closeDuringPlay();
                }
                closeGameWindow();
            });
            return;
        }
    }
    log::error("Lifecycle could not enter {}", *selection);
    closeGameWindow();
}
}

$execute {

    saveOptimizationEnabled.store(Mod::get()->getSettingValue<bool>("enabled"), std::memory_order_relaxed);
    listenForSettingChanges<bool>("enabled", [](bool enabled) {
        saveOptimizationEnabled.store(enabled, std::memory_order_relaxed);
    });
    if (!requested()) return;
    log::info("Lifecycle pid={}", GetCurrentProcessId());
    GameEvent(GameEventType::Exiting).listen([] {
        logStage("exiting", sinceProcessLaunch());
    }, Priority::First).leak();
    GameEvent(GameEventType::Exiting).listen([] {
        log::info("Lifecycle update_pending_at_shutdown={}", gdopti::updates::startupPending());
        logStage("runtime_shutdown", sinceProcessLaunch());
    }, 99).leak();
    GameEvent(GameEventType::Exiting).listen([] {
        logStage("runtime_stopped", sinceProcessLaunch());
    }, 101).leak();
    profileExport("base64Decode", nativeDecode, decode64);
    profileExport("base64Encode", nativeEncode, encode64);
    profileExport("?load_buffer@xml_document@pugi@@QEAA?AUxml_parse_result@2@PEBX_KIW4xml_encoding@2@@Z",
        nativeParseXML, parseXML);
    profileExport("?save_string@xml_document@pugi@@QEBA?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@PEBDIW4xml_encoding@2@@Z",
        nativeWriteXML, writeXML);
    profileExport("?getFileData@CCFileUtils@cocos2d@@UEAAPEAEPEBD0PEAK@Z", nativeReadFile, readFile);
    profileExport("?ccInflateMemoryWithHint@ZipUtils@cocos2d@@CAHPEAEIPEAPEAEPEAII@Z", nativeInflate, inflate);
    profileExport("?encryptDecrypt@ZipUtils@cocos2d@@SA?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AEBV34@H@Z",
        nativeXor, xorBytes);
}

class $modify(LifecycleLoader, LoadingLayer) {
    static void onModify(auto& self) { enableProfileHooks(self); }

    bool init(bool refresh) {
        if (!refresh) logStage("loading_begin", sinceProcessLaunch());
        const auto start = Clock::now();
        const bool result = LoadingLayer::init(refresh);
        if (!refresh) logStage("loading_init", elapsed(start));
        return result;
    }

    void loadAssets() {
        if (menuSeen) return LoadingLayer::loadAssets();
        ++assetCalls;
        Timer timer{assetsMs};
        LoadingLayer::loadAssets();
    }
};

class $modify(LifecycleMenu, MenuLayer) {
    static void onModify(auto& self) { enableProfileHooks(self); }

    bool init() {
        const auto start = Clock::now();
        const bool result = MenuLayer::init();
        if (result && !std::exchange(menuSeen, true)) {
            const double startup = sinceProcessLaunch();
            logStage("menu_init", elapsed(start));
            logStage("startup", startup);
            log::info("Lifecycle assets calls={} ms={:.3f}", assetCalls, assetsMs);
            Loader::get()->queueInMainThread(verifyLoadedLevels);
        }
        return result;
    }
};

class $modify(LifecycleApp, AppDelegate) {
    static void onModify(auto& self) { enableProfileHooks(self); }

    void applicationDidEnterBackground() {
        const auto start = Clock::now();
        AppDelegate::applicationDidEnterBackground();
        logStage("background", elapsed(start));
    }

    void trySaveGame(bool force) {
        if (force) logStage("save_begin", sinceProcessLaunch());
        const auto start = Clock::now();
        AppDelegate::trySaveGame(force);
        if (force) logStage("save_end", sinceProcessLaunch());
        log::info("Lifecycle try_save force={} ms={:.3f}", force, elapsed(start));
    }
};

class $modify(LifecycleManager, GManager) {
    static void onModify(auto& self) { enableProfileHooks(self); }

    void loadDataFromFile(const std::string& path) {
        const auto start = Clock::now();
        GManager::loadDataFromFile(path);
        if (const auto name = managerName(path); !name.empty()) {
            log::info("Lifecycle manager={} load={:.3f}", name, elapsed(start));
        }
    }

    bool save(bool async) {
        const auto start = Clock::now();
        const auto name = managerName(m_fileName);
        const bool result = GManager::save(async);
        if (!name.empty()) {
            log::info("Lifecycle manager={} save={:.3f} async={} accepted={}", name, elapsed(start), async, result);
        }
        return result;
    }
};

#define FEATHER_PROFILE_MANAGER(Hook, Manager, Label) \
    class $modify(Hook, Manager) { \
        static void onModify(auto& self) { enableProfileHooks(self); } \
        void dataLoaded(DS_Dictionary* dict) { \
            const auto start = Clock::now(); \
            Manager::dataLoaded(dict); \
            log::info("Lifecycle manager={} data_loaded={:.3f}", Label, elapsed(start)); \
        } \
        void encodeDataTo(DS_Dictionary* dict) { \
            const auto start = Clock::now(); \
            Manager::encodeDataTo(dict); \
            log::info("Lifecycle manager={} encode={:.3f}", Label, elapsed(start)); \
        } \
    }

FEATHER_PROFILE_MANAGER(LifecycleGameManager, GameManager, "GM");
FEATHER_PROFILE_MANAGER(LifecycleLocalManager, LocalLevelManager, "LLM");
#undef FEATHER_PROFILE_MANAGER

class $modify(SaveFileHooks, DS_Dictionary) {
    bool loadRootSubDictFromCompressedFile(const char* path, bool encrypted) {
        struct RestoreDecode {
            bool previous;
            ~RestoreDecode() { decodeSave = previous; }
        } restore{std::exchange(decodeSave, encrypted && feather::saves::isSave(path) &&
            saveOptimizationEnabled.load(std::memory_order_relaxed))};
        return DS_Dictionary::loadRootSubDictFromCompressedFile(path, encrypted);
    }

    bool saveRootSubDictToCompressedFile(const char* path, bool encrypted) {
        if (encrypted && feather::saves::isPrimary(path) &&
            saveOptimizationEnabled.load(std::memory_order_relaxed)) {
            return feather::saves::save(*this, path, activeCodec);
        }
        return DS_Dictionary::saveRootSubDictToCompressedFile(path, encrypted);
    }
};

class $modify(LifecycleDictionary, DS_Dictionary) {
    static void onModify(auto& self) {
        enableProfileHooks(self);
        (void)self.setHookPriority("DS_Dictionary::loadRootSubDictFromCompressedFile", -100);
        (void)self.setHookPriority("DS_Dictionary::saveRootSubDictToCompressedFile", -100);
    }

    bool loadRootSubDictFromCompressedFile(const char* path, bool encrypted) {
        const auto name = managerName(path);
        if (name.empty()) return DS_Dictionary::loadRootSubDictFromCompressedFile(path, encrypted);
        CodecTimes times;
        const CodecScope scope{times};
        const auto start = Clock::now();
        const bool result = DS_Dictionary::loadRootSubDictFromCompressedFile(path, encrypted);
        log::info("Lifecycle manager={} read={:.3f} xor_decode={:.3f} base64_decode={:.3f} "
            "inflate={:.3f} xml_parse={:.3f} decode_total={:.3f} fast_codec={} loaded={}", name, times.file,
            times.xorTime, times.base64, times.compression, times.xml, elapsed(start), times.fastPath, result);
        return result;
    }

    bool saveRootSubDictToCompressedFile(const char* path, bool encrypted) {
        const auto name = managerName(path);
        if (name.empty()) return DS_Dictionary::saveRootSubDictToCompressedFile(path, encrypted);
        CodecTimes times;
        const CodecScope scope{times};
        const auto start = Clock::now();
        const bool result = DS_Dictionary::saveRootSubDictToCompressedFile(path, encrypted);
        const auto total = elapsed(start);
        log::info("Lifecycle path={} xml_bytes={} encoded_bytes={} serialize={:.3f} write={:.3f} "
            "flush={:.3f} verify={:.3f} backup_copy={:.3f} backup_flush={:.3f} "
            "backup_move={:.3f} primary_move={:.3f} backup_wait={:.3f} literal={} round_trip={:.3f}",
            path, times.xmlBytes, times.encodedBytes,
            times.serialize, times.write, times.flush, times.verify, times.backupCopy,
            times.backupFlush, times.backupMove, times.primaryMove, times.backupWait, times.literal, times.roundTrip);
        log::info("Lifecycle manager={} xml_write={:.3f} deflate={:.3f} level={} base64_encode={:.3f} "
            "xor_and_copies={:.3f} file_and_overhead={:.3f} write_total={:.3f} fast_codec={} saved={}", name,
            times.xml, times.compression, times.compressionLevel, times.base64,
            times.codec - times.compression - times.base64 - times.roundTrip, total - times.codec - times.xml, total,
            times.fastPath, result);
        return result;
    }
};

class $modify(SaveDecode, ZipUtils) {
    static std::string decompressString2(unsigned char* data, bool encrypted, int size, int key) {
        if (decodeSave && encrypted && key == 11) {
            if (auto xml = feather::saves::decode(data, size, activeCodec)) return std::move(*xml);
        }
        return ZipUtils::decompressString2(data, encrypted, size, key);
    }
};

class $modify(LifecycleZip, ZipUtils) {
    static void onModify(auto& self) { enableProfileHooks(self); }

    static std::string compressString(const std::string& data, bool encrypted, int level, int key) {
        if (!activeCodec) return ZipUtils::compressString(data, encrypted, level, key);
        Timer timer{activeCodec->codec};
        return ZipUtils::compressString(data, encrypted, level, key);
    }

    static int ccDeflateMemory(unsigned char* data, unsigned int size, unsigned char** output, int level) {
        if (!activeCodec) return ZipUtils::ccDeflateMemory(data, size, output, level);
        activeCodec->compressionLevel = level;
        Timer timer{activeCodec->compression};
        return ZipUtils::ccDeflateMemory(data, size, output, level);
    }
};
