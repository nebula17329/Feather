#include "SavePipeline.hpp"
#include "EditorSpeedup.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/ZipUtils.hpp>

using namespace geode::prelude;

namespace {
constexpr size_t minCodecBytes = 256 * 1024;
constexpr int nativeKey = 11;

struct CodecContext {
    const GJGameLevel* opening = nullptr;
    bool saving = false;
};

thread_local CodecContext context;

struct CodecScope {
    explicit CodecScope(CodecContext next) : previous(std::exchange(context, next)) {}
    ~CodecScope() { context = previous; }
    CodecContext previous;
};

void reportCodec(std::string_view operation, size_t size) {
    if (Mod::get()->getLaunchFlag("profile-editor")) {
        log::info("Level editor codec fast path: {} {} bytes", operation, size);
    }
}
}

class $modify(EditorCodecLayer, LevelEditorLayer) {
    struct Fields {
        bool enabled = false;
    };

    bool init(GJGameLevel* level, bool noUI) {
        auto* mod = Mod::get();
        m_fields->enabled = mod->getSettingValue<bool>("enabled") && mod->getSettingValue<bool>("editor-speedup");
        feather::editor::configureVisibility(m_fields->enabled);
        const CodecScope scope({.opening = m_fields->enabled ? level : nullptr});
        return LevelEditorLayer::init(level, noUI);
    }

    bool saveLevel() {
        const CodecScope scope({.saving = m_fields->enabled});
        return LevelEditorLayer::saveLevel();
    }

    std::string prepareSaveData(std::string& data) {
        const CodecScope scope({.saving = m_fields->enabled});
        return LevelEditorLayer::prepareSaveData(data);
    }
};

bool feather::editor::enabled(LevelEditorLayer* editor) {
    return static_cast<EditorCodecLayer*>(editor)->m_fields->enabled;
}

class $modify(EditorCodecZip, ZipUtils) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("cocos2d::ZipUtils::decompressString", Priority::Late);
        (void)self.setHookPriority("cocos2d::ZipUtils::compressString", Priority::Late);
    }

    static std::string decompressString(const std::string& data, bool encrypt, int key) {
        if (context.opening && !encrypt && key == nativeKey && data.size() >= minCodecBytes &&
            data == context.opening->m_levelString) {
            if (auto decoded = feather::saves::decodeLevelString(data)) {
                reportCodec("decoded", data.size());
                return std::move(*decoded);
            }
        }
        return ZipUtils::decompressString(data, encrypt, key);
    }

    static std::string compressString(const std::string& data, bool encrypt, int level, int key) {

        if (context.saving && !encrypt && level == -1 && key == nativeKey && data.size() >= minCodecBytes &&
            data.starts_with("kS38,") && data.find('\0') == std::string::npos) {
            if (auto encoded = feather::saves::encodeLevelString(data)) {
                reportCodec("encoded", data.size());
                return std::move(*encoded);
            }
        }
        return ZipUtils::compressString(data, encrypt, level, key);
    }
};
