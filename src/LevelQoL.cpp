#include "gpu/AppleMetal.hpp"
#include "LevelQoL.hpp"
#include "Benchmark.hpp"
#include "FrameExtrapolation.hpp"
#include "MiniStatsHud.hpp"
#include "TriggerOverrides.hpp"
#ifdef GEODE_IS_WINDOWS
#include "gpu/AutoCalibration.hpp"
#endif
#ifdef FEATHER_MOBILE_REPLAY
#include "ios/IosHardwareProbe.hpp"
#include "ios/IosMetalTrace.hpp"
#endif
#include "gpu/EffectStudio.hpp"
#include "gpu/LivePixelDiff.hpp"
#include "gpu/RendererAccess.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/EditLevelLayer.hpp>
#include <Geode/binding/GJGameLevel.hpp>
#include <Geode/binding/LevelInfoLayer.hpp>
#include <Geode/binding/PauseLayer.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/cocos/platform/CCGL.h>
#include <Geode/modify/EditLevelLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/Style.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;

namespace gdopti {
namespace {

bool gOverridesLoaded = false;
std::unordered_map<std::string, LevelOverride> gOverrides;

struct LastLevelDiag {
    bool valid = false;
    std::string levelName;
    int levelId = 0;
    std::string graphicsName;
    bool isGpu = false;
    size_t promoted = 0;
    size_t classified = 0;
    bool hadOverride = false;
};
LastLevelDiag gLastDiag;

std::filesystem::path overridesPath() {
    return std::filesystem::path(Mod::get()->getSaveDir().native()) / "level-overrides.json";
}

void ensureOverridesLoaded() {
    if (gOverridesLoaded) return;
    gOverridesLoaded = true;
    std::error_code ec;
    const auto path = overridesPath();
    if (!std::filesystem::is_regular_file(path, ec)) return;
    std::ifstream in(path, std::ios::binary);
    if (!in) return;
    auto parsed = matjson::parse(in);
    if (!parsed || !(*parsed).isObject()) return;
    for (const auto& [key, val] : *parsed) {
        if (!val.isObject()) continue;
        LevelOverride ov;
        const auto preset = val["graphics"].asInt().unwrapOr(-1);
        if (preset >= Graphics::kPotato && preset <= Graphics::kCustom) {
            ov.graphicsPreset = static_cast<int>(preset);
            if (ov.graphicsPreset == Graphics::kCustom) {
                if (auto p = val["graphics-profile"].asString()) ov.graphicsProfile = *p;
            }
        }
        if (auto f = val["filter"].asString()) {
            ov.visualFilter = *f;
        }
        if (ov.hasAny()) gOverrides.emplace(key, std::move(ov));
    }
}

void saveOverrides() {
    matjson::Value root = matjson::Value::object();
    for (const auto& [key, ov] : gOverrides) {
        if (!ov.hasAny()) continue;
        matjson::Value entry = matjson::Value::object();
        if (ov.graphicsPreset != -1) {
            entry["graphics"] = ov.graphicsPreset;
            if (ov.graphicsPreset == Graphics::kCustom && !ov.graphicsProfile.empty()) {
                entry["graphics-profile"] = ov.graphicsProfile;
            }
        }
        if (!ov.visualFilter.empty()) entry["filter"] = ov.visualFilter;
        root[key] = std::move(entry);
    }
    const auto path = overridesPath();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (out) out << root.dump(2);
}

std::string presetLabel(int preset) {
    switch (preset) {
        case Graphics::kPotato: return "Potato";
        case Graphics::kPerf:   return "Perf";
        case Graphics::kExact:  return "Exact";
        case Graphics::kCustom: return "Custom";
        default:                return "Global";
    }
}

ccColor3B presetColor(int preset) {
    switch (preset) {
        case Graphics::kPotato: return {255, 205, 110};
        case Graphics::kPerf:   return {135, 230, 255};
        case Graphics::kExact:  return {145, 255, 165};
        case Graphics::kCustom: return {225, 175, 255};
        default:                return {225, 225, 225};
    }
}

CCScale9Sprite* makeRoundedBox(CCSize size, GLubyte opacity = 80) {
    auto* box = CCScale9Sprite::create("square02b_001.png");

    box->setContentSize({size.width * 2.f, size.height * 2.f});
    box->setScale(0.5f);
    box->setColor({0, 0, 0});
    box->setOpacity(opacity);
    return box;
}

CircleButtonSprite* makeFeatherCircleSprite(bool highlighted, CircleBaseSize size) {
    auto* icon = CCSprite::create("feather-btn-icon.png"_spr);
    if (!icon) icon = CCSprite::create("feather-badge.png"_spr);
    if (!icon) return nullptr;
    auto* circle = CircleButtonSprite::create(
        icon,
        highlighted ? CircleBaseColor::Cyan : CircleBaseColor::Green,
        size
    );
    if (circle) {
        circle->setTopRelativeScale(0.94f);
        const auto cs = circle->getContentSize();
        circle->setTopOffset({cs.width * 0.015f, -cs.height * 0.018f});
    }
    return circle;
}

class LevelOverridePopup;
class FeatherPausePopup;
std::vector<LevelOverridePopup*> gOpenLevelOverridePopups;
std::vector<FeatherPausePopup*> gOpenPausePopups;

class LevelOverridePopup final : public Popup {
    struct GraphicsChoice {
        int preset = -1;
        std::string profileName;
    };

    Ref<GJGameLevel> level_;
    std::function<void()> onChanged_;
    LevelOverride ov_{};
    std::vector<GraphicsChoice> graphicsChoices_;
    size_t graphicsIdx_ = 0;
    std::vector<std::string> filterChoices_;
    size_t filterIdx_ = 0;

    CCLabelBMFont* graphicsVal_ = nullptr;
    Button* graphicsCustomBtn_ = nullptr;
    std::string graphicsCustomBtnLabel_;
    CCLabelBMFont* filterVal_ = nullptr;
    Button* filterCustomBtn_ = nullptr;
    std::string filterCustomBtnLabel_;

    static Button* makeGreenInlineButton(const std::string& label, std::function<void(Button*)> cb) {

        auto* spr = ButtonSprite::create(label.c_str(), "bigFont.fnt", "GJ_button_01.png", 0.8f);
        const float maxW = 94.f;
        const float maxH = 22.f;
        float scale = 0.56f;
        if (spr->getContentWidth() > 0.f) scale = std::min(scale, maxW / spr->getContentWidth());
        if (spr->getContentHeight() > 0.f) scale = std::min(scale, maxH / spr->getContentHeight());
        auto* btn = Button::createWithNode(spr, std::move(cb));
        btn->setScale(scale);
        return btn;
    }

    void rebuildChoices(bool preserveCurrent) {
        const int curPreset = preserveCurrent ? ov_.graphicsPreset : -1;
        const std::string curProfile = preserveCurrent ? ov_.graphicsProfile : std::string{};
        const std::string curFilter = preserveCurrent ? ov_.visualFilter : std::string{};

        graphicsChoices_.clear();
        graphicsChoices_.push_back({-1, {}});
        graphicsChoices_.push_back({Graphics::kPotato, {}});
        graphicsChoices_.push_back({Graphics::kPerf, {}});
        graphicsChoices_.push_back({Graphics::kExact, {}});
        auto profileNames = allCustomGraphicsProfileNames();
        if (profileNames.empty()) profileNames.push_back("Custom");
        for (auto& name : profileNames) {
            graphicsChoices_.push_back({Graphics::kCustom, std::move(name)});
        }

        graphicsIdx_ = 0;
        if (curPreset >= Graphics::kPotato && curPreset < Graphics::kCustom) {
            graphicsIdx_ = static_cast<size_t>(curPreset + 1);
        } else if (curPreset == Graphics::kCustom) {
            size_t matched = 0;
            for (size_t i = 4; i < graphicsChoices_.size(); ++i) {
                if (!curProfile.empty() && graphicsChoices_[i].profileName == curProfile) {
                    matched = i;
                    break;
                }
            }

            graphicsIdx_ = matched ? matched : 4;
        }

        filterChoices_.clear();
        filterChoices_.push_back("");
        for (auto& name : gpu::allVisualFilterNames()) filterChoices_.push_back(std::move(name));
        filterIdx_ = 0;
        if (!curFilter.empty()) {
            for (size_t i = 1; i < filterChoices_.size(); ++i) {
                if (filterChoices_[i] == curFilter) {
                    filterIdx_ = i;
                    break;
                }
            }
        }
    }

    void refreshLabels() {
        const auto& gc = graphicsChoices_[graphicsIdx_];
        const bool isCustomGraphics = gc.preset == Graphics::kCustom;
        graphicsVal_->setVisible(!isCustomGraphics);
        if (!isCustomGraphics) {
            graphicsVal_->setString(presetLabel(gc.preset).c_str());
            graphicsVal_->setColor(presetColor(gc.preset));
            graphicsVal_->limitLabelWidth(104.f, 0.44f, 0.28f);
            if (graphicsCustomBtn_) graphicsCustomBtn_->setVisible(false);
        } else {
            if (!graphicsCustomBtn_ || graphicsCustomBtnLabel_ != gc.profileName) {
                if (graphicsCustomBtn_) {
                    graphicsCustomBtn_->removeFromParent();
                    graphicsCustomBtn_ = nullptr;
                }
                graphicsCustomBtnLabel_ = gc.profileName;
                WeakRef<LevelOverridePopup> self = this;
                graphicsCustomBtn_ = makeGreenInlineButton(gc.profileName, [self, prof = gc.profileName](auto*) {
                    openCustomGraphicsPopup(prof, [self](const std::string& savedName) {
                        if (auto popup = self.lock()) {
                            popup->ov_.graphicsPreset = Graphics::kCustom;
                            popup->ov_.graphicsProfile = savedName;
                            popup->rebuildChoices(true);
                            popup->refreshLabels();
                            popup->commit();
                        }
                    });
                });
                graphicsCustomBtn_->setID("nebula17329.feather/custom-graphics-btn");
                m_mainLayer->addChildAtPosition(graphicsCustomBtn_, Anchor::Center, {80.f, 33.f});
            }
            if (graphicsCustomBtn_) graphicsCustomBtn_->setVisible(true);
        }

        const std::string& f = filterChoices_[filterIdx_];
        const bool isCustomFilter = !f.empty() && !gpu::isBuiltInFilter(f);
        filterVal_->setVisible(!isCustomFilter);
        if (!isCustomFilter) {
            filterVal_->setString(f.empty() ? "Global" : f.c_str());
            filterVal_->setColor(f.empty() ? ccc3(225, 225, 225) : ccc3(135, 230, 255));
            filterVal_->limitLabelWidth(104.f, 0.44f, 0.28f);
            if (filterCustomBtn_) filterCustomBtn_->setVisible(false);
        } else {
            if (!filterCustomBtn_ || filterCustomBtnLabel_ != f) {
                if (filterCustomBtn_) {
                    filterCustomBtn_->removeFromParent();
                    filterCustomBtn_ = nullptr;
                }
                filterCustomBtnLabel_ = f;
                filterCustomBtn_ = makeGreenInlineButton(f, [f](auto*) {
                    gpu::openEffectStudio(f);
                });
                filterCustomBtn_->setID("nebula17329.feather/custom-filter-btn");
                m_mainLayer->addChildAtPosition(filterCustomBtn_, Anchor::Center, {80.f, -9.f});
            }
            if (filterCustomBtn_) filterCustomBtn_->setVisible(true);
        }
    }

    void commit() {
        const auto& gc = graphicsChoices_[graphicsIdx_];
        ov_.graphicsPreset = gc.preset;
        ov_.graphicsProfile = gc.preset == Graphics::kCustom ? gc.profileName : std::string{};
        ov_.visualFilter = filterChoices_[filterIdx_];
        setLevelOverride(level_, ov_);
        gpu::notifyVisualFilterConfigChanged();
        if (onChanged_) onChanged_();
    }

    ~LevelOverridePopup() override {
        std::erase(gOpenLevelOverridePopups, this);
    }

    bool init(GJGameLevel* level, std::function<void()> onChanged, bool showAllSettings, bool selectCustomPreview) {
        if (!level || !Popup::init(356.f, 188.f)) return false;
        gOpenLevelOverridePopups.push_back(this);
        level_ = level;
        onChanged_ = std::move(onChanged);
        ov_ = getLevelOverride(level);
        rebuildChoices(true);
        if (selectCustomPreview && graphicsChoices_.size() > 4) {
            graphicsIdx_ = 4;
        }

        setTitle("Feather Level Override", "goldFont.fnt", 0.72f, 18.f);

        auto addRow = [&](float y, const char* title, CCLabelBMFont*& valueOut,
                          std::function<void(int)> onStep) {
            auto* rowBg = makeRoundedBox({318.f, 34.f}, 75);
            m_mainLayer->addChildAtPosition(rowBg, Anchor::Center, {0.f, y});

            auto* lbl = CCLabelBMFont::create(title, "bigFont.fnt");
            lbl->setScale(0.38f);
            lbl->setAnchorPoint({0.f, 0.5f});
            m_mainLayer->addChildAtPosition(lbl, Anchor::Center, {-146.f, y});

            auto* leftSpr = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
            leftSpr->setScale(0.56f);
            auto* leftBtn = Button::createWithNode(leftSpr, [onStep](auto*) { onStep(-1); });
            m_mainLayer->addChildAtPosition(leftBtn, Anchor::Center, {18.f, y});

            valueOut = CCLabelBMFont::create("", "bigFont.fnt");
            valueOut->setScale(0.44f);
            m_mainLayer->addChildAtPosition(valueOut, Anchor::Center, {80.f, y});

            auto* rightSpr = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
            rightSpr->setFlipX(true);
            rightSpr->setScale(0.56f);
            auto* rightBtn = Button::createWithNode(rightSpr, [onStep](auto*) { onStep(1); });
            m_mainLayer->addChildAtPosition(rightBtn, Anchor::Center, {142.f, y});
        };

        addRow(33.f, "Graphics Quality", graphicsVal_, [this](int dir) {
            const int n = static_cast<int>(graphicsChoices_.size());
            graphicsIdx_ = static_cast<size_t>((static_cast<int>(graphicsIdx_) + dir + n) % n);
            refreshLabels();
            commit();
        });

        addRow(-9.f, "Visual Filter", filterVal_, [this](int dir) {
            const int n = static_cast<int>(filterChoices_.size());
            filterIdx_ = static_cast<size_t>((static_cast<int>(filterIdx_) + dir + n) % n);
            refreshLabels();
            commit();
        });

        auto* note = CCLabelBMFont::create("Graphics applies on level entry. Click a custom profile to edit.", "chatFont.fnt");
        note->limitLabelWidth(318.f, 0.58f, 0.34f);
        note->setColor({235, 220, 200});
        m_mainLayer->addChildAtPosition(note, Anchor::Bottom, {0.f, 52.f});

        const float sideX = showAllSettings ? 104.f : 54.f;
        const float sideScale = showAllSettings ? 0.62f : 0.65f;
        auto* resetSpr = ButtonSprite::create("Reset", 66, true, "goldFont.fnt", "GJ_button_06.png", 28.f, sideScale);
        auto* resetBtn = Button::createWithNode(resetSpr, [this](auto*) {
            ov_ = {};
            graphicsIdx_ = 0;
            filterIdx_ = 0;
            refreshLabels();
            commit();
        });
        m_mainLayer->addChildAtPosition(resetBtn, Anchor::Bottom, {-sideX, 24.f});

        if (showAllSettings) {
            auto* settingsSpr = ButtonSprite::create("All Settings", 92, true, "goldFont.fnt", "GJ_button_04.png", 28.f, 0.58f);
            auto* settingsBtn = Button::createWithNode(settingsSpr, [](auto*) {
                openSettingsPopup(Mod::get(), false);
            });
            m_mainLayer->addChildAtPosition(settingsBtn, Anchor::Bottom, {0.f, 24.f});
        }

        auto* doneSpr = ButtonSprite::create("Done", 66, true, "goldFont.fnt", "GJ_button_01.png", 28.f, sideScale);
        auto* doneBtn = Button::createWithNode(doneSpr, [this](auto*) { onClose(nullptr); });
        m_mainLayer->addChildAtPosition(doneBtn, Anchor::Bottom, {sideX, 24.f});

        refreshLabels();
        return true;
    }

public:
    void reloadDynamicChoices() {
        rebuildChoices(true);
        refreshLabels();
    }

    static void open(GJGameLevel* level, std::function<void()> onChanged = {},
                     bool showAllSettings = true, bool selectCustomPreview = false) {
        auto* popup = new LevelOverridePopup;
        if (!popup->init(level, std::move(onChanged), showAllSettings, selectCustomPreview)) return delete popup;
        popup->autorelease();
        popup->show();
    }
};

class FeatherPausePopup final : public Popup {
    CCLabelBMFont* modeLine_ = nullptr;
    CCLabelBMFont* extrapLine_ = nullptr;
    CCLabelBMFont* filterVal_ = nullptr;
    CCLabelBMFont* filterScopeLbl_ = nullptr;
    CCSprite* gameplayCheck_ = nullptr;
    CCSprite* extrapCheck_ = nullptr;
    CCSprite* hudCheck_ = nullptr;
#ifdef GEODE_IS_WINDOWS
    CCSprite* overdrawCheck_ = nullptr;
#endif
    std::vector<std::string> filterList_;

    void refresh() {
        auto* mod = Mod::get();
        auto* pl = PlayLayer::get();
        const auto* renderer = gpu::activeRenderer();
        const Graphics g = pl ? levelGraphics(*pl) : graphicsSettings();
        const bool hasOv = pl && hasActiveLevelOverride(pl->m_level);

        std::string modeText;
        if (renderer && pl && renderer->ownsLayer(pl)) {
            const auto objs = renderer->promotedCount();
            const auto cls = renderer->classifiedCount();
            const double pct = cls ? 100.0 * static_cast<double>(objs) / static_cast<double>(cls) : 0.0;
            const auto count = objs >= 1000 ? fmt::format("{:.1f}k", objs / 1000.0) : fmt::format("{}", objs);
            modeText = fmt::format("GPU ({})  |  {:.1f}% ({}){}", g.name(), pct, count,
                                   hasOv ? "  [Level]" : "");
        } else {
            modeText = fmt::format("CPU ({}){}", g.name(), hasOv ? "  [Level]" : "");
        }
        modeLine_->setString(modeText.c_str());
        modeLine_->limitLabelWidth(332.f, 0.36f, 0.24f);

        const auto st = extrap::currentStatus();
        switch (st) {
            case extrap::ExtrapStatus::Active: {
                const bool gpuReady = !renderer || !renderer->isActive() || renderer->isFeatherExtrapCompiled();
                extrapLine_->setString(gpuReady
                    ? "Frame Extrapolation: Active"
                    : "Frame Extrapolation: Active (re-enter for GPU objects)");
                extrapLine_->setColor({145, 255, 165});
                break;
            }
            case extrap::ExtrapStatus::YieldedMhPro:
                extrapLine_->setString("Frame Extrapolation: Yielded to MegaHack Pro");
                extrapLine_->setColor({255, 205, 95});
                break;
            case extrap::ExtrapStatus::YieldedMhClassic:
                extrapLine_->setString("Frame Extrapolation: Yielded to MegaHack Classic");
                extrapLine_->setColor({255, 220, 125});
                break;
            case extrap::ExtrapStatus::YieldedExternal:
                extrapLine_->setString("Frame Extrapolation: Yielded to external mod");
                extrapLine_->setColor({255, 220, 125});
                break;
            default:
                extrapLine_->setString("Frame Extrapolation: Off");
                extrapLine_->setColor({220, 210, 200});
                break;
        }
        extrapLine_->limitLabelWidth(332.f, 0.62f, 0.34f);

        const LevelOverride ov = pl ? getLevelOverride(pl->m_level) : LevelOverride{};
        const bool levelFilterActive = !ov.visualFilter.empty();
        const std::string activeFilter = pl ? effectiveVisualFilter(pl->m_level) : gpu::activeVisualFilterSetting();
        filterScopeLbl_->setString(levelFilterActive ? "Filter (Level)" : "Visual Filter");
        filterVal_->setString(activeFilter.c_str());
        filterVal_->setColor(activeFilter == "Off" ? ccc3(225, 225, 225) : ccc3(135, 230, 255));
        filterVal_->limitLabelWidth(118.f, 0.42f, 0.26f);

        auto setCheck = [](CCSprite* spr, bool on) {
            if (!spr) return;
            spr->setDisplayFrame(CCSpriteFrameCache::get()->spriteFrameByName(
                on ? "GJ_checkOn_001.png" : "GJ_checkOff_001.png"));
        };
        setCheck(gameplayCheck_, mod->getSettingValue<bool>("visual-filter-gameplay-only"));
        setCheck(extrapCheck_, mod->getSettingValue<bool>("frame-extrapolation"));
        setCheck(hudCheck_, mod->getSettingValue<bool>("mini-stats-hud"));
#ifdef GEODE_IS_WINDOWS
        setCheck(overdrawCheck_, mod->getSettingValue<bool>("overdraw-heatmap"));
#endif
    }

    ~FeatherPausePopup() override {
        std::erase(gOpenPausePopups, this);
    }

    bool init() override {
        const bool debugOn = Mod::get()->getSettingValue<bool>("debug-options");
        const float height = debugOn ? 248.f : 212.f;
        if (!Popup::init(378.f, height)) return false;
        gOpenPausePopups.push_back(this);
        setTitle("Feather", "goldFont.fnt", 0.78f, 18.f);

        filterList_ = gpu::allVisualFilterNames();

        const float statusY = height * 0.5f - 58.f;
        auto* statusBg = makeRoundedBox({342.f, 40.f}, 85);
        m_mainLayer->addChildAtPosition(statusBg, Anchor::Center, {0.f, statusY});

        modeLine_ = CCLabelBMFont::create("", "bigFont.fnt");
        modeLine_->setScale(0.36f);
        modeLine_->setColor({255, 255, 255});
        m_mainLayer->addChildAtPosition(modeLine_, Anchor::Center, {0.f, statusY + 9.f});

        extrapLine_ = CCLabelBMFont::create("", "chatFont.fnt");
        extrapLine_->setScale(0.62f);
        m_mainLayer->addChildAtPosition(extrapLine_, Anchor::Center, {0.f, statusY - 9.f});

        const float filterY = statusY - 42.f;
        auto* filterBg = makeRoundedBox({342.f, 32.f}, 75);
        m_mainLayer->addChildAtPosition(filterBg, Anchor::Center, {0.f, filterY});

        filterScopeLbl_ = CCLabelBMFont::create("Visual Filter", "bigFont.fnt");
        filterScopeLbl_->setScale(0.36f);
        filterScopeLbl_->setAnchorPoint({0.f, 0.5f});
        m_mainLayer->addChildAtPosition(filterScopeLbl_, Anchor::Center, {-160.f, filterY});

        auto stepFilter = [this](int dir) {
            if (filterList_.empty()) return;
            auto* pl = PlayLayer::get();
            LevelOverride ov = pl ? getLevelOverride(pl->m_level) : LevelOverride{};
            const std::string cur = !ov.visualFilter.empty() ? ov.visualFilter : gpu::activeVisualFilterSetting();
            int idx = 0;
            for (size_t i = 0; i < filterList_.size(); ++i) {
                if (filterList_[i] == cur) { idx = static_cast<int>(i); break; }
            }
            const int n = static_cast<int>(filterList_.size());
            const std::string& next = filterList_[static_cast<size_t>((idx + dir + n) % n)];
            if (!ov.visualFilter.empty() && pl) {
                ov.visualFilter = next;
                setLevelOverride(pl->m_level, ov);
                gpu::notifyVisualFilterConfigChanged();
            } else {
                gpu::setActiveVisualFilterSetting(next);
            }
            refresh();
        };

        auto* lSpr = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
        lSpr->setScale(0.52f);
        m_mainLayer->addChildAtPosition(
            Button::createWithNode(lSpr, [stepFilter](auto*) { stepFilter(-1); }),
            Anchor::Center, {18.f, filterY});

        filterVal_ = CCLabelBMFont::create("", "bigFont.fnt");
        filterVal_->setScale(0.42f);
        m_mainLayer->addChildAtPosition(filterVal_, Anchor::Center, {84.f, filterY});

        auto* rSpr = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
        rSpr->setFlipX(true);
        rSpr->setScale(0.52f);
        m_mainLayer->addChildAtPosition(
            Button::createWithNode(rSpr, [stepFilter](auto*) { stepFilter(1); }),
            Anchor::Center, {150.f, filterY});

        const float togglesH = debugOn ? 68.f : 36.f;
        const float togglesCenterY = filterY - 22.f - togglesH * 0.5f;
        auto* togglesBg = makeRoundedBox({342.f, togglesH}, 65);
        m_mainLayer->addChildAtPosition(togglesBg, Anchor::Center, {0.f, togglesCenterY});

        auto addToggle = [&](float x, float y, const char* title, const char* settingKey, CCSprite*& checkOut) {
            checkOut = CCSprite::createWithSpriteFrameName("GJ_checkOff_001.png");
            checkOut->setScale(0.62f);
            auto* btn = Button::createWithNode(checkOut, [this, settingKey](auto*) {
                auto* mod = Mod::get();
                mod->setSettingValue<bool>(settingKey, !mod->getSettingValue<bool>(settingKey));
                refresh();
            });
            m_mainLayer->addChildAtPosition(btn, Anchor::Center, {x, y});

            auto* lbl = CCLabelBMFont::create(title, "bigFont.fnt");
            lbl->limitLabelWidth(126.f, 0.34f, 0.22f);
            lbl->setAnchorPoint({0.f, 0.5f});
            m_mainLayer->addChildAtPosition(lbl, Anchor::Center, {x + 18.f, y});
        };

        const float toggleY1 = debugOn ? togglesCenterY + 16.f : togglesCenterY;
        addToggle(-150.f, toggleY1, "Gameplay Only", "visual-filter-gameplay-only", gameplayCheck_);
        addToggle(16.f, toggleY1, "Frame Extrapolation", "frame-extrapolation", extrapCheck_);

        if (debugOn) {
            const float toggleY2 = togglesCenterY - 16.f;
            addToggle(-150.f, toggleY2, "Mini Stats HUD", "mini-stats-hud", hudCheck_);
#ifdef GEODE_IS_WINDOWS
            addToggle(16.f, toggleY2, "Overdraw Map", "overdraw-heatmap", overdrawCheck_);
#endif
        }

        auto* lvlSpr = ButtonSprite::create("Level Override", 104, true, "goldFont.fnt", "GJ_button_04.png", 28.f, 0.58f);
        auto* lvlBtn = Button::createWithNode(lvlSpr, [this](auto*) {
            if (auto* pl = PlayLayer::get(); pl && pl->m_level) {
                Ref<FeatherPausePopup> self = this;
                LevelOverridePopup::open(pl->m_level, [self] {
                    if (self) self->refresh();
                }, false);
            }
        });
        m_mainLayer->addChildAtPosition(lvlBtn, Anchor::Bottom, {-104.f, 24.f});

        auto* settingsSpr = ButtonSprite::create("All Settings", 92, true, "goldFont.fnt", "GJ_button_04.png", 28.f, 0.58f);
        auto* settingsBtn = Button::createWithNode(settingsSpr, [](auto*) {
            openSettingsPopup(Mod::get(), false);
        });
        m_mainLayer->addChildAtPosition(settingsBtn, Anchor::Bottom, {14.f, 24.f});

        auto* closeSpr = ButtonSprite::create("OK", 62, true, "goldFont.fnt", "GJ_button_01.png", 28.f, 0.65f);
        auto* closeBtn = Button::createWithNode(closeSpr, [this](auto*) { onClose(nullptr); });
        m_mainLayer->addChildAtPosition(closeBtn, Anchor::Bottom, {118.f, 24.f});

        refresh();
        return true;
    }

public:
    void reloadDynamicFilters() {
        filterList_ = gpu::allVisualFilterNames();
        refresh();
    }

    static void open() {
        auto* popup = new FeatherPausePopup;
        if (!popup->init()) return delete popup;
        popup->autorelease();
        popup->show();
    }
};

class CopyDiagnosticsSetting final : public SettingV3 {
public:
    static Result<std::shared_ptr<SettingV3>> parse(std::string key, std::string modID, const matjson::Value& json) {
        auto setting = std::make_shared<CopyDiagnosticsSetting>();
        auto root = checkJson(json, "CopyDiagnosticsSetting");
        setting->parseBaseProperties(std::move(key), std::move(modID), root);
        root.checkUnknownKeys();
        return root.ok(std::static_pointer_cast<SettingV3>(setting));
    }

    bool load(const matjson::Value&) override { return true; }
    bool save(matjson::Value&) const override { return true; }
    bool isDefaultValue() const override { return true; }
    void reset() override {}
    SettingNodeV3* createNode(float width) override;
};

class CopyDiagnosticsSettingNode final : public SettingNodeV3 {
    Button* copyBtn_ = nullptr;

    void setButtonLabel(const char* text) {
        if (copyBtn_) {
            copyBtn_->removeFromParent();
            copyBtn_ = nullptr;
        }
        auto* spr = createGeodeButton(text, false, GeodeButtonSprite::Default);
        copyBtn_ = Button::createWithNode(spr, [this](auto*) {
            const std::string report = buildDiagnosticsSummary();
            clipboard::write(report);
            Notification::create("Copied Feather diagnostics to clipboard", NotificationIcon::Success, 2.0f)->show();
            setButtonLabel("Copied!");
        });
        copyBtn_->setScale(0.54f);
        copyBtn_->setAnchorPoint({1.f, 0.5f});
        getButtonMenu()->addChildAtPosition(copyBtn_, Anchor::Right, {-6.f, 0.f});
    }

    bool init(std::shared_ptr<CopyDiagnosticsSetting> setting, float width) {
        if (!SettingNodeV3::init(std::move(setting), width)) return false;
        setButtonLabel("Copy");
        updateState(nullptr);
        return true;
    }

    void updateState(CCNode* invoker) override {
        SettingNodeV3::updateState(invoker);
    }

    void onCommit() override {}
    void onResetToDefault() override {}
    bool hasUncommittedChanges() const override { return false; }
    bool hasNonDefaultValue() const override { return false; }

public:
    static CopyDiagnosticsSettingNode* create(std::shared_ptr<CopyDiagnosticsSetting> setting, float width) {
        auto* ret = new CopyDiagnosticsSettingNode;
        if (ret->init(std::move(setting), width)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

SettingNodeV3* CopyDiagnosticsSetting::createNode(float width) {
    return CopyDiagnosticsSettingNode::create(
        std::static_pointer_cast<CopyDiagnosticsSetting>(shared_from_this()), width);
}

}

std::string levelOverrideKey(const GJGameLevel* level) {
    if (!level) return {};
    const int id = const_cast<GJGameLevel*>(level)->m_levelID.value();
    if (id > 0) return fmt::format("id:{}", id);
    return fmt::format("local:{}", std::string_view(level->m_levelName));
}

LevelOverride getLevelOverride(const GJGameLevel* level) {
    ensureOverridesLoaded();
    const auto key = levelOverrideKey(level);
    if (key.empty()) return {};
    const auto it = gOverrides.find(key);
    return it != gOverrides.end() ? it->second : LevelOverride{};
}

void setLevelOverride(const GJGameLevel* level, const LevelOverride& ov) {
    ensureOverridesLoaded();
    const auto key = levelOverrideKey(level);
    if (key.empty()) return;
    if (!ov.hasAny()) {
        gOverrides.erase(key);
    } else {
        gOverrides[key] = ov;
    }
    saveOverrides();
}

void clearLevelOverride(const GJGameLevel* level) {
    setLevelOverride(level, {});
}

void openLevelOverridePopup(GJGameLevel* level, bool selectCustomPreview) {
    LevelOverridePopup::open(level, {}, true, selectCustomPreview);
}

void refreshOpenQoLPopups() {
    for (auto* p : gOpenLevelOverridePopups) {
        if (p) p->reloadDynamicChoices();
    }
    for (auto* p : gOpenPausePopups) {
        if (p) p->reloadDynamicFilters();
    }
}

std::optional<Graphics> resolveLevelGraphicsOverride(const GJGameLevel* level) {
    if (!level || ::benchmark::fullRun() || Mod::get()->getLaunchFlag("frame-only")) return std::nullopt;
    const auto ov = getLevelOverride(level);
    if (ov.graphicsPreset < Graphics::kPotato || ov.graphicsPreset > Graphics::kCustom) return std::nullopt;
    if (ov.graphicsPreset == Graphics::kCustom) {
        return Graphics::fromCustom(customGraphicsForProfile(ov.graphicsProfile));
    }
    return Graphics::fromPreset(ov.graphicsPreset);
}

std::string effectiveVisualFilter(const GJGameLevel* level) {
    if (level && !::benchmark::fullRun() && !Mod::get()->getLaunchFlag("frame-only")) {
        const auto ov = getLevelOverride(level);
        if (!ov.visualFilter.empty()) return ov.visualFilter;
    }
    return gpu::activeVisualFilterSetting();
}

bool hasActiveLevelOverride(const GJGameLevel* level) {
    if (!level) return false;
    return getLevelOverride(level).hasAny();
}

void recordLevelDiagnostics(const PlayLayer& layer, const Graphics& graphics) {
    gLastDiag = {};
    gLastDiag.valid = true;
    if (layer.m_level) {
        gLastDiag.levelName = layer.m_level->m_levelName;
        gLastDiag.levelId = const_cast<GJGameLevel*>(layer.m_level)->m_levelID.value();
        gLastDiag.hadOverride = hasActiveLevelOverride(layer.m_level);
    }
    gLastDiag.graphicsName = std::string(graphics.name());
    if (const auto* r = gpu::activeRenderer(); r && r->ownsLayer(&layer)) {
        gLastDiag.isGpu = true;
        gLastDiag.promoted = r->promotedCount();
        gLastDiag.classified = r->classifiedCount();
    }
}

std::string buildDiagnosticsSummary() {
    auto* mod = Mod::get();
    const auto g = graphicsSettings();
    const char* glVendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
    const char* glRenderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const char* glVersion = reinterpret_cast<const char*>(glGetString(GL_VERSION));

    std::string modsLine;
    auto appendMod = [&](const char* id, const char* label, std::string extra = {}) {
        if (auto* m = Loader::get()->getLoadedMod(id)) {
            if (!modsLine.empty()) modsLine += ", ";
            modsLine += fmt::format("{} {}{}", label, m->getVersion().toVString(), extra);
        }
    };
#ifdef GEODE_IS_WINDOWS
    const char* mhExtrap = extrap::megaHackConfiguredMode();
    appendMod("absolllute.megahack", "MegaHack",
              (mhExtrap && *mhExtrap) ? fmt::format(" (savedConfig={})", mhExtrap) : "");
#endif
    if (auto* cbf = Loader::get()->getLoadedMod("syzzi.click_between_frames")) {
        const bool softOff = cbf->getSettingValue<bool>("soft-toggle");
        appendMod("syzzi.click_between_frames", "CBF", softOff ? " (soft-toggle=off)" : " (active)");
    }
    appendMod("kevadroz.practicecheckpointpermanence", "PCP");
    if (modsLine.empty()) modsLine = "none detected";

    std::string levelLine = "none loaded yet";
    if (gLastDiag.valid) {
        if (gLastDiag.isGpu) {
            const double pct = gLastDiag.classified
                ? 100.0 * static_cast<double>(gLastDiag.promoted) / static_cast<double>(gLastDiag.classified)
                : 0.0;
            levelLine = fmt::format("{} (id={}) | GPU ({}) {:.2f}% ({}/{}) | override={}",
                                    gLastDiag.levelName, gLastDiag.levelId, gLastDiag.graphicsName,
                                    pct, gLastDiag.promoted, gLastDiag.classified,
                                    gLastDiag.hadOverride ? "yes" : "none");
        } else {
            levelLine = fmt::format("{} (id={}) | CPU ({}) | override={}",
                                    gLastDiag.levelName, gLastDiag.levelId, gLastDiag.graphicsName,
                                    gLastDiag.hadOverride ? "yes" : "none");
        }
    }

    const bool debugOn = mod->getSettingValue<bool>("debug-options");
    return fmt::format(
        "=== Feather Diagnostics ===\n"
#ifdef GEODE_IS_WINDOWS
        "Mod: {} {} (Geode {}, GD {}, Win64)\n"
#else
        "Mod: {} {} (Geode {}, GD {}, " GEODE_PLATFORM_NAME ")\n"
#endif
        "GPU: {} | {} | OpenGL {}\n"
        "Settings: enabled={}, graphics={} (shader={}%, world={}%, sharp={}, aa={}, halfAdd={}, fp32={}), "
        "fixes={}, extrap={}, filter={} (gameplayOnly={}), editorSpeedup={}, triggerOverrides={}, debug={}{}\n"
        "Last Level: {}\n"
        "Compat Mods: {}"
#ifdef GEODE_IS_WINDOWS
        "\n{}"
#endif
#ifdef FEATHER_MOBILE_REPLAY
        "\n{}"
#endif
        ,
        mod->getName(), mod->getVersion().toVString(),
        Loader::get()->getVersion().toVString(),
        Loader::get()->getGameVersion(),
        glVendor ? glVendor : "unknown",
        glRenderer ? glRenderer : "unknown",
        glVersion ? glVersion : "unknown",
        mod->getSettingValue<bool>("enabled"),
        g.name(), g.shaderPercent, g.worldPercent, g.sharpness, static_cast<int>(g.aa), g.halfResAdditive, g.fp32Math,
        mod->getSettingValue<bool>("fix-gd-render-bugs"),
        mod->getSettingValue<bool>("frame-extrapolation"),
        gpu::activeVisualFilterSetting(),
        mod->getSettingValue<bool>("visual-filter-gameplay-only"),
        mod->getSettingValue<bool>("editor-speedup"),
        activeTriggerOverrideCount(),
        debugOn,
        debugOn ? fmt::format(" (renderer={})", mod->getSettingValue<std::string>("renderer-mode")) : "",
        levelLine,
        modsLine
#ifdef GEODE_IS_WINDOWS
        , gpu::autoCalibrationSummary()
#endif
#ifdef FEATHER_MOBILE_REPLAY
        , gdopti::ios::hardwareProbeSummary() +
            (debugOn ? ios::MetalTrace::tail(mod->getSaveDir().native()) : std::string{})
#endif
    );
}

}

class $modify(FeatherLevelInfoOverride, LevelInfoLayer) {
    struct Fields {
        CCMenuItemSpriteExtra* featherBtn = nullptr;
    };

    static void onModify(auto& self) {
        (void)self.setHookPriorityAfterPost("LevelInfoLayer::init", "geode.node-ids");
    }

    void refreshFeatherButton() {
        auto* btn = m_fields->featherBtn;
        if (!btn || !m_level) return;
        if (auto* spr = gdopti::makeFeatherCircleSprite(
                gdopti::hasActiveLevelOverride(m_level), CircleBaseSize::Medium)) {
            btn->setNormalImage(spr);
            btn->updateSprite();
        }
    }

    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge)) return false;
        if (!Mod::get()->getSettingValue<bool>("enabled") ||
            ::benchmark::fullRun() ||
            Mod::get()->getLaunchFlag("frame-only")) {
            return true;
        }
        auto* spr = gdopti::makeFeatherCircleSprite(
            gdopti::hasActiveLevelOverride(level), CircleBaseSize::Medium);
        if (!spr) return true;

        auto* btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(FeatherLevelInfoOverride::onFeatherOverride));
        btn->setID("nebula17329.feather/level-override-btn");
        m_fields->featherBtn = btn;

        if (auto* menu = this->getChildByID("left-side-menu")) {
            if (auto* kids = menu->getChildren(); kids && kids->count() > 0) {
                if (auto* sibling = typeinfo_cast<CCNode*>(kids->objectAtIndex(0))) {
                    const float sibW = sibling->getScaledContentSize().width;
                    const float ourW = btn->getContentSize().width;
                    if (sibW > 8.f && ourW > 8.f) {
                        btn->setScale(sibW / ourW);
                        btn->m_baseScale = btn->getScale();
                    }
                }
            }
            menu->addChild(btn);
            menu->updateLayout();
        } else {
            auto* fallback = CCMenu::create();
            fallback->setID("nebula17329.feather/level-override-menu");
            fallback->setPosition({28.f, 110.f});
            fallback->addChild(btn);
            this->addChild(fallback, 10);
        }
        return true;
    }

    void onFeatherOverride(CCObject*) {
        if (!m_level) return;
        Ref<FeatherLevelInfoOverride> self = this;
        gdopti::LevelOverridePopup::open(m_level, [self] {
            if (self) self->refreshFeatherButton();
        });
    }
};

class $modify(FeatherEditLevelOverride, EditLevelLayer) {
    struct Fields {
        CCMenuItemSpriteExtra* featherBtn = nullptr;
    };

    static void onModify(auto& self) {
        (void)self.setHookPriorityAfterPost("EditLevelLayer::init", "geode.node-ids");
    }

    static CircleButtonSprite* makeEditActionSprite(const GJGameLevel* level) {
        auto* spr = gdopti::makeFeatherCircleSprite(
            gdopti::hasActiveLevelOverride(level), CircleBaseSize::Tiny);
        if (spr) spr->setScale(1.045f);
        return spr;
    }

    static void applyEditButtonLayout(CCMenuItemSpriteExtra* btn, CCNode* spr) {
        if (!btn || !spr) return;

        btn->setContentSize({27.0f, 28.5f});
        spr->setPosition(btn->getContentSize() * 0.5f);
    }

    void refreshFeatherButton() {
        auto* btn = m_fields->featherBtn;
        if (!btn || !m_level) return;
        if (auto* spr = makeEditActionSprite(m_level)) {
            btn->setNormalImage(spr);
            btn->updateSprite();
            applyEditButtonLayout(btn, spr);
        }
    }

    bool init(GJGameLevel* level) {
        if (!EditLevelLayer::init(level)) return false;
        const bool snapUi = Mod::get()->getLaunchFlag("snapshot-feather-ui");
        if (!Mod::get()->getSettingValue<bool>("enabled") ||
            (!snapUi && (::benchmark::fullRun() || Mod::get()->getLaunchFlag("frame-only")))) {
            return true;
        }
        auto* spr = makeEditActionSprite(level);
        if (!spr) return true;

        auto* btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(FeatherEditLevelOverride::onFeatherOverride));
        btn->setID("nebula17329.feather/edit-level-override-btn");
        applyEditButtonLayout(btn, spr);
        m_fields->featherBtn = btn;

        if (auto* menu = this->getChildByID("level-actions-menu")) {
            menu->addChild(btn);
            menu->updateLayout();
        } else {
            auto* fallback = CCMenu::create();
            fallback->setID("nebula17329.feather/edit-level-override-menu");
            fallback->setPosition({30.f, 70.f});
            fallback->addChild(btn);
            this->addChild(fallback, 10);
        }
        return true;
    }

    void onFeatherOverride(CCObject*) {
        if (!m_level) return;
        Ref<FeatherEditLevelOverride> self = this;
        gdopti::LevelOverridePopup::open(m_level, [self] {
            if (self) self->refreshFeatherButton();
        });
    }
};

class $modify(FeatherPauseMenu, PauseLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriorityAfterPost("PauseLayer::customSetup", "geode.node-ids");
    }

    static void attachButton(PauseLayer* layer, CCMenuItemSpriteExtra* btn, bool allowFallback) {
        if (!layer || !btn || btn->getParent()) return;

        if (auto* rightMenu = layer->getChildByIDRecursive("right-button-menu")) {
            rightMenu->addChild(btn);
            rightMenu->updateLayout();
            return;
        }
        if (!allowFallback) return;
        if (auto* leftMenu = layer->getChildByIDRecursive("left-button-menu")) {
            leftMenu->addChild(btn);
            leftMenu->updateLayout();
            return;
        }
        const auto winSize = CCDirector::get()->getWinSize();
        auto* fallback = CCMenu::create();
        fallback->setID("nebula17329.feather/pause-menu-fallback");
        fallback->setPosition({winSize.width - 36.f, winSize.height - 140.f});
        fallback->addChild(btn);
        if (auto* mainLayer = layer->getChildByID("main-layer")) {
            mainLayer->addChild(fallback, 10);
        } else {
            layer->addChild(fallback, 10);
        }
    }

    void customSetup() {
        PauseLayer::customSetup();
        const bool snapUi = Mod::get()->getLaunchFlag("snapshot-feather-ui");
        if (!Mod::get()->getSettingValue<bool>("enabled") ||
            (!snapUi && (::benchmark::fullRun() || Mod::get()->getLaunchFlag("frame-only")))) {
            return;
        }
        auto* spr = gdopti::makeFeatherCircleSprite(
            PlayLayer::get() && gdopti::hasActiveLevelOverride(PlayLayer::get()->m_level),
            CircleBaseSize::Tiny
        );
        if (!spr) return;

        auto* btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(FeatherPauseMenu::onFeatherPause));
        btn->setID("nebula17329.feather/pause-menu-btn");

        spr->setScale(1.038f);
        btn->setContentSize({28.7f, 28.7f});
        spr->setPosition(btn->getContentSize() * 0.5f);

        attachButton(this, btn, false);
        if (!btn->getParent()) {

            Ref<PauseLayer> self = this;
            Ref<CCMenuItemSpriteExtra> btnRef = btn;
            Loader::get()->queueInMainThread([self, btnRef] {
                attachButton(self, btnRef, true);
            });
        }
    }

    void onFeatherPause(CCObject*) {
        gdopti::FeatherPausePopup::open();
    }
};

$execute {
    auto* mod = Mod::get();
    if (auto res = mod->registerCustomSettingType("copy-diagnostics", &gdopti::CopyDiagnosticsSetting::parse); !res) {
        log::error("Copy Diagnostics setting registration failed: {}", res.unwrapErr());
    }
    const auto refreshOpenPopups = [] {
        gdopti::refreshOpenQoLPopups();
    };
    gdopti::gpu::onVisualFilterConfigChanged(refreshOpenPopups);
    gdopti::onGraphicsProfilesChanged(refreshOpenPopups);
}
