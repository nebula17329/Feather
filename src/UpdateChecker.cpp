#include "UpdateChecker.hpp"
#include "Benchmark.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/loader/GameEvent.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/Style.hpp>
#include <Geode/utils/web.hpp>
#include <asp/fs/File.hpp>
#include <asp/fs/fs.hpp>
#include <libdeflate.h>

using namespace geode::prelude;

namespace gdopti::updates {
namespace {
constexpr auto endpoint = "https://api.github.com/repos/nebula17329/Feather/releases/latest";
constexpr auto skipKey = "skipped-update-version";
#if defined(GEODE_IS_WINDOWS)
constexpr auto platform = Platform::Windows;
#elif defined(GEODE_IS_IOS)
constexpr auto platform = Platform::IOS;
#elif defined(GEODE_IS_MACOS)
constexpr auto platform = Platform::Mac;
#elif defined(GEODE_IS_ANDROID64)
constexpr auto platform = Platform::Android64;
#elif defined(GEODE_IS_ANDROID32)
constexpr auto platform = Platform::Android32;
#endif

struct Release {
    std::string tag, page, notes;
    std::optional<Asset> asset;
    bool manual;
};

web::WebRequest request(unsigned seconds) {
    web::WebRequest req;
    req.userAgent("Feather-Mod/1.0.0").timeout(asp::Duration::fromSecs(seconds));
    return req;
}

std::string failure(int code) {
    if (code == 403 || code == 429) return "GitHub rate limit reached.";
    if (code == 404) return "No public releases yet.";
    if (code <= 0) return "Could not reach GitHub.";
    return fmt::format("GitHub request failed (HTTP {}).", code);
}

bool validPackage(Bytes bytes, std::string const& tag) {

    std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)> decoder(
        libdeflate_alloc_decompressor(), libdeflate_free_decompressor);
    if (!decoder) return false;
    ByteVector buffer;
    return verifyArchive(bytes, platform, [&](Entry const& entry) {
        Bytes content = entry.compressed;
        if (entry.deflated) {
            buffer.resize(std::max<size_t>(1, entry.size));
            size_t consumed = 0;
            if (libdeflate_deflate_decompress_ex(decoder.get(), content.data(), content.size(),
                    buffer.data(), entry.size, &consumed, nullptr) != LIBDEFLATE_SUCCESS ||
                consumed != content.size()) return false;
            content = Bytes(buffer).first(entry.size);
        }
        if (libdeflate_crc32(0, content.data(), content.size()) != entry.crc) return false;
        if (entry.name != "mod.json") return true;
        auto json = matjson::parse(std::string_view(reinterpret_cast<char const*>(content.data()), content.size()));
        if (!json || (*json)["id"].asString().unwrapOr("") != "nebula17329.feather") return false;
        auto version = stableVersion<VersionInfo>((*json)["version"].asString().unwrapOr(""));
        return version && version == stableVersion<VersionInfo>(tag);
    });
}

enum class Install { Success, Invalid, WriteFailed };

Install install(Bytes data, std::string const& tag, asp::fs::Path const& target) {
    if (!validPackage(data, tag)) return Install::Invalid;
    auto temp = target;
    temp += ".update.tmp";

    if (asp::fs::exists(temp) && !asp::fs::removeFile(temp)) return Install::WriteFailed;
    auto file = asp::fs::File::createNew(temp);
    if (!file) return Install::WriteFailed;
    auto& staging = file.unwrap();
    bool ready = staging.writeAll(data) && staging.sync();
    staging.close();

    if (ready && asp::fs::rename(temp, target)) return Install::Success;
    (void)asp::fs::removeFile(temp);
    return Install::WriteFailed;
}

void restartPrompt() {
#if defined(GEODE_IS_WINDOWS) || defined(GEODE_IS_MACOS)
    createQuickPopup("Feather Updated", "Restart Geometry Dash to load the new version of Feather.",
        "Later", "Restart", [](auto*, bool restart) {
            if (restart) geode::utils::game::restart(true);
        });
#elif defined(GEODE_IS_IOS)
    createQuickPopup("Feather Updated",
        "Close and relaunch Geometry Dash to load Feather. Sideloaded Geode updates may need a second relaunch.", "OK");
#else
    createQuickPopup("Feather Updated", "Close and relaunch Geometry Dash to load Feather.", "OK");
#endif
}

std::string summary(std::string_view body) {
    std::string notes;
    for (unsigned char c : body) {
        if (c <= ' ') {
            if (!notes.empty() && notes.back() != ' ') notes += ' ';
        } else {
            if (notes.size() >= 190 && (c & 0xc0) != 0x80) {
                auto space = notes.rfind(' ');
                if (space != notes.npos && space > 140) notes.resize(space);
                notes += "...";
                break;
            }
            if (c != '#' && c != '*' && c != '`') notes += char(c);
        }
    }
    return notes.empty() ? "See GitHub for the release notes." : notes;
}

class UpdatePopup final : public Popup {
    Release release_;
    Label* status_ = nullptr;
    Button* update_ = nullptr;
    Button* later_ = nullptr;
    async::TaskHolder<web::WebResponse> download_;
    ListenerHandle exit_ = GameEvent(GameEventType::Exiting).listen([this] { download_.cancel(); });
    async::TaskHolder<Install> installing_;

    void onClose(CCObject* sender) override {
        if (installing_.isPending()) return;
        download_.cancel();
        Popup::onClose(sender);
    }

    void failed(std::string message) {
        status_->setText(std::move(message));
        if (update_) update_->setEnabled(true);
        later_->setEnabled(true);
        m_closeBtn->setEnabled(true);
    }

    void downloaded(web::WebResponse response) {
        if (!response.ok()) return failed(failure(response.code()));
        auto bytes = std::move(response).data();
        auto expected = release_.asset->size;
        if (bytes.empty() || bytes.size() > maxPackage || (expected && bytes.size() != expected))
            return failed("Download size mismatch. Nothing installed.");

        status_->setText("Verifying and installing Feather...");
        m_closeBtn->setEnabled(false);
        later_->setEnabled(false);
        auto target = Mod::get()->getPackagePath();
        if (target.empty()) target = dirs::getModsDir() / "nebula17329.feather.geode";
        installing_.spawn(async::runtime().spawnBlocking<Install>(
            [data = std::move(bytes), tag = release_.tag, target = std::move(target)] {
                return install(data, tag, target);
            }), [this](Install result) {
                if (result == Install::Invalid) return failed("Invalid or incompatible package. Nothing installed.");
                if (result == Install::WriteFailed) return failed("Could not replace Feather. Check disk space and permissions.");
                onClose(nullptr);
                restartPrompt();
            });
    }

    void download() {
        update_->setEnabled(false);
        status_->setText("Downloading Feather...");
        auto req = request(60);
        req.acceptEncoding("identity").downloadRange({0, maxPackage - 1});

        req.onProgress([weak = WeakRef<UpdatePopup>(this)](web::WebProgress const& progress) {
            auto self = weak.lock();
            if (!self || !self->download_.isPending()) return;
            if (progress.downloaded() > maxPackage || progress.downloadTotal() > maxPackage) {
                self->download_.cancel();
                return self->failed("Package exceeds the 64 MiB limit.");
            }
            auto percent = progress.downloadProgress();
            self->status_->setText(percent ? fmt::format("Downloading... {:.0f}%", *percent) :
                fmt::format("Downloading... {} KiB", progress.downloaded() / 1024));
        });
        download_.spawn(req.get(release_.asset->url), [this](web::WebResponse response) {
            downloaded(std::move(response));
        });
    }

    bool init(Release release) {
        if (!Popup::init(392.f, 210.f)) return false;
        release_ = std::move(release);
        setTitle("Feather Update Available", "goldFont.fnt", 0.72f, 19.f);
        auto* versions = Label::create(fmt::format("{} -> {}", Mod::get()->getVersion(), release_.tag), "bigFont.fnt");
        versions->setLimitLabelWidth(340.f, 0.54f);
        m_mainLayer->addChildAtPosition(versions, Anchor::Top, {0.f, -45.f});

        auto* box = CCScale9Sprite::create("square02b_001.png");
        box->setContentSize({348.f * 2.f, 78.f * 2.f});
        box->setScale(0.5f);
        box->setColor({0, 0, 0});
        box->setOpacity(80);
        m_mainLayer->addChildAtPosition(box, Anchor::Center, {0.f, -2.f});

        auto* notes = Label::create(summary(release_.notes), "chatFont.fnt");
        notes->setAlignment(Label::Alignment::Center);
        notes->setBreakWords(true);
        notes->setFitBox({328.f, 66.f}, 0.74f);
        m_mainLayer->addChildAtPosition(notes, Anchor::Center, {0.f, -2.f});

        status_ = Label::create(release_.asset ? "" : "No compatible download. See GitHub for details.", "chatFont.fnt");
        status_->setLimitLabelWidth(348.f, 0.68f);
        status_->setColor({255, 220, 120});
        m_mainLayer->addChildAtPosition(status_, Anchor::Bottom, {0.f, 51.f});

        auto textButton = [&](char const* name, char const* background, float x, Button::ButtonCallback callback) {
            auto* sprite = ButtonSprite::create(name, 78, true, "goldFont.fnt", background, 28.f, 0.62f);
            auto* btn = Button::createWithNode(sprite, std::move(callback));
            m_mainLayer->addChildAtPosition(btn, Anchor::Bottom, {x, 26.f});
            return btn;
        };
        const bool hasAsset = release_.asset.has_value();
        if (hasAsset) update_ = textButton("Update", "GJ_button_01.png", -64.f, [this](auto*) { download(); });
        later_ = textButton("Later", "GJ_button_06.png", hasAsset ? 34.f : -22.f, [this](auto*) { onClose(nullptr); });

        CCNode* ghNode = CCSprite::createWithSpriteFrameName("geode.loader/github.png");
        if (ghNode) {
            ghNode->setScale(0.88f);
        } else {
            ghNode = ButtonSprite::create("GitHub", 58, true, "goldFont.fnt", "GJ_button_04.png", 26.f, 0.52f);
        }
        auto* ghBtn = Button::createWithNode(ghNode, [this](auto*) { web::openLinkInBrowser(release_.page); });
        m_mainLayer->addChildAtPosition(ghBtn, Anchor::Bottom, {hasAsset ? 106.f : 48.f, 26.f});
        return true;
    }

public:
    static void open(Release release) {
        auto* popup = new UpdatePopup;
        if (!popup->init(std::move(release))) return delete popup;
        popup->autorelease();
        popup->show();
    }
};

void processRelease(web::WebResponse const& response, bool manual) {
    auto error = [manual](std::string message) {
        if (manual) Notification::create(message, NotificationIcon::Warning, 3.f)->show();
        else log::debug("Feather update check: {}", message);
    };
    if (!response.ok()) return error(failure(response.code()));
    if (response.data().size() > 2 * 1024 * 1024) return error("Release information is too large.");
    auto result = response.json();
    if (!result || !result.unwrap().isObject()) return error("Invalid response from GitHub.");
    auto const& json = *result;
    auto tag = json["tag_name"].asString().unwrapOr("");
    auto latest = stableVersion<VersionInfo>(tag);
    if (!latest || json["draft"].asBool().unwrapOr(false) || json["prerelease"].asBool().unwrapOr(false))
        return error("No valid stable Feather release found.");
    auto* mod = Mod::get();
    auto current = mod->getVersion();
    if (*latest <= current) {
        if (manual) Notification::create(fmt::format("Up to date ({})", current), NotificationIcon::Success)->show();
        return;
    }
    if (skipped(tag, mod->getSavedValue<std::string>(skipKey), manual)) return;

    std::vector<Asset> assets;
    if (auto list = json["assets"].asArray()) {
        for (auto const& item : *list) {
            assets.push_back({item["name"].asString().unwrapOr(""),
                item["browser_download_url"].asString().unwrapOr(""), item["size"].asUInt().unwrapOr(0)});
        }
    }
    auto page = json["html_url"].asString().unwrapOr("");
    if (!trustedUrl(page, false)) page = std::string(repository) + "releases/latest";
    UpdatePopup::open({tag, page, json["body"].asString().unwrapOr(""), selectAsset(assets, platform), manual});
}

bool startupEnabled() {
    auto* mod = Mod::get();
    return !::benchmark::fullRun() && !mod->getLaunchFlag("frame-only") && !mod->hasLaunchArgument("level") &&
        !mod->getLaunchFlag("benchmark") && mod->getSettingValue<bool>("enabled") &&
        mod->getSettingValue<bool>("check-updates");
}

async::TaskHolder<web::WebResponse> startup;

class UpdateSetting final : public SettingV3 {
public:
    static Result<std::shared_ptr<SettingV3>> parse(std::string key, std::string modID, matjson::Value const& json) {
        auto setting = std::make_shared<UpdateSetting>();
        auto root = checkJson(json, "UpdateSetting");
        setting->parseBaseProperties(std::move(key), std::move(modID), root);
        root.checkUnknownKeys();
        return root.ok(std::static_pointer_cast<SettingV3>(setting));
    }

    bool load(matjson::Value const&) override { return true; }
    bool save(matjson::Value&) const override { return true; }
    bool isDefaultValue() const override { return true; }
    void reset() override {}
    SettingNodeV3* createNode(float width) override;
};

class UpdateSettingNode final : public SettingNodeV3 {
    async::TaskHolder<web::WebResponse> check_;
    ListenerHandle exit_ = GameEvent(GameEventType::Exiting).listen([this] { check_.cancel(); });

    bool init(std::shared_ptr<UpdateSetting> setting, float width) {
        if (!SettingNodeV3::init(std::move(setting), width)) return false;
        auto* sprite = createGeodeButton("Check", false, GeodeButtonSprite::Default);
        auto* button = Button::createWithNode(sprite, [this, sprite](Button* sender) {
            startup.cancel();
            sender->setEnabled(false);
            sprite->setString("...");
            check_.spawn(request(10).get(endpoint), [button = WeakRef<Button>(sender), sprite](web::WebResponse response) {
                auto sender = button.lock();
                if (!sender) return;
                sprite->setString("Check");
                sender->setEnabled(true);
                if (sender->isRunning()) processRelease(response, true);
            });
        });
        button->setScale(0.54f);
        button->setAnchorPoint({1.f, 0.5f});
        getButtonMenu()->addChildAtPosition(button, Anchor::Right, {-6.f, 0.f});
        updateState(nullptr);
        return true;
    }

    void onCommit() override {}
    void onResetToDefault() override {}
    bool hasUncommittedChanges() const override { return false; }
    bool hasNonDefaultValue() const override { return false; }

public:
    static UpdateSettingNode* create(std::shared_ptr<UpdateSetting> setting, float width) {
        auto* node = new UpdateSettingNode;
        if (node->init(std::move(setting), width)) {
            node->autorelease();
            return node;
        }
        delete node;
        return nullptr;
    }
};

SettingNodeV3* UpdateSetting::createNode(float width) {
    return UpdateSettingNode::create(std::static_pointer_cast<UpdateSetting>(shared_from_this()), width);
}
}
bool startupPending() { return startup.isPending(); }
}

class $modify(FeatherUpdateMenu, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        using namespace gdopti::updates;
        static bool visited = false;
        if (std::exchange(visited, true) || !startupEnabled()) return true;
        startup.spawn(request(10).get(endpoint), [menu = WeakRef<MenuLayer>(this)](web::WebResponse response) {
            auto layer = menu.lock();
            if (layer && layer->isRunning() && startupEnabled()) processRelease(response, false);
        });
        return true;
    }
};

$execute {

    GameEvent(GameEventType::Exiting).listen([] { gdopti::updates::startup.cancel(); }).leak();
    if (auto res = Mod::get()->registerCustomSettingType("check-updates", &gdopti::updates::UpdateSetting::parse); !res)
        log::error("Update Check setting registration failed: {}", res.unwrapErr());
}
