#include "GraphicsSettings.hpp"

#include <Geode/Geode.hpp>
#include <Geode/ui/MDPopup.hpp>
#include <Geode/ui/Scrollbar.hpp>
#include <Geode/ui/ScrollLayer.hpp>
#include <Geode/ui/SliderNode.hpp>
#include <Geode/ui/Style.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/file.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>

using namespace geode::prelude;
using gdopti::AntiAliasing;
using gdopti::CustomGraphics;
using gdopti::Graphics;
using gdopti::GraphicsProfile;
using gdopti::GraphicsSettingValue;
using gdopti::UpscaleFilter;

namespace {
constexpr std::array<std::string_view, 4> kReservedPresetNames{
    "Global", "Potato", "Perf", "Exact"
};

constexpr std::string_view upscaleName(UpscaleFilter f) {
    return f == UpscaleFilter::Nearest ? "Nearest" : "Bilinear";
}

constexpr std::string_view aaName(AntiAliasing aa) {
    switch (aa) {
        case AntiAliasing::Low: return "Low";
        case AntiAliasing::High: return "High";
        default: return "Off";
    }
}

Result<UpscaleFilter> parseUpscale(const matjson::Value& v) {
    if (v.isNull()) return Ok(UpscaleFilter::Bilinear);
    if (auto s = v.asString()) {
        if (*s == "nearest") return Ok(UpscaleFilter::Nearest);
        if (*s == "bilinear") return Ok(UpscaleFilter::Bilinear);
        return Err("Invalid upscaling filter");
    }
    const auto i = v.asInt().unwrapOr(-1);
    if (i == 0) return Ok(UpscaleFilter::Bilinear);
    if (i == 1) return Ok(UpscaleFilter::Nearest);
    return Err("Invalid upscaling filter");
}

Result<AntiAliasing> parseAA(const matjson::Value& v) {
    if (v.isNull()) return Ok(AntiAliasing::Off);
    if (auto s = v.asString()) {
        if (*s == "off") return Ok(AntiAliasing::Off);
        if (*s == "low") return Ok(AntiAliasing::Low);
        if (*s == "high") return Ok(AntiAliasing::High);
        return Err("Invalid anti-aliasing mode");
    }
    const auto i = v.asInt().unwrapOr(-1);
    if (i >= 0 && i <= 2) return Ok(static_cast<AntiAliasing>(i));
    return Err("Invalid anti-aliasing mode");
}

Result<CustomGraphics> customFromJson(const matjson::Value& json) {
    if (!json.isObject()) return Err("Graphics profile must be a JSON object");
    CustomGraphics c;
    const auto shader = json["shader"].asInt().unwrapOr(c.shaderPercent);
    if (shader < 25 || shader > 100 || shader % 25) return Err("Invalid shader resolution");
    c.shaderPercent = static_cast<int>(shader);

    if (json.contains("world")) {
        const auto world = json["world"].asInt().unwrapOr(c.worldPercent);
        if (world < 25 || world > 100 || world % 25) return Err("Invalid world render scale");
        c.worldPercent = static_cast<int>(world);
    } else if (json.contains("half-world")) {
        c.worldPercent = json["half-world"].asBool().unwrapOr(false) ? 50 : 100;
    }

    GEODE_UNWRAP_INTO(c.upscale, parseUpscale(json["upscale"]));

    const auto sharp = json["sharpness"].asInt().unwrapOr(c.sharpness);
    if (sharp < 0 || sharp > 100) return Err("Invalid sharpness");
    c.sharpness = static_cast<int>(sharp);

    GEODE_UNWRAP_INTO(c.aa, parseAA(json["aa"]));

    c.skipGuards = json["skip-guards"].asBool().unwrapOr(c.skipGuards);
    c.tightSprites = json["tight-sprites"].asBool().unwrapOr(c.tightSprites);
    c.halfResAdditive = json["half-res-additive"].asBool().unwrapOr(c.halfResAdditive);
    c.stripParticles = json["strip-particles"].asBool().unwrapOr(c.stripParticles);
    c.stripGlow = json["strip-glow"].asBool().unwrapOr(c.stripGlow);
    c.cullDeco = json["cull-deco"].asBool().unwrapOr(c.cullDeco);
    c.fp32Math = json["fp32-math"].asBool().unwrapOr(c.fp32Math);
    return Ok(c);
}

matjson::Value profileToJson(const GraphicsProfile& p) {
    const auto& c = p.settings;
    return matjson::makeObject({
        {"format", "feather-graphics-v1"},
        {"name", p.name},
        {"shader", c.shaderPercent},
        {"world", c.worldPercent},
        {"upscale", c.upscale == UpscaleFilter::Nearest ? "nearest" : "bilinear"},
        {"sharpness", c.sharpness},
        {"aa", c.aa == AntiAliasing::High ? "high" : (c.aa == AntiAliasing::Low ? "low" : "off")},
        {"skip-guards", c.skipGuards},
        {"tight-sprites", c.tightSprites},
        {"half-res-additive", c.halfResAdditive},
        {"strip-particles", c.stripParticles},
        {"strip-glow", c.stripGlow},
        {"cull-deco", c.cullDeco},
        {"fp32-math", c.fp32Math},
    });
}

Result<GraphicsProfile> profileFromJson(const matjson::Value& json) {
    if (!json.isObject()) return Err("Profile data must be a JSON object");
    GEODE_UNWRAP_INTO(auto settings, customFromJson(json));
    GraphicsProfile p;
    if (auto s = json["name"].asString()) p.name = *s;
    if (p.name.empty()) p.name = "Custom";
    p.settings = settings;
    return Ok(std::move(p));
}

bool isReservedPresetName(std::string_view name) {
    for (auto reserved : kReservedPresetNames) {
        if (reserved == name) return true;
    }
    return false;
}

std::string trimProfileName(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    if (s.size() > 24) s.resize(24);
    return s;
}

bool nameConflictsInList(const std::vector<GraphicsProfile>& list, std::string_view candidate, int ignoreIndex = -1) {
    if (isReservedPresetName(candidate)) return true;
    for (size_t i = 0; i < list.size(); ++i) {
        if (static_cast<int>(i) == ignoreIndex) continue;
        if (list[i].name == candidate) return true;
    }
    return false;
}

std::string makeUniqueProfileName(const std::vector<GraphicsProfile>& list, std::string base, int ignoreIndex = -1) {
    base = trimProfileName(std::move(base));
    if (base.empty() || isReservedPresetName(base)) base = "Custom";
    if (!nameConflictsInList(list, base, ignoreIndex)) return base;
    for (int n = 2; n < 1000; ++n) {
        auto candidate = fmt::format("{} {}", base, n);
        if (!nameConflictsInList(list, candidate, ignoreIndex)) return candidate;
    }
    return base + " Copy";
}

std::string sanitizeProfileFileName(std::string_view name) {
    std::string out;
    out.reserve(name.size() + 4);
    for (char c : name) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ' ') {
            out.push_back(c);
        }
    }
    if (out.empty()) out = "feather-graphics";
    return out + ".txt";
}

std::vector<GraphicsProfile> gProfiles;
bool gProfilesLoaded = false;
std::vector<std::function<void()>> gProfileListeners;

asp::fs::Path profilesStorePath() {
    return Mod::get()->getSaveDir() / "graphics-profiles.json";
}

void saveProfilesToDisk() {
    auto arr = matjson::Value::array();
    for (const auto& p : gProfiles) arr.push(profileToJson(p));
    if (auto res = geode::utils::file::writeStringSafe(profilesStorePath(), arr.dump(2)); res.isErr()) {
        log::warn("Graphics profiles: failed to save: {}", res.unwrapErr());
    }
}

class QualitySetting;
class QualityNode;
std::vector<QualityNode*> gQualityNodes;
void refreshAllQualityNodes();

std::shared_ptr<QualitySetting> getQualitySetting();
}

template <>
struct matjson::Serialize<GraphicsSettingValue> {
    static Result<GraphicsSettingValue> fromJson(const Value& json) {
        if (!json.isObject()) {
            const auto step = json.asInt().unwrapOr(-1);
            if (step < 0 || step > Graphics::kCustom) return Err("Invalid graphics preset");
            return Ok(GraphicsSettingValue{static_cast<int>(step), CustomGraphics{}, false, {}});
        }

        const auto step = json["preset"].asInt().unwrapOr(Graphics::kCustom);
        if (step < 0 || step > Graphics::kCustom) return Err("Invalid graphics preset");

        GEODE_UNWRAP_INTO(auto c, customFromJson(json));
        const bool initialized = json["custom-initialized"].asBool().unwrapOr(true);
        std::string profileName;
        if (auto p = json["custom-profile"].asString()) profileName = trimProfileName(*p);
        return Ok(GraphicsSettingValue{static_cast<int>(step), c, initialized, std::move(profileName)});
    }

    static Value toJson(const GraphicsSettingValue& v) {
        if (v.preset != Graphics::kCustom && !v.customInitialized &&
            v.custom == CustomGraphics{} && v.customProfile.empty()) {
            return v.preset;
        }
        const auto& c = v.custom;
        auto obj = matjson::makeObject({
            {"preset", v.preset},
            {"custom-initialized", v.customInitialized},
            {"shader", c.shaderPercent},
            {"world", c.worldPercent},
            {"upscale", c.upscale == UpscaleFilter::Nearest ? "nearest" : "bilinear"},
            {"sharpness", c.sharpness},
            {"aa", c.aa == AntiAliasing::High ? "high" : (c.aa == AntiAliasing::Low ? "low" : "off")},
            {"skip-guards", c.skipGuards},
            {"tight-sprites", c.tightSprites},
            {"half-res-additive", c.halfResAdditive},
            {"strip-particles", c.stripParticles},
            {"strip-glow", c.stripGlow},
            {"cull-deco", c.cullDeco},
            {"fp32-math", c.fp32Math},
        });
        if (!v.customProfile.empty()) obj["custom-profile"] = v.customProfile;
        return obj;
    }
};

namespace {
template <class Setting>
Result<std::shared_ptr<SettingV3>> parse(std::string key, std::string mod, const matjson::Value& json) {
    auto setting = std::make_shared<Setting>();
    GEODE_UNWRAP(setting->parseBaseProperties(key, mod, json));
    return Ok(std::static_pointer_cast<SettingV3>(setting));
}

class QualitySetting final : public SettingBaseValueV3<GraphicsSettingValue> {
public:
    using SettingBaseValueV3::parseBaseProperties;
    SettingNodeV3* createNode(float width) override;
};

std::shared_ptr<QualitySetting> getQualitySetting() {
    auto setting = Mod::get()->getSetting("graphics-quality");
    return setting ? std::static_pointer_cast<QualitySetting>(setting) : nullptr;
}

void ensureProfilesLoaded() {
    if (gProfilesLoaded) return;
    gProfilesLoaded = true;
    gProfiles.clear();
    if (auto res = geode::utils::file::readJson(profilesStorePath()); res.isOk() && res.unwrap().isArray()) {
        for (const auto& item : res.unwrap().asArray().unwrap()) {
            if (auto parsed = profileFromJson(item)) {
                auto p = parsed.unwrap();
                p.name = makeUniqueProfileName(gProfiles, p.name);
                gProfiles.push_back(std::move(p));
            }
        }
    }
    if (gProfiles.empty()) {
        GraphicsProfile def;
        if (auto setting = getQualitySetting()) {
            const auto val = setting->getValue();
            def.name = (!val.customProfile.empty() && !isReservedPresetName(val.customProfile))
                ? val.customProfile : "Custom";
            def.settings = val.custom;
        }
        gProfiles.push_back(std::move(def));
    }
}

const GraphicsProfile* findProfileInStore(std::string_view name) {
    ensureProfilesLoaded();
    if (name.empty()) return gProfiles.empty() ? nullptr : &gProfiles.front();
    for (const auto& p : gProfiles) {
        if (p.name == name) return &p;
    }
    return nullptr;
}

SliderNode* makeSlider(float width, int last, float snap, SliderNode::SliderCallback callback) {
    auto* slider = SliderNode::create(nullptr);
    slider->setScale(0.52f);
    slider->setContentWidth(width / slider->getScale());
    slider->setMin(0);
    slider->setMax(static_cast<float>(last));
    slider->setSnapStep(snap);
    slider->setSlideCallback(std::move(callback));
    return slider;
}

void openGraphicsPopup(QualityNode* owner);

class QualityNode final : public SettingValueNodeV3<QualitySetting> {
    SliderNode* slider = nullptr;
    CCLabelBMFont* name = nullptr;
    Button* customBtn = nullptr;
    std::string customBtnLabel_;
    bool refreshing = false;

    void rebuildCustomButton(const std::string& label) {
        if (customBtn) {
            customBtn->removeFromParent();
            customBtn = nullptr;
        }
        customBtnLabel_ = label;
        auto* customSpr = createGeodeButton(label, false, GeodeButtonSprite::Default);
        const float maxW = 122.f;
        const float scale = std::min(0.42f, customSpr->getContentWidth() > 0.f
            ? maxW / customSpr->getContentWidth() : 0.42f);
        customBtn = Button::createWithNode(customSpr, [this](auto*) {
            auto val = getValue();
            if (val.preset != Graphics::kCustom) {
                val.preset = Graphics::kCustom;
                setValue(val, nullptr);
            }
            openGraphicsPopup(this);
        });
        customBtn->setID("open-advanced-graphics");
        customBtn->setScale(scale);
        getButtonMenu()->addChildAtPosition(customBtn, Anchor::Center, {0, 7});
    }

public:
    bool init(std::shared_ptr<QualitySetting> setting, float width) {
        if (!SettingValueNodeV3::init(setting, width)) return false;
        gQualityNodes.push_back(this);
        setContentHeight(44);
        auto* menu = getButtonMenu();
        menu->setContentWidth(134);

        name = CCLabelBMFont::create("", "bigFont.fnt");
        name->setScale(0.42f);
        menu->addChildAtPosition(name, Anchor::Center, {0, 8});

        rebuildCustomButton("Custom");

        slider = makeSlider(112, Graphics::kCustom, 1.f, [this](auto* sender, float v) {
            if (refreshing) return;
            auto val = getValue();
            const int next = std::clamp(static_cast<int>(std::round(v)), 0, Graphics::kCustom);
            if (next != val.preset) {
                val.preset = next;
                setValue(val, sender);
            }
        });
        menu->addChildAtPosition(slider, Anchor::Center, {0, -10});

        updateState(nullptr);
        return true;
    }

    ~QualityNode() override {
        std::erase(gQualityNodes, this);
    }

    void syncFromProfiles() {
        ensureProfilesLoaded();
        auto val = getValue();
        const std::string target = val.customProfile.empty()
            ? (gProfiles.empty() ? "Custom" : gProfiles.front().name)
            : val.customProfile;
        if (const auto* p = findProfileInStore(target)) {
            if (val.custom != p->settings || val.customProfile != p->name) {
                val.custom = p->settings;
                val.customProfile = p->name;
                setValue(val, nullptr);
                return;
            }
        } else if (!gProfiles.empty()) {
            val.customProfile = gProfiles.front().name;
            val.custom = gProfiles.front().settings;
            setValue(val, nullptr);
            return;
        }
        updateState(nullptr);
    }

    void updateState(CCNode* sender) override {
        SettingValueNodeV3::updateState(sender);
        const bool enabled = getSetting()->shouldEnable();
        const auto val = getValue();
        const bool isCustom = val.preset == Graphics::kCustom;

        refreshing = true;
        slider->setValue(static_cast<float>(val.preset));
        refreshing = false;

        slider->setEnabled(enabled);
        slider->getThumb()->setColor(enabled ? ccWHITE : ccGRAY);
        slider->getBar()->setColor(enabled ? ccWHITE : ccGRAY);

        name->setVisible(!isCustom);
        name->setString(val.resolved().name().data());
        name->setOpacity(enabled ? 255 : 125);

        const std::string label = !val.customProfile.empty()
            ? val.customProfile
            : gdopti::activeGlobalCustomProfileName();
        if (!customBtn || customBtnLabel_ != label) rebuildCustomButton(label);
        if (customBtn) {
            customBtn->setVisible(isCustom);
            customBtn->setEnabled(enabled);
            customBtn->setOpacity(enabled ? 255 : 125);
        }
    }
};

void refreshAllQualityNodes() {
    for (auto* node : gQualityNodes) {
        if (node) node->syncFromProfiles();
    }
}

class StarterProfilePopup final : public GeodePopup {
    std::function<void(int)> onPick_;

    bool init(const char* title, const char* subtitle, std::function<void(int)> onPick) {
        if (!GeodePopup::init(368.f, 178.f)) return false;
        onPick_ = std::move(onPick);
        setTitle(title, "goldFont.fnt", 0.64f, 16.f);

        auto* desc = CCLabelBMFont::create(subtitle, "chatFont.fnt");
        desc->limitLabelWidth(332.f, 0.72f, 0.4f);
        desc->setColor({220, 225, 235});
        m_mainLayer->addChildAtPosition(desc, Anchor::Top, {0.f, -44.f});

        struct PresetCard {
            int preset;
            const char* name;
            const char* summary;
            float xOffset;
        };
        constexpr PresetCard cards[3]{
            {Graphics::kPotato, "Potato", "50% world & shader\nStrips deco/glow", -108.f},
            {Graphics::kPerf,   "Perf",   "50% shader\nTrimmed sprites",            0.f},
            {Graphics::kExact,  "Exact",  "100% scale\nPixel-exact stock",        108.f},
        };

        for (const auto& card : cards) {
            auto* bg = CCScale9Sprite::create("square02b_001.png");
            bg->setContentSize({196.f, 152.f});
            bg->setScale(0.5f);
            bg->setColor({0, 0, 0});
            bg->setOpacity(75);
            m_mainLayer->addChildAtPosition(bg, Anchor::Center, {card.xOffset, -14.f});

            auto* btnSpr = createGeodeButton(card.name, false, GeodeButtonSprite::Default);
            auto* btn = Button::createWithNode(btnSpr, [this, preset = card.preset](auto*) {
                auto cb = std::move(onPick_);
                onClose(nullptr);
                if (cb) cb(preset);
            });
            btn->setScale(0.56f);
            m_mainLayer->addChildAtPosition(btn, Anchor::Center, {card.xOffset, 4.f});

            auto* hint = CCLabelBMFont::create(card.summary, "chatFont.fnt");
            hint->setAlignment(kCCTextAlignmentCenter);
            hint->limitLabelWidth(90.f, 0.56f, 0.32f);
            hint->setColor({195, 205, 220});
            m_mainLayer->addChildAtPosition(hint, Anchor::Center, {card.xOffset, -30.f});
        }
        return true;
    }

public:
    static void open(const char* title, const char* subtitle, std::function<void(int)> onPick) {
        auto* popup = new StarterProfilePopup;
        if (!popup->init(title, subtitle, std::move(onPick))) return delete popup;
        popup->autorelease();
        popup->show();
    }
};

class GraphicsPopup final : public GeodePopup {
    Ref<QualityNode> quality;
    std::function<void(const std::string&)> onSavedCallback_;
    std::vector<GraphicsProfile> working_;
    int selected_ = 0;

    TextInput* nameInput_ = nullptr;
    Button* prevProfileBtn_ = nullptr;
    Button* nextProfileBtn_ = nullptr;
    Button* deleteBtn_ = nullptr;
    SliderNode* shaderSlider = nullptr;
    SliderNode* worldSlider = nullptr;
    SliderNode* sharpSlider = nullptr;
    CCLabelBMFont* shaderText = nullptr;
    CCLabelBMFont* worldText = nullptr;
    CCLabelBMFont* upscaleText = nullptr;
    CCLabelBMFont* sharpText = nullptr;
    CCLabelBMFont* aaText = nullptr;
    static constexpr bool CustomGraphics::*flags[]{
        &CustomGraphics::skipGuards,
        &CustomGraphics::tightSprites,
        &CustomGraphics::halfResAdditive,
        &CustomGraphics::stripParticles,
        &CustomGraphics::stripGlow,
        &CustomGraphics::cullDeco,
        &CustomGraphics::fp32Math,
    };
    CCSprite* checks[std::size(flags)]{};
    GraphicsSettingValue originalValue{};
    bool saved = false;
    bool refreshing = false;
    bool syncingName = false;

    CustomGraphics& currentSettings() { return working_[selected_].settings; }
    const CustomGraphics& currentSettings() const { return working_[selected_].settings; }

    void refresh();
    void updateCustom(CustomGraphics c);
    void cycleProfile(int delta);
    void addNewProfile(int starterPreset);
    void deleteCurrentProfile();
    void exportSelected();
    void importFromFile();
    void commitAndSave();
    void onClose(CCObject* sender) override;
    bool init(QualityNode* owner, std::string_view initialProfile,
              std::function<void(const std::string&)> onSaved);

public:
    static void open(QualityNode* owner, std::string_view initialProfile = {},
                     std::function<void(const std::string&)> onSaved = {}) {
        auto* popup = new GraphicsPopup;
        if (!popup->init(owner, initialProfile, std::move(onSaved))) return delete popup;
        popup->autorelease();
        popup->show();
    }
};

void openGraphicsPopup(QualityNode* owner) {
    if (!owner) return;
    ensureProfilesLoaded();
    const auto val = owner->getValue();
    if (!val.customInitialized && gProfiles.size() <= 1 && !Mod::get()->hasLaunchArgument("snapshot-graphics")) {
        Ref<QualityNode> ref = owner;
        StarterProfilePopup::open(
            "Starter Profile",
            "Pick a preset to copy into Custom, then tweak anything you want:",
            [ref](int preset) {
                if (!ref) return;
                auto next = ref->getValue();
                next.preset = Graphics::kCustom;
                next.custom = Graphics::customFromPreset(preset);
                next.customInitialized = true;
                if (next.customProfile.empty() && !gProfiles.empty()) {
                    next.customProfile = gProfiles.front().name;
                }
                if (!gProfiles.empty()) {
                    gProfiles.front().settings = next.custom;
                    saveProfilesToDisk();
                }
                ref->setValue(next, nullptr);
                GraphicsPopup::open(ref, next.customProfile);
            });
        return;
    }
    GraphicsPopup::open(owner, val.customProfile);
}

void GraphicsPopup::refresh() {
    if (working_.empty()) working_.push_back(GraphicsProfile{});
    selected_ = std::clamp(selected_, 0, static_cast<int>(working_.size()) - 1);
    const auto& p = working_[selected_];
    const auto& c = p.settings;

    refreshing = true;
    syncingName = true;
    if (nameInput_) nameInput_->setString(p.name);
    syncingName = false;

    const bool multi = working_.size() > 1;
    if (prevProfileBtn_) { prevProfileBtn_->setEnabled(multi); prevProfileBtn_->setOpacity(multi ? 255 : 100); }
    if (nextProfileBtn_) { nextProfileBtn_->setEnabled(multi); nextProfileBtn_->setOpacity(multi ? 255 : 100); }
    if (deleteBtn_) { deleteBtn_->setEnabled(multi); deleteBtn_->setOpacity(multi ? 255 : 100); }

    shaderSlider->setValue(static_cast<float>(c.shaderPercent / 25 - 1));
    worldSlider->setValue(static_cast<float>(c.worldPercent / 25 - 1));
    sharpSlider->setValue(static_cast<float>(c.sharpness));
    shaderText->setString(fmt::format("{}%", c.shaderPercent).c_str());
    worldText->setString(fmt::format("{}%", c.worldPercent).c_str());
    upscaleText->setString(upscaleName(c.upscale).data());
    sharpText->setString(fmt::format("{}%", c.sharpness).c_str());
    aaText->setString(aaName(c.aa).data());
    for (size_t i = 0; i < std::size(flags); ++i) {
        checks[i]->setDisplayFrame(CCSpriteFrameCache::get()->spriteFrameByName(
            c.*flags[i] ? "GJ_checkOn_001.png" : "GJ_checkOff_001.png"));
    }
    refreshing = false;
}

void GraphicsPopup::updateCustom(CustomGraphics c) {
    if (refreshing || working_.empty()) return;
    working_[selected_].settings = c;
    if (quality) {
        auto val = quality->getValue();
        val.preset = Graphics::kCustom;
        val.custom = c;
        val.customInitialized = true;
        val.customProfile = working_[selected_].name;
        quality->setValue(val, nullptr);
    }
    refresh();
}

void GraphicsPopup::cycleProfile(int delta) {
    if (working_.size() <= 1) return;
    const int n = static_cast<int>(working_.size());
    selected_ = (selected_ + delta + n) % n;
    if (quality) {
        auto val = quality->getValue();
        val.preset = Graphics::kCustom;
        val.custom = working_[selected_].settings;
        val.customInitialized = true;
        val.customProfile = working_[selected_].name;
        quality->setValue(val, nullptr);
    }
    refresh();
}

void GraphicsPopup::addNewProfile(int starterPreset) {
    GraphicsProfile next;
    next.name = makeUniqueProfileName(working_, "Custom");
    next.settings = Graphics::customFromPreset(starterPreset);
    working_.push_back(std::move(next));
    selected_ = static_cast<int>(working_.size()) - 1;
    if (quality) {
        auto val = quality->getValue();
        val.preset = Graphics::kCustom;
        val.custom = working_[selected_].settings;
        val.customInitialized = true;
        val.customProfile = working_[selected_].name;
        quality->setValue(val, nullptr);
    }
    refresh();
}

void GraphicsPopup::deleteCurrentProfile() {
    if (working_.size() <= 1) return;
    working_.erase(working_.begin() + selected_);
    selected_ = std::min(selected_, static_cast<int>(working_.size()) - 1);
    if (quality) {
        auto val = quality->getValue();
        val.preset = Graphics::kCustom;
        val.custom = working_[selected_].settings;
        val.customInitialized = true;
        val.customProfile = working_[selected_].name;
        quality->setValue(val, nullptr);
    }
    refresh();
}

void GraphicsPopup::exportSelected() {
    if (working_.empty()) return;
    auto profile = working_[selected_];
    profile.name = trimProfileName(profile.name);
    if (profile.name.empty() || isReservedPresetName(profile.name)) profile.name = "Custom";
    const auto data = profileToJson(profile).dump(2);
    geode::utils::file::FilePickOptions opts;
    opts.defaultPath = Mod::get()->getSaveDir() / sanitizeProfileFileName(profile.name);
    opts.filters.push_back({"Feather Graphics Profile (.txt)", {"*.txt", "*.json"}});

    geode::async::spawn(
        geode::utils::file::pick(geode::utils::file::PickMode::SaveFile, std::move(opts)),
        [data, name = profile.name](geode::utils::file::PickResult res) {
            if (res.isErr()) {
                FLAlertLayer::create("Export Failed", res.unwrapErr(), "OK")->show();
                return;
            }
            const auto path = res.unwrap();
            if (!path) return;
            if (auto w = geode::utils::file::writeStringSafe(*path, data); w.isErr()) {
                FLAlertLayer::create("Export Failed", w.unwrapErr().toString(), "OK")->show();
            } else {
                FLAlertLayer::create("Exported", fmt::format("Saved '{}' successfully.", name), "OK")->show();
            }
        }
    );
}

void GraphicsPopup::importFromFile() {
    geode::utils::file::FilePickOptions opts;
    opts.defaultPath = Mod::get()->getSaveDir();
    opts.filters.push_back({"Feather Graphics Profile (.txt)", {"*.txt", "*.json"}});

    geode::async::spawn(
        geode::utils::file::pick(geode::utils::file::PickMode::OpenFile, std::move(opts)),
        [self = WeakRef<GraphicsPopup>(this)](geode::utils::file::PickResult res) {
            auto popup = self.lock();
            if (!popup) return;
            if (res.isErr()) {
                FLAlertLayer::create("Import Failed", res.unwrapErr(), "OK")->show();
                return;
            }
            const auto path = res.unwrap();
            if (!path) return;
            auto content = geode::utils::file::readString(*path);
            if (content.isErr()) {
                FLAlertLayer::create("Import Failed", content.unwrapErr().toString(), "OK")->show();
                return;
            }
            auto parsed = matjson::parse(*content);
            if (parsed.isErr()) {
                FLAlertLayer::create("Import Failed", "Invalid graphics profile file format.", "OK")->show();
                return;
            }
            auto prof = profileFromJson(*parsed);
            if (prof.isErr()) {
                FLAlertLayer::create("Import Failed", prof.unwrapErr(), "OK")->show();
                return;
            }
            auto imported = prof.unwrap();
            imported.name = makeUniqueProfileName(popup->working_, imported.name);
            popup->working_.push_back(std::move(imported));
            popup->selected_ = static_cast<int>(popup->working_.size()) - 1;
            if (popup->quality) {
                auto val = popup->quality->getValue();
                val.preset = Graphics::kCustom;
                val.custom = popup->working_[popup->selected_].settings;
                val.customInitialized = true;
                val.customProfile = popup->working_[popup->selected_].name;
                popup->quality->setValue(val, nullptr);
            }
            popup->refresh();
        }
    );
}

void GraphicsPopup::commitAndSave() {
    std::vector<GraphicsProfile> normalized;
    normalized.reserve(working_.size());
    std::string finalSelectedName;
    for (size_t i = 0; i < working_.size(); ++i) {
        auto p = working_[i];
        p.name = makeUniqueProfileName(normalized, p.name);
        if (static_cast<int>(i) == selected_) finalSelectedName = p.name;
        normalized.push_back(std::move(p));
    }
    if (normalized.empty()) {
        normalized.push_back(GraphicsProfile{});
        finalSelectedName = normalized.front().name;
    }

    gProfiles = std::move(normalized);
    gProfilesLoaded = true;
    saveProfilesToDisk();

    if (quality) {
        auto val = quality->getValue();
        val.preset = Graphics::kCustom;
        val.customInitialized = true;
        val.customProfile = finalSelectedName;
        if (const auto* p = findProfileInStore(finalSelectedName)) val.custom = p->settings;
        quality->setValue(val, nullptr);
    } else if (auto setting = getQualitySetting()) {

        auto val = setting->getValue();
        const std::string activeName = val.customProfile.empty() ? gProfiles.front().name : val.customProfile;
        if (const auto* p = findProfileInStore(activeName)) {
            if (val.custom != p->settings || val.customProfile != p->name) {
                val.custom = p->settings;
                val.customProfile = p->name;
                setting->setValue(val);
            }
        } else {
            val.customProfile = gProfiles.front().name;
            val.custom = gProfiles.front().settings;
            setting->setValue(val);
        }
    }

    refreshAllQualityNodes();
    gdopti::notifyGraphicsProfilesChanged();

    saved = true;
    auto cb = std::move(onSavedCallback_);
    onClose(nullptr);
    if (cb) cb(finalSelectedName);
}

void GraphicsPopup::onClose(CCObject* sender) {
    if (!saved && quality) {
        quality->setValue(originalValue, nullptr);
    }
    GeodePopup::onClose(sender);
}

bool GraphicsPopup::init(QualityNode* owner, std::string_view initialProfile,
                         std::function<void(const std::string&)> onSaved) {
    if (!GeodePopup::init(438.f, 312.f)) return false;
    quality = owner;
    onSavedCallback_ = std::move(onSaved);
    ensureProfilesLoaded();
    working_ = gProfiles;

    if (quality) {
        originalValue = quality->getValue();
    }

    std::string wantName(initialProfile);
    if (wantName.empty() && quality) wantName = originalValue.customProfile;
    selected_ = 0;
    if (!wantName.empty()) {
        for (size_t i = 0; i < working_.size(); ++i) {
            if (working_[i].name == wantName) {
                selected_ = static_cast<int>(i);
                break;
            }
        }
    }
    if (quality && originalValue.customInitialized &&
        (originalValue.customProfile.empty() || originalValue.customProfile == working_[selected_].name)) {
        working_[selected_].settings = originalValue.custom;
    }

    setTitle("Advanced Graphics", "goldFont.fnt", 0.68f, 15.f);

    constexpr float barY = 264.f;
    auto* prevSpr = CCSprite::createWithSpriteFrameName("navArrowBtn_001.png");
    prevSpr->setFlipX(true);
    prevProfileBtn_ = Button::createWithNode(prevSpr, [this](auto*) { cycleProfile(-1); });
    prevProfileBtn_->setScale(0.26f);
    prevProfileBtn_->setPosition({24.f, barY});
    m_mainLayer->addChild(prevProfileBtn_, 3);

    nameInput_ = TextInput::create(148.f, "Profile Name", "bigFont.fnt");
    nameInput_->setScale(0.68f);
    nameInput_->setMaxCharCount(24);
    nameInput_->setCommonFilter(CommonFilter::Any);
    nameInput_->setPosition({86.f, barY});
    nameInput_->setCallback([this](const std::string& text) {
        if (syncingName || working_.empty()) return;
        const auto trimmed = trimProfileName(text);
        if (!trimmed.empty() && !isReservedPresetName(trimmed)) {
            working_[selected_].name = trimmed;
        }
    });
    m_mainLayer->addChild(nameInput_, 3);

    auto* nextSpr = CCSprite::createWithSpriteFrameName("navArrowBtn_001.png");
    nextProfileBtn_ = Button::createWithNode(nextSpr, [this](auto*) { cycleProfile(1); });
    nextProfileBtn_->setScale(0.26f);
    nextProfileBtn_->setPosition({149.f, barY});
    m_mainLayer->addChild(nextProfileBtn_, 3);

    auto* newBtn = Button::createWithNode(createGeodeButton("+ New", false, GeodeButtonSprite::Default), [this](auto*) {
        if (Mod::get()->hasLaunchArgument("snapshot-graphics")) {
            addNewProfile(Graphics::kPerf);
            return;
        }
        WeakRef<GraphicsPopup> self = this;
        StarterProfilePopup::open(
            "New Graphics Profile",
            "Choose a preset to start this profile from:",
            [self](int preset) {
                if (auto popup = self.lock()) popup->addNewProfile(preset);
            });
    });
    newBtn->setScale(0.42f);
    newBtn->setPosition({194.f, barY});
    m_mainLayer->addChild(newBtn, 3);

    auto* importBtn = Button::createWithNode(createGeodeButton("Import", false, GeodeButtonSprite::Default), [this](auto*) {
        importFromFile();
    });
    importBtn->setScale(0.42f);
    importBtn->setPosition({257.f, barY});
    m_mainLayer->addChild(importBtn, 3);

    auto* exportBtn = Button::createWithNode(createGeodeButton("Export", false, GeodeButtonSprite::Default), [this](auto*) {
        exportSelected();
    });
    exportBtn->setScale(0.42f);
    exportBtn->setPosition({321.f, barY});
    m_mainLayer->addChild(exportBtn, 3);

    deleteBtn_ = Button::createWithNode(createGeodeButton("Delete", false, GeodeButtonSprite::Delete), [this](auto*) {
        deleteCurrentProfile();
    });
    deleteBtn_->setScale(0.42f);
    deleteBtn_->setPosition({385.f, barY});
    m_mainLayer->addChild(deleteBtn_, 3);

    struct RowSpec {
        const char* title;
        const char* info;
        enum Kind { ShaderSlider, WorldSlider, UpscaleCycle, SharpSlider, AACycle, Toggle } kind;
        int flagIndex;
    };

    constexpr RowSpec rows[]{
        {"Shader Resolution",
         "Scales GD's **ShaderLayer** post-processing buffer (`25%-100%`). Lower values cut GPU cost on shader-heavy levels without shrinking the HUD.",
         RowSpec::ShaderSlider, -1},
        {"World Render Scale",
         "Renders the level world at a lower internal resolution (`25%-100%`) and upscales it to fill the screen while keeping the HUD crisp. Big GPU fill-rate boost on high-res monitors.",
         RowSpec::WorldSlider, -1},
        {"Upscaling Filter",
         "Controls how scaled world and shader targets are stretched to full screen.\n\n- **Bilinear (Default):** Smooth native interpolation.\n- **Nearest:** Crisp pixel-art look with sharp edges.",
         RowSpec::UpscaleCycle, -1},
        {"Sharpness",
         "Applies **AMD FidelityFX CAS** contrast-adaptive sharpening (`0%-100%`). Helps recover crisp detail when using a lower World Render Scale, or adds subtle crispness at native resolution. Zero GPU cost at `0%`.",
         RowSpec::SharpSlider, -1},
        {"Anti-Aliasing (FXAA)",
         "Optional single-pass **FXAA** post-processing to smooth jagged diagonal edges on spikes, slopes, and rotated blocks.\n\n- **Off (Default):** Zero GPU cost.\n- **Low:** Fast and sharp.\n- **High:** Smoother long diagonals.",
         RowSpec::AACycle, -1},
        {"Skip Sub-Pixel & Order Guards",
         "Relaxes strict sub-pixel and overlapping draw-order safety checks so more objects stay on the fast GPU path. Higher CPU/GPU performance with rare tiny visual differences.",
         RowSpec::Toggle, 0},
        {"Trim Transparent Corners",
         "Fits tighter convex polygons around non-rectangular sprites (spikes, slopes, circles, glow) so the GPU skips empty transparent corners. Practically indistinguishable from Exact with a clear fill-rate boost.",
         RowSpec::Toggle, 1},
        {"Half-Res Additive Glow",
         "Renders additive glow layers into a half-resolution depth-masked buffer and composites them back onto the level. Can give a huge FPS boost on extreme glow-heavy levels (like Heliopolis), especially paired with Trim Transparent Corners.\n\n**Downsides:** Can be slower on lighter levels due to extra pass overhead, and may slightly change glow brightness behind semi-transparent layers. Best saved as a per-level Custom profile.",
         RowSpec::Toggle, 2},
        {"Strip Decorative Particles",
         "Disables non-gameplay decorative particle emitters while keeping player particles (trails, jumps, ship, orbs) intact.",
         RowSpec::Toggle, 3},
        {"Strip Glow & Gradient Deco",
         "Removes heavy additive glow and gradient background decorations to drastically reduce GPU overdraw on dense levels.",
         RowSpec::Toggle, 4},
        {"Cull Faint / Tiny Deco",
         "Skips nearly invisible or sub-pixel decorative sprites that contribute little to the final image.",
         RowSpec::Toggle, 5},
        {"Fast FP32 Math",
         "Uses single precision for GPU motion and effects. Small movements can drift or shimmer far from the start of a level. Leave off for exact visuals.",
         RowSpec::Toggle, 6},
    };

    Button* toggles[std::size(flags)]{};
    Button* upscaleNext = nullptr;
    Button* aaNext = nullptr;

    constexpr float listW = 392.f;
    constexpr float listH = 198.f;
    constexpr float listCenterX = 212.f;
    constexpr float listCenterY = 144.f;
    constexpr CCSize listSize{listW, listH};
    constexpr float rowHeight = 26.f;
    const float contentH = std::max(listH, rowHeight * static_cast<float>(std::size(rows)));

    auto* listBg = CCLayerColor::create({0, 0, 0, 75}, listSize.width, listSize.height);
    listBg->ignoreAnchorPointForPosition(false);
    listBg->setAnchorPoint({0.5f, 0.5f});
    listBg->setPosition({listCenterX, listCenterY});
    m_mainLayer->addChild(listBg);

    auto* scroll = ScrollLayer::create(listSize);
    scroll->setPosition({listCenterX, listCenterY});
    m_mainLayer->addChild(scroll, 2);

    auto* content = scroll->m_contentLayer;
    content->setContentSize({listW, contentH});

    for (size_t row = 0; row < std::size(rows); ++row) {
        const auto& spec = rows[row];
        const float y = contentH - (static_cast<float>(row) + 0.5f) * rowHeight;

        auto* stripe = CCLayerColor::create(
            ccColor4B{0, 0, 0, static_cast<GLubyte>(row % 2 == 0 ? 60 : 20)},
            listW, rowHeight);
        stripe->ignoreAnchorPointForPosition(false);
        stripe->setAnchorPoint({0.5f, 0.5f});
        stripe->setPosition({listW * 0.5f, y});
        content->addChild(stripe);

        const bool wideLabel = spec.kind == RowSpec::Toggle;
        auto* label = CCLabelBMFont::create(spec.title, "bigFont.fnt");
        label->limitLabelWidth(wideLabel ? 276.f : 174.f, 0.37f, 0.12f);
        label->setAnchorPoint({0.f, 0.5f});
        label->setPosition({12.f, y});
        content->addChild(label);

        auto* infoSpr = CCSprite::createWithSpriteFrameName("GJ_infoIcon_001.png");
        auto* infoBtn = Button::createWithNode(infoSpr, [title = spec.title, info = spec.info](auto*) {
            MDPopup::create(title, info, "OK")->show();
        });
        infoBtn->setScale(0.44f);
        infoBtn->setPosition({12.f + label->getScaledContentWidth() + 10.f, y});
        content->addChild(infoBtn);

        switch (spec.kind) {
            case RowSpec::ShaderSlider:
            case RowSpec::WorldSlider:
            case RowSpec::SharpSlider: {
                const bool isSharp = spec.kind == RowSpec::SharpSlider;
                auto* value = CCLabelBMFont::create("", "bigFont.fnt");
                value->setScale(0.36f);
                value->setAnchorPoint({1.f, 0.5f});
                value->setPosition({260.f, y});
                content->addChild(value);
                auto* slider = makeSlider(102.f, isSharp ? 100 : 3, 1.f, [this, kind = spec.kind](auto*, float v) {
                    auto c = currentSettings();
                    const int step = static_cast<int>(std::round(v));
                    if (kind == RowSpec::ShaderSlider) c.shaderPercent = 25 * (1 + std::clamp(step, 0, 3));
                    else if (kind == RowSpec::WorldSlider) c.worldPercent = 25 * (1 + std::clamp(step, 0, 3));
                    else c.sharpness = std::clamp(step, 0, 100);
                    updateCustom(c);
                });
                slider->setScale(0.48f);
                slider->setContentWidth(102.f / slider->getScale());
                slider->setPosition({324.f, y});
                content->addChild(slider);
                if (spec.kind == RowSpec::ShaderSlider) {
                    shaderSlider = slider;
                    shaderText = value;
                } else if (spec.kind == RowSpec::WorldSlider) {
                    worldSlider = slider;
                    worldText = value;
                } else {
                    sharpSlider = slider;
                    sharpText = value;
                }
                break;
            }
            case RowSpec::UpscaleCycle:
            case RowSpec::AACycle: {
                const bool isAA = spec.kind == RowSpec::AACycle;
                const auto cycle = [this, isAA](int delta) {
                    auto c = currentSettings();
                    if (isAA) {
                        const int next = (static_cast<int>(c.aa) + delta + 3) % 3;
                        c.aa = static_cast<AntiAliasing>(next);
                    } else {
                        const int next = (static_cast<int>(c.upscale) + delta + 2) % 2;
                        c.upscale = static_cast<UpscaleFilter>(next);
                    }
                    updateCustom(c);
                };
                auto* leftSpr = CCSprite::createWithSpriteFrameName("navArrowBtn_001.png");
                leftSpr->setFlipX(true);
                auto* leftBtn = Button::createWithNode(leftSpr, [cycle](auto*) { cycle(-1); });
                leftBtn->setScale(0.28f);
                leftBtn->setPosition({274.f, y});
                content->addChild(leftBtn);

                auto* text = CCLabelBMFont::create("", "bigFont.fnt");
                text->setScale(0.36f);
                text->setPosition({324.f, y});
                content->addChild(text);

                auto* rightSpr = CCSprite::createWithSpriteFrameName("navArrowBtn_001.png");
                auto* rightBtn = Button::createWithNode(rightSpr, [cycle](auto*) { cycle(1); });
                rightBtn->setScale(0.28f);
                rightBtn->setPosition({374.f, y});
                content->addChild(rightBtn);

                if (isAA) {
                    aaText = text;
                    aaNext = rightBtn;
                } else {
                    upscaleText = text;
                    upscaleNext = rightBtn;
                }
                break;
            }
            case RowSpec::Toggle: {
                const int i = spec.flagIndex;
                checks[i] = CCSprite::createWithSpriteFrameName("GJ_checkOff_001.png");
                auto* button = Button::createWithNode(checks[i], [this, i](auto*) {
                    auto c = currentSettings();
                    c.*flags[i] = !(c.*flags[i]);
                    updateCustom(c);
                });
                toggles[i] = button;
                button->setScale(0.52f);
                button->setPosition({370.f, y});
                content->addChild(button);
                break;
            }
        }
    }
    scroll->moveToTop();

    auto* borders = createGeodeListBorders(listSize);
    borders->setPosition({listCenterX, listCenterY});
    m_mainLayer->addChild(borders, 5);

    if (auto* bar = Scrollbar::create(scroll, Scrollbar::Style::Geode)) {
        bar->setPosition({listCenterX + listSize.width * 0.5f + 10.f, listCenterY});
        m_mainLayer->addChild(bar, 5);
    }

    auto* resetSpr = createGeodeButton("Reset", false, GeodeButtonSprite::Default);
    auto* reset = Button::createWithNode(resetSpr, [this](auto*) {
        if (Mod::get()->hasLaunchArgument("snapshot-graphics")) {
            updateCustom(CustomGraphics{});
            return;
        }
        WeakRef<GraphicsPopup> self = this;
        StarterProfilePopup::open(
            "Reset Profile",
            "Choose a starter preset to reset this profile to:",
            [self](int preset) {
                if (auto popup = self.lock()) {
                    popup->updateCustom(Graphics::customFromPreset(preset));
                }
            });
    });
    reset->setScale(0.56f);
    m_mainLayer->addChildAtPosition(reset, Anchor::Bottom, {-50.f, 22.f});

    auto* saveSpr = createGeodeButton("Save", false, GeodeButtonSprite::Default);
    auto* save = Button::createWithNode(saveSpr, [this](auto*) {
        commitAndSave();
    });
    save->setScale(0.56f);
    m_mainLayer->addChildAtPosition(save, Anchor::Bottom, {50.f, 22.f});

    refresh();

    if (quality && Mod::get()->hasLaunchArgument("snapshot-graphics")) {
        const auto before = quality->getValue();
        const auto beforeWorking = working_;
        const int beforeSelected = selected_;
        bool valid = true;
        auto* presets = quality->getButtonMenu()->getChildByType<SliderNode>(0);

        for (int step = 0; step < 4; ++step) {
            shaderSlider->setValue(static_cast<float>(step));
            valid &= quality->getValue().custom.shaderPercent == 25 * (step + 1);
            worldSlider->setValue(static_cast<float>(step));
            valid &= quality->getValue().custom.worldPercent == 25 * (step + 1);
        }

        sharpSlider->setValue(42.f);
        valid &= quality->getValue().custom.sharpness == 42;

        upscaleNext->selected();
        upscaleNext->activate();
        valid &= quality->getValue().custom.upscale == UpscaleFilter::Nearest;

        aaNext->selected();
        aaNext->activate();
        valid &= quality->getValue().custom.aa == AntiAliasing::Low;
        aaNext->selected();
        aaNext->activate();
        valid &= quality->getValue().custom.aa == AntiAliasing::High;

        for (size_t i = 0; i < std::size(flags); ++i) {
            toggles[i]->selected();
            toggles[i]->activate();
            valid &= quality->getValue().custom.*flags[i] != before.custom.*flags[i];
        }

        addNewProfile(Graphics::kPerf);
        valid &= working_.size() == beforeWorking.size() + 1;
        const auto exported = profileToJson(working_.back());
        const auto reimported = profileFromJson(exported);
        valid &= reimported.isOk() && reimported.unwrap() == working_.back();
        deleteCurrentProfile();
        valid &= working_.size() == beforeWorking.size();

        const auto savedCustom = quality->getValue().custom;
        valid &= quality->getValue().resolved().fp32Math == savedCustom.fp32Math;
        valid &= quality->getValue().resolved().halfResAdditive == savedCustom.halfResAdditive;
        valid &= !Graphics::fromPreset(Graphics::kExact).fp32Math;
        valid &= !Graphics::fromPreset(Graphics::kExact).halfResAdditive;
        using Codec = matjson::Serialize<GraphicsSettingValue>;
        const auto serialized = Codec::toJson(quality->getValue());
        valid &= Codec::fromJson(serialized).unwrapOr(GraphicsSettingValue{}) == quality->getValue();
        for (int step = 0; step <= Graphics::kExact; ++step) {
            presets->setValue(static_cast<float>(step));
            valid &= quality->getValue().preset == step &&
                     quality->getValue().resolved() == Graphics::fromPreset(step) &&
                     quality->getValue().custom == savedCustom;
        }
        presets->setValue(static_cast<float>(Graphics::kCustom));
        valid &= quality->getValue().preset == Graphics::kCustom &&
                 quality->getValue().custom == savedCustom &&
                 quality->getValue().resolved().fp32Math == savedCustom.fp32Math;

        reset->selected();
        reset->activate();
        valid &= quality->getValue().custom == CustomGraphics{};

        working_ = beforeWorking;
        selected_ = beforeSelected;
        quality->setValue(before, nullptr);
        refresh();
        log::info("Graphics UI: presets, scales, filter, sharpness, fxaa, toggles, half-res additive, profiles, FP32 math, Custom persistence and Reset passed={}", valid);
    }
    return true;
}

SettingNodeV3* QualitySetting::createNode(float width) {
    auto* node = new QualityNode;
    if (!node->init(std::static_pointer_cast<QualitySetting>(shared_from_this()), width)) {
        delete node;
        return nullptr;
    }
    node->autorelease();
    return node;
}
}

Graphics gdopti::graphicsSettings() {
    auto setting = getQualitySetting();
    return setting ? setting->getValue().resolved() : Graphics{};
}

CustomGraphics gdopti::savedCustomGraphics() {
    auto setting = getQualitySetting();
    return setting ? setting->getValue().custom : CustomGraphics{};
}

std::vector<GraphicsProfile> gdopti::allCustomGraphicsProfiles() {
    ensureProfilesLoaded();
    return gProfiles;
}

std::vector<std::string> gdopti::allCustomGraphicsProfileNames() {
    ensureProfilesLoaded();
    std::vector<std::string> names;
    names.reserve(gProfiles.size());
    for (const auto& p : gProfiles) names.push_back(p.name);
    return names;
}

std::string gdopti::activeGlobalCustomProfileName() {
    ensureProfilesLoaded();
    if (auto setting = getQualitySetting()) {
        const auto& name = setting->getValue().customProfile;
        if (!name.empty() && findProfileInStore(name)) return name;
    }
    return gProfiles.empty() ? "Custom" : gProfiles.front().name;
}

bool gdopti::hasCustomGraphicsProfile(std::string_view name) {
    return findProfileInStore(name) != nullptr;
}

CustomGraphics gdopti::customGraphicsForProfile(std::string_view name) {
    if (const auto* p = findProfileInStore(name)) return p->settings;
    return savedCustomGraphics();
}

void gdopti::openCustomGraphicsPopup(std::string_view profileName,
                                     std::function<void(const std::string&)> onSaved) {
    GraphicsPopup::open(nullptr, profileName, std::move(onSaved));
}

void gdopti::onGraphicsProfilesChanged(std::function<void()> callback) {
    gProfileListeners.push_back(std::move(callback));
}

void gdopti::notifyGraphicsProfilesChanged() {
    for (const auto& fn : gProfileListeners) {
        if (fn) fn();
    }
}

$execute {
    auto* mod = Mod::get();
    if (auto result = mod->registerCustomSettingType("graphics-quality", &parse<QualitySetting>); !result)
        log::error("Graphics Quality registration failed: {}", result.unwrapErr());
}
