#include "TriggerOverrides.hpp"
#include "gpu/LivePixelDiff.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/EffectGameObject.hpp>
#include <Geode/binding/GJGameLevel.hpp>
#include <Geode/binding/ObjectToolbox.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/modify/EffectGameObject.hpp>
#include <Geode/modify/GJGameLevel.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/Scrollbar.hpp>
#include <Geode/ui/ScrollLayer.hpp>
#include <Geode/ui/Style.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/file.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;
using gdopti::TriggerOverrideMode;

namespace {

enum class OverrideCategory : int {
    Shaders = 0,
    Motion = 1,
    Area = 2,
    VisualsCamera = 3,
};

struct OverrideSpec {
    const char* key;
    const char* title;
    OverrideCategory category;
    const char* spriteFrame;
    bool supportsInstant;
    bool safeMode;
    int fixedObjectId;
};

constexpr OverrideSpec kSpecs[]{

    {"shader-all",              "All 2.2 Shaders",   OverrideCategory::Shaders, "edit_eShaderBtn_001.png",          true,  false, -1},
    {"shader-shockwave",        "Shock Wave",        OverrideCategory::Shaders, "edit_eSh_ShockWaveBtn_001.png",    true,  false, 2904},
    {"shader-shockline",        "Shock Line",        OverrideCategory::Shaders, "edit_eSh_ShockLineBtn_001.png",    true,  false, 2905},
    {"shader-glitch",           "Glitch",            OverrideCategory::Shaders, "edit_eSh_GlitchBtn_001.png",       true,  false, 2907},
    {"shader-chromatic",        "Chromatic",         OverrideCategory::Shaders, "edit_eSh_ChromaticBtn_001.png",    true,  false, 2909},
    {"shader-chromatic-glitch", "Chromatic Glitch",  OverrideCategory::Shaders, "edit_eSh_ChromaticGlitchBtn_001.png", true, false, 2910},
    {"shader-pixelate",         "Pixelate",          OverrideCategory::Shaders, "edit_eSh_PixelateBtn_001.png",     true,  false, 2911},
    {"shader-lens-circle",      "Lens Circle",       OverrideCategory::Shaders, "edit_eSh_LensCircleBtn_001.png",   true,  false, 2912},
    {"shader-radial-blur",      "Radial Blur",       OverrideCategory::Shaders, "edit_eSh_RadialBlurBtn_001.png",   true,  false, 2913},
    {"shader-motion-blur",      "Motion Blur",       OverrideCategory::Shaders, "edit_eSh_MotionBlurBtn_001.png",   true,  false, 2914},
    {"shader-bulge",            "Bulge",             OverrideCategory::Shaders, "edit_eSh_BulgeBtn_001.png",        true,  false, 2915},
    {"shader-pinch",            "Pinch",             OverrideCategory::Shaders, "edit_eSh_PinchBtn_001.png",        true,  false, 2916},
    {"shader-grayscale",        "Grayscale",         OverrideCategory::Shaders, "edit_eSh_GrayscaleBtn_001.png",    true,  false, 2917},
    {"shader-sepia",            "Sepia",             OverrideCategory::Shaders, "edit_eSh_SepiaBtn_001.png",        true,  false, 2919},
    {"shader-invert-color",     "Invert Color",      OverrideCategory::Shaders, "edit_eSh_InvertColorBtn_001.png",  true,  false, 2920},
    {"shader-hue-shift",        "Hue Shift",         OverrideCategory::Shaders, "edit_eSh_HueBtn_001.png",          true,  false, 2921},
    {"shader-edit-color",       "Edit Color",        OverrideCategory::Shaders, "edit_eSh_EditColorBtn_001.png",    true,  false, 2922},
    {"shader-split-screen",     "Split Screen",      OverrideCategory::Shaders, "edit_eSh_SplitScreenBtn_001.png",  true,  false, 2923},

    {"move",                    "Move",              OverrideCategory::Motion,  "edit_eMoveComBtn_001.png",         true,  true,  901},
    {"rotate",                  "Rotate",            OverrideCategory::Motion,  "edit_eRotateComBtn_001.png",       true,  true,  1346},
    {"scale",                   "Scale",             OverrideCategory::Motion,  "edit_eScaleComBtn_001.png",        true,  true,  2067},
    {"follow",                  "Follow",            OverrideCategory::Motion,  "edit_eFollowComBtn_001.png",       true,  true,  1347},
    {"follow-y",                "Follow Player Y",   OverrideCategory::Motion,  "edit_eFollowPComBtn_001.png",      true,  true,  1814},
    {"adv-follow",              "Advanced Follow",   OverrideCategory::Motion,  "edit_eAdvFollowBtn_001.png",       true,  true,  3016},
    {"keyframe",                "Keyframe",          OverrideCategory::Motion,  "edit_eKeyframeBtn_001.png",        false, true,  3033},
    {"toggle",                  "Toggle",            OverrideCategory::Motion,  "edit_eToggleBtn_001.png",          false, true,  1049},

    {"area-move",               "Area Move",         OverrideCategory::Area,    "edit_eAreaMoveBtn_001.png",        false, true,  3006},
    {"area-rotate",             "Area Rotate",       OverrideCategory::Area,    "edit_eAreaRotateBtn_001.png",      false, true,  3007},
    {"area-scale",              "Area Scale",        OverrideCategory::Area,    "edit_eAreaScaleBtn_001.png",       false, true,  3008},
    {"area-fade",               "Area Fade",         OverrideCategory::Area,    "edit_eAreaFadeBtn_001.png",        false, false, 3009},
    {"area-tint",               "Area Tint",         OverrideCategory::Area,    "edit_eAreaTintBtn_001.png",        false, false, 3010},

    {"shake",                   "Shake",             OverrideCategory::VisualsCamera, "edit_eShakeBtn_001.png",     false, false, 1520},
    {"pulse",                   "Pulse",             OverrideCategory::VisualsCamera, "edit_ePulseBtn_001.png",     true,  false, 1006},
    {"alpha",                   "Alpha",             OverrideCategory::VisualsCamera, "edit_eAlphaBtn_001.png",     true,  false, 1007},
    {"color",                   "Color",             OverrideCategory::VisualsCamera, "edit_eChangeBG_001.png",     true,  false, 899},
    {"enter",                   "Enter Effects",     OverrideCategory::VisualsCamera, "edit_eEnterMoveBtn_001.png", false, false, -2},
    {"cam-zoom",                "Camera Zoom",       OverrideCategory::VisualsCamera, "edit_eZoomBtn_001.png",      true,  true,  1913},
    {"cam-static",              "Camera Static",     OverrideCategory::VisualsCamera, "edit_eStaticBtn_001.png",    true,  true,  1914},
    {"cam-offset",              "Camera Offset",     OverrideCategory::VisualsCamera, "edit_eOffsetBtn_001.png",    true,  true,  1916},
    {"cam-rotate",              "Camera Rotate",     OverrideCategory::VisualsCamera, "edit_eCamRotBtn_001.png",    true,  true,  2015},
};

constexpr size_t kSpecCount = std::size(kSpecs);
constexpr size_t kAllShadersIdx = 0;

constexpr std::array<const char*, 4> kCategoryTitles{
    "2.2 Shaders  (Visual Only)",
    "Motion & Gameplay  (Safe Mode)",
    "Area Effects",
    "Visuals & Camera",
};

std::array<TriggerOverrideMode, kSpecCount> gModes{};
bool gLoaded = false;
bool gLookupBuilt = false;
bool gAttemptTainted = false;

constexpr int kMaxObjectId = 4096;
std::array<int8_t, kMaxObjectId> gObjectToSpec{};
std::array<bool, kMaxObjectId> gIsShaderObject{};

std::array<Hook*, 4> gHooks{};

class TriggerOverridesSettingNode;
std::vector<TriggerOverridesSettingNode*> gSettingNodes;

void refreshSettingNodes();

auto storePath() {
    return Mod::get()->getSaveDir() / "trigger-overrides.json";
}

bool featherEnabled() {
    const auto* mod = Mod::get();
    return mod && mod->getSettingValue<bool>("enabled") && !gdopti::gpu::isLivePixelDiffActive();
}

bool hasAnyConfiguredOverride() {
    for (auto m : gModes) {
        if (m != TriggerOverrideMode::Normal) return true;
    }
    return false;
}

bool hasGameplayOverride() {
    for (size_t i = 0; i < kSpecCount; ++i) {
        if (kSpecs[i].safeMode && gModes[i] != TriggerOverrideMode::Normal) return true;
    }
    return false;
}

void setHookState(size_t idx, bool enabled) {
    auto* h = gHooks[idx];
    if (!h || h->isEnabled() == enabled) return;
    if (auto res = h->toggle(enabled); res.isErr()) {
        log::warn("Trigger Overrides could not toggle {}: {}", h->getDisplayName(), res.unwrapErr());
    }
}

void syncHooks() {
    const bool active = featherEnabled();
    const bool anyOverride = active && hasAnyConfiguredOverride();
    if (active && hasGameplayOverride() && PlayLayer::get()) {
        gAttemptTainted = true;
    }
    const bool safe = active && (hasGameplayOverride() || gAttemptTainted);
    setHookState(0, anyOverride);
    setHookState(1, safe);
    setHookState(2, safe);
    setHookState(3, safe);
}

void ensureLookupBuilt() {
    if (gLookupBuilt) return;
    gLookupBuilt = true;
    gObjectToSpec.fill(-1);
    gIsShaderObject.fill(false);

    std::unordered_map<std::string_view, int8_t> frameToSpec;
    for (size_t i = 0; i < kSpecCount; ++i) {
        if (kSpecs[i].fixedObjectId > 0 && kSpecs[i].fixedObjectId < kMaxObjectId) {
            gObjectToSpec[kSpecs[i].fixedObjectId] = static_cast<int8_t>(i);
            if (kSpecs[i].category == OverrideCategory::Shaders) {
                gIsShaderObject[kSpecs[i].fixedObjectId] = true;
            }
        }
        if (kSpecs[i].fixedObjectId >= 0 && kSpecs[i].spriteFrame && kSpecs[i].spriteFrame[0]) {
            frameToSpec[kSpecs[i].spriteFrame] = static_cast<int8_t>(i);
        }
    }

    if (auto* toolbox = ObjectToolbox::sharedState()) {
        for (int id = 1; id < kMaxObjectId; ++id) {
            const char* frame = toolbox->intKeyToFrame(id);
            if (!frame || !frame[0]) continue;
            const std::string_view sv{frame};
            if (auto it = frameToSpec.find(sv); it != frameToSpec.end()) {
                gObjectToSpec[id] = it->second;
                if (kSpecs[it->second].category == OverrideCategory::Shaders) {
                    gIsShaderObject[id] = true;
                }
            }
            if (sv.starts_with("edit_eSh_")) {
                gIsShaderObject[id] = true;
            }
        }
    }

    int8_t enterSpecIdx = -1;
    for (size_t i = 0; i < kSpecCount; ++i) {
        if (kSpecs[i].fixedObjectId == -2) {
            enterSpecIdx = static_cast<int8_t>(i);
            break;
        }
    }
    if (enterSpecIdx >= 0) {
        for (int id : {22, 23, 24, 25, 26, 27, 28, 56, 57, 58, 59, 3017, 3018, 3019, 3020, 3021}) {
            if (id < kMaxObjectId) gObjectToSpec[id] = enterSpecIdx;
        }
    }

    for (size_t i = 0; i < kSpecCount; ++i) {
        const std::string_view k = kSpecs[i].key;
        if (k == "keyframe") gObjectToSpec[3032] = static_cast<int8_t>(i);
        else if (k == "area-move") gObjectToSpec[3011] = static_cast<int8_t>(i);
        else if (k == "area-rotate") gObjectToSpec[3012] = static_cast<int8_t>(i);
        else if (k == "area-scale") gObjectToSpec[3013] = static_cast<int8_t>(i);
        else if (k == "area-fade") gObjectToSpec[3014] = static_cast<int8_t>(i);
        else if (k == "area-tint") gObjectToSpec[3015] = static_cast<int8_t>(i);
    }
}

void loadFromDisk() {
    if (gLoaded) return;
    gLoaded = true;
    gModes.fill(TriggerOverrideMode::Normal);
    auto res = geode::utils::file::readJson(storePath());
    if (res.isErr() || !res.unwrap().isObject()) return;
    const auto& obj = res.unwrap();
    for (size_t i = 0; i < kSpecCount; ++i) {
        if (!obj.contains(kSpecs[i].key)) continue;
        const auto s = obj[kSpecs[i].key].asString().unwrapOr("normal");
        if (s == "off") gModes[i] = TriggerOverrideMode::Off;
        else if (s == "instant" && kSpecs[i].supportsInstant) gModes[i] = TriggerOverrideMode::Instant;
        else gModes[i] = TriggerOverrideMode::Normal;
    }
}

void saveToDisk() {
    matjson::Value obj = matjson::makeObject({});
    for (size_t i = 0; i < kSpecCount; ++i) {
        if (gModes[i] == TriggerOverrideMode::Off) obj[kSpecs[i].key] = "off";
        else if (gModes[i] == TriggerOverrideMode::Instant) obj[kSpecs[i].key] = "instant";
    }
    (void)geode::utils::file::writeStringSafe(storePath(), obj.dump(2));
}

TriggerOverrideMode resolveModeForObject(int objectId) {
    if (objectId <= 0 || objectId >= kMaxObjectId) return TriggerOverrideMode::Normal;
    ensureLookupBuilt();
    const int8_t idx = gObjectToSpec[objectId];
    if (idx >= 0) {
        const auto specific = gModes[static_cast<size_t>(idx)];
        if (specific != TriggerOverrideMode::Normal) return specific;
    }
    if (gIsShaderObject[objectId]) {
        return gModes[kAllShadersIdx];
    }
    return TriggerOverrideMode::Normal;
}

std::string toLowerCopy(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

const char* modeLabel(TriggerOverrideMode m) {
    switch (m) {
        case TriggerOverrideMode::Off: return "Off";
        case TriggerOverrideMode::Instant: return "Instant";
        default: return "Normal";
    }
}

ccColor3B modeColor(TriggerOverrideMode m) {
    switch (m) {
        case TriggerOverrideMode::Off: return {255, 115, 115};
        case TriggerOverrideMode::Instant: return {115, 225, 255};
        default: return {255, 255, 255};
    }
}

class TriggerOverridesPopup final : public GeodePopup {
    std::array<TriggerOverrideMode, kSpecCount> working_{};
    std::string filterText_;
    ScrollLayer* scroll_ = nullptr;
    CCLabelBMFont* safeBanner_ = nullptr;

    bool workingHasSafeMode() const {
        for (size_t i = 0; i < kSpecCount; ++i) {
            if (kSpecs[i].safeMode && working_[i] != TriggerOverrideMode::Normal) return true;
        }
        return false;
    }

    void updateSafeBanner() {
        const bool safe = workingHasSafeMode();
        if (safeBanner_) {
            safeBanner_->setString(safe ? "Safe Mode: ON" : "Safe Mode: Off");
            safeBanner_->setColor(safe ? ccColor3B{255, 195, 85} : ccColor3B{175, 185, 195});
        }
    }

    void cycleMode(size_t idx, int delta) {
        const int count = kSpecs[idx].supportsInstant ? 3 : 2;
        const int cur = static_cast<int>(working_[idx]);
        working_[idx] = static_cast<TriggerOverrideMode>((cur + delta + count) % count);
        updateSafeBanner();
        rebuildList(false);
    }

    void rebuildList(bool resetScroll) {
        if (!scroll_) return;
        const float savedScroll = scroll_->getScrollFromTop();
        auto* content = scroll_->m_contentLayer;
        content->removeAllChildrenWithCleanup(true);

        const std::string q = toLowerCopy(filterText_);
        struct RowItem {
            bool isHeader;
            int catIdx;
            size_t specIdx;
        };
        std::vector<RowItem> items;
        items.reserve(kSpecCount + 4);

        for (int cat = 0; cat < 4; ++cat) {
            std::vector<size_t> matches;
            for (size_t i = 0; i < kSpecCount; ++i) {
                if (static_cast<int>(kSpecs[i].category) != cat) continue;
                if (!q.empty()) {
                    const auto titleLow = toLowerCopy(kSpecs[i].title);
                    const auto catLow = toLowerCopy(kCategoryTitles[cat]);
                    if (titleLow.find(q) == std::string::npos && catLow.find(q) == std::string::npos) continue;
                }
                matches.push_back(i);
            }
            if (matches.empty()) continue;
            items.push_back({true, cat, 0});
            for (size_t idx : matches) items.push_back({false, cat, idx});
        }

        constexpr float headerH = 22.f;
        constexpr float rowH = 26.f;
        float totalH = 0.f;
        for (const auto& it : items) totalH += it.isHeader ? headerH : rowH;
        const float listW = scroll_->getContentWidth();
        const float contentH = std::max(scroll_->getContentHeight(), totalH);
        content->setContentSize({listW, contentH});

        float cursorY = contentH;
        size_t stripeIdx = 0;
        for (const auto& it : items) {
            const float h = it.isHeader ? headerH : rowH;
            const float centerY = cursorY - h * 0.5f;
            cursorY -= h;

            if (it.isHeader) {
                auto* bg = CCLayerColor::create({0, 0, 0, 95}, listW, h);
                bg->ignoreAnchorPointForPosition(false);
                bg->setAnchorPoint({0.5f, 0.5f});
                bg->setPosition({listW * 0.5f, centerY});
                content->addChild(bg);

                auto* hdr = CCLabelBMFont::create(kCategoryTitles[it.catIdx], "goldFont.fnt");
                hdr->setScale(0.46f);
                hdr->setAnchorPoint({0.f, 0.5f});
                hdr->setPosition({8.f, centerY});
                content->addChild(hdr);
                stripeIdx = 0;
                continue;
            }

            const size_t idx = it.specIdx;
            const auto& spec = kSpecs[idx];
            const auto mode = working_[idx];

            auto* stripe = CCLayerColor::create(
                ccColor4B{0, 0, 0, static_cast<GLubyte>(stripeIdx % 2 == 0 ? 55 : 20)},
                listW, h);
            stripe->ignoreAnchorPointForPosition(false);
            stripe->setAnchorPoint({0.5f, 0.5f});
            stripe->setPosition({listW * 0.5f, centerY});
            content->addChild(stripe);
            ++stripeIdx;

            if (spec.spriteFrame && spec.spriteFrame[0]) {
                if (auto* icon = CCSprite::createWithSpriteFrameName(spec.spriteFrame)) {
                    const float maxDim = std::max(icon->getContentWidth(), icon->getContentHeight());
                    if (maxDim > 0.f) icon->setScale(18.f / maxDim);
                    icon->setPosition({18.f, centerY});
                    content->addChild(icon);
                }
            }

            auto* title = CCLabelBMFont::create(spec.title, "bigFont.fnt");
            title->limitLabelWidth(175.f, 0.34f, 0.14f);
            title->setAnchorPoint({0.f, 0.5f});
            title->setPosition({34.f, centerY});
            content->addChild(title);

            if (spec.safeMode) {
                auto* tag = CCLabelBMFont::create("SAFE", "bigFont.fnt");
                tag->setScale(0.20f);
                tag->setColor(mode != TriggerOverrideMode::Normal ? ccColor3B{255, 195, 85} : ccColor3B{145, 145, 165});
                tag->setOpacity(mode != TriggerOverrideMode::Normal ? 245 : 135);
                tag->setAnchorPoint({1.f, 0.5f});
                tag->setPosition({listW - 118.f, centerY});
                content->addChild(tag);
            }

            const float centerX = listW - 58.f;
            auto* lSpr = CCSprite::createWithSpriteFrameName("navArrowBtn_001.png");
            lSpr->setFlipX(true);
            auto* lBtn = Button::createWithNode(lSpr, [this, idx](auto*) { cycleMode(idx, -1); });
            lBtn->setScale(0.24f);
            lBtn->setPosition({centerX - 42.f, centerY});
            content->addChild(lBtn);

            auto* val = CCLabelBMFont::create(modeLabel(mode), "bigFont.fnt");
            val->setScale(0.32f);
            val->setColor(modeColor(mode));
            val->setPosition({centerX, centerY});
            content->addChild(val);

            auto* rSpr = CCSprite::createWithSpriteFrameName("navArrowBtn_001.png");
            auto* rBtn = Button::createWithNode(rSpr, [this, idx](auto*) { cycleMode(idx, 1); });
            rBtn->setScale(0.24f);
            rBtn->setPosition({centerX + 42.f, centerY});
            content->addChild(rBtn);
        }

        if (items.empty()) {
            auto* empty = CCLabelBMFont::create("No matching triggers", "bigFont.fnt");
            empty->setScale(0.34f);
            empty->setOpacity(160);
            empty->setPosition({listW * 0.5f, contentH * 0.5f});
            content->addChild(empty);
        }

        if (resetScroll) scroll_->scrollToTop();
        else scroll_->scrollToFromTop(savedScroll);
    }

    bool init() override {
        if (!GeodePopup::init(424.f, 290.f)) return false;
        setTitle("Trigger & Effect Overrides", "goldFont.fnt", 0.62f, 15.f);

        loadFromDisk();
        working_ = gModes;

        auto* search = TextInput::create(224.f, "Search triggers & shaders...", "bigFont.fnt");
        search->setScale(0.76f);
        search->setCommonFilter(CommonFilter::Any);
        search->setCallback([this](const std::string& text) {
            filterText_ = text;
            rebuildList(true);
        });
        m_mainLayer->addChildAtPosition(search, Anchor::BottomLeft, {102.f, 240.f});

        auto* clearBtn = Button::createWithNode(createGeodeButton("Clear", false, GeodeButtonSprite::Default),
            [this, search](auto*) {
                filterText_.clear();
                search->setString("");
                rebuildList(true);
            });
        clearBtn->setScale(0.42f);
        m_mainLayer->addChildAtPosition(clearBtn, Anchor::BottomLeft, {218.f, 240.f});

        safeBanner_ = CCLabelBMFont::create("", "bigFont.fnt");
        safeBanner_->setScale(0.32f);
        safeBanner_->setAnchorPoint({1.f, 0.5f});
        m_mainLayer->addChildAtPosition(safeBanner_, Anchor::BottomLeft, {398.f, 240.f});

        constexpr float listW = 382.f;
        constexpr float listCenterX = 207.f;
        constexpr CCSize listSize{listW, 182.f};
        constexpr CCPoint listCenter{listCenterX, 134.f};
        auto* listBg = CCLayerColor::create({0, 0, 0, 75}, listSize.width, listSize.height);
        listBg->ignoreAnchorPointForPosition(false);
        listBg->setAnchorPoint({0.5f, 0.5f});
        listBg->setPosition(listCenter);
        m_mainLayer->addChild(listBg);

        scroll_ = ScrollLayer::create(listSize);
        scroll_->setPosition(listCenter);
        m_mainLayer->addChild(scroll_, 2);

        auto* border = createGeodeListBorders(listSize);
        border->setPosition(listCenter);
        m_mainLayer->addChild(border, 5);

        if (auto* bar = Scrollbar::create(scroll_, Scrollbar::Style::Geode)) {
            bar->setPosition({listCenterX + listSize.width * 0.5f + 10.f, listCenter.y});
            m_mainLayer->addChild(bar, 5);
        }

        auto* resetBtn = Button::createWithNode(createGeodeButton("Reset All", false, GeodeButtonSprite::Default),
            [this](auto*) {
                working_.fill(TriggerOverrideMode::Normal);
                updateSafeBanner();
                rebuildList(false);
            });
        resetBtn->setScale(0.50f);
        m_mainLayer->addChildAtPosition(resetBtn, Anchor::Bottom, {-68.f, 22.f});

        auto* saveBtn = Button::createWithNode(createGeodeButton("Save", false, GeodeButtonSprite::Default),
            [this](auto*) {
                gModes = working_;
                saveToDisk();
                syncHooks();
                refreshSettingNodes();
                onClose(nullptr);
            });
        saveBtn->setScale(0.50f);
        m_mainLayer->addChildAtPosition(saveBtn, Anchor::Bottom, {68.f, 22.f});

        updateSafeBanner();
        rebuildList(true);
        return true;
    }

public:
    static void open() {
        auto* popup = new TriggerOverridesPopup;
        if (!popup->init()) return delete popup;
        popup->autorelease();
        popup->show();
    }
};

class TriggerOverridesSetting final : public SettingV3 {
public:
    static Result<std::shared_ptr<SettingV3>> parse(std::string key, std::string modID, const matjson::Value& json) {
        auto setting = std::make_shared<TriggerOverridesSetting>();
        auto root = checkJson(json, "TriggerOverridesSetting");
        setting->parseBaseProperties(std::move(key), std::move(modID), root);
        root.checkUnknownKeys();
        return root.ok(std::static_pointer_cast<SettingV3>(setting));
    }

    bool load(const matjson::Value&) override { return true; }
    bool save(matjson::Value&) const override { return true; }
    bool isDefaultValue() const override { return gdopti::activeTriggerOverrideCount() == 0; }
    void reset() override {
        gModes.fill(TriggerOverrideMode::Normal);
        saveToDisk();
        syncHooks();
        refreshSettingNodes();
    }
    SettingNodeV3* createNode(float width) override;
};

class TriggerOverridesSettingNode final : public SettingNodeV3 {
    Button* openBtn_ = nullptr;
    size_t lastCount_ = static_cast<size_t>(-1);

    void rebuildButton() {
        const size_t count = gdopti::activeTriggerOverrideCount();
        if (openBtn_ && count == lastCount_) return;
        lastCount_ = count;
        if (openBtn_) {
            openBtn_->removeFromParent();
            openBtn_ = nullptr;
        }
        const std::string label = count == 0 ? "Open" : fmt::format("Open ({})", count);
        auto* spr = createGeodeButton(label, false, GeodeButtonSprite::Default);
        openBtn_ = Button::createWithNode(spr, [](auto*) {
            TriggerOverridesPopup::open();
        });
        openBtn_->setScale(0.54f);
        openBtn_->setAnchorPoint({1.f, 0.5f});
        getButtonMenu()->addChildAtPosition(openBtn_, Anchor::Right, {-6.f, 0.f});
    }

    bool init(std::shared_ptr<TriggerOverridesSetting> setting, float width) {
        if (!SettingNodeV3::init(std::move(setting), width)) return false;
        gSettingNodes.push_back(this);
        rebuildButton();
        updateState(nullptr);
        return true;
    }

    ~TriggerOverridesSettingNode() override {
        std::erase(gSettingNodes, this);
    }

    void updateState(CCNode* invoker) override {
        SettingNodeV3::updateState(invoker);
        rebuildButton();
        const bool enabled = getSetting()->shouldEnable();
        if (openBtn_) {
            openBtn_->setEnabled(enabled);
            openBtn_->setOpacity(enabled ? 255 : 125);
        }
    }

    void onCommit() override {}
    void onResetToDefault() override {
        getSetting()->reset();
    }

public:
    void syncFromState() {
        updateState(nullptr);
    }

    bool hasUncommittedChanges() const override { return false; }
    bool hasNonDefaultValue() const override { return gdopti::activeTriggerOverrideCount() > 0; }

    static TriggerOverridesSettingNode* create(std::shared_ptr<TriggerOverridesSetting> setting, float width) {
        auto* node = new TriggerOverridesSettingNode;
        if (!node->init(std::move(setting), width)) return delete node, nullptr;
        node->autorelease();
        return node;
    }
};

void refreshSettingNodes() {
    for (auto* node : gSettingNodes) {
        if (node) node->syncFromState();
    }
}

SettingNodeV3* TriggerOverridesSetting::createNode(float width) {
    return TriggerOverridesSettingNode::create(
        std::static_pointer_cast<TriggerOverridesSetting>(shared_from_this()), width);
}

void registerOverrideHook(auto& self, size_t idx) {
    for (auto& [name, hook] : self.m_hooks) {
        hook->setAutoEnable(false);
        gHooks[idx] = hook.get();
    }
}

}

class $modify(FeatherTriggerOverrides, EffectGameObject) {
    static void onModify(auto& self) { registerOverrideHook(self, 0); }

    void triggerObject(GJBaseGameLayer* layer, int uniqueID, std::vector<int> const* remapKeys) {
        if (!layer || !typeinfo_cast<PlayLayer*>(layer) || !featherEnabled()) {
            return EffectGameObject::triggerObject(layer, uniqueID, remapKeys);
        }
        const auto mode = resolveModeForObject(this->m_objectID);
        if (mode == TriggerOverrideMode::Off) return;
        if (mode == TriggerOverrideMode::Instant) {
            const float savedDur = this->m_duration;
            const float savedFadeIn = this->m_fadeInDuration;
            this->m_duration = 0.0f;
            if (this->m_objectID == 1006) this->m_fadeInDuration = 0.0f;
            EffectGameObject::triggerObject(layer, uniqueID, remapKeys);
            this->m_duration = savedDur;
            this->m_fadeInDuration = savedFadeIn;
            return;
        }
        EffectGameObject::triggerObject(layer, uniqueID, remapKeys);
    }
};

class $modify(FeatherSafeModeAttempt, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        gAttemptTainted = featherEnabled() && hasGameplayOverride();
        syncHooks();
        return PlayLayer::init(level, dontCreateObjects);
    }

    void resetLevel() {
        gAttemptTainted = featherEnabled() && hasGameplayOverride();
        syncHooks();
        PlayLayer::resetLevel();
    }

    void onExit() {
        gAttemptTainted = false;
        syncHooks();
        PlayLayer::onExit();
    }
};

class $modify(FeatherSafeModeComplete, PlayLayer) {
    static void onModify(auto& self) { registerOverrideHook(self, 1); }

    void levelComplete() {
        if (!gdopti::isSafeModeActive()) return PlayLayer::levelComplete();
        const bool savedTest = this->m_isTestMode;
        this->m_isTestMode = true;
        PlayLayer::levelComplete();
        this->m_isTestMode = savedTest;
    }
};

class $modify(FeatherSafeModeNewBest, PlayLayer) {
    static void onModify(auto& self) { registerOverrideHook(self, 2); }

    void showNewBest(bool newReward, int orbs, int diamonds, bool demonKey, bool noRetry, bool noTitle) {
        if (gdopti::isSafeModeActive()) return;
        PlayLayer::showNewBest(newReward, orbs, diamonds, demonKey, noRetry, noTitle);
    }
};

class $modify(FeatherSafeModeSavePct, GJGameLevel) {
    static void onModify(auto& self) { registerOverrideHook(self, 3); }

    void savePercentage(int percent, bool isPracticeMode, int clicks, int attempts, bool isChkValid) {
        if (gdopti::isSafeModeActive() && PlayLayer::get()) return;
        GJGameLevel::savePercentage(percent, isPracticeMode, clicks, attempts, isChkValid);
    }
};

bool gdopti::isSafeModeActive() {
    loadFromDisk();
    return featherEnabled() && (hasGameplayOverride() || gAttemptTainted);
}

size_t gdopti::activeTriggerOverrideCount() {
    loadFromDisk();
    size_t count = 0;
    for (auto m : gModes) {
        if (m != TriggerOverrideMode::Normal) ++count;
    }
    return count;
}

$execute {
    auto* mod = Mod::get();
    if (auto r = mod->registerCustomSettingType("trigger-overrides", &TriggerOverridesSetting::parse); !r) {
        log::error("Trigger Overrides setting registration failed: {}", r.unwrapErr());
    }
    loadFromDisk();
    syncHooks();
    listenForSettingChanges<bool>("enabled", [](bool) {
        Loader::get()->queueInMainThread(syncHooks);
    });
}
