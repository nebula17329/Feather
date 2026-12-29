#include "EffectStudio.hpp"
#include "AppleMetal.hpp"
#ifdef GEODE_IS_WINDOWS
#include "GLFunctions.hpp"
#endif
#include "VisualFilters.hpp"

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
#include <cmath>
#include <random>

using namespace geode::prelude;
using gdopti::gpu::CustomEffect;

void CustomEffect::clamp() {
    if (name.empty()) name = "My Filter";
    if (name.size() > 28) name.resize(28);
    hueShift = std::clamp(hueShift, 0, 360);
    rainbowSpeed = std::clamp(rainbowSpeed, 0, 100);
    saturation = std::clamp(saturation, 0, 200);
    contrast = std::clamp(contrast, 50, 200);
    palette = std::clamp(palette, 0, 5);
    waveHeight = std::clamp(waveHeight, 0, 100);
    waveSpeed = std::clamp(waveSpeed, 0, 100);
    chromatic = std::clamp(chromatic, 0, 100);
    diffGlitch = std::clamp(diffGlitch, 0, 100);
    pixelate = std::clamp(pixelate, 0, 100);
    neonEdge = std::clamp(neonEdge, 0, 100);
    scanlines = std::clamp(scanlines, 0, 100);
    vignette = std::clamp(vignette, 0, 100);
    grain = std::clamp(grain, 0, 100);
    audioReact = std::clamp(audioReact, 0, 100);
}

namespace {

constexpr std::array<std::string_view, 6> kPaletteNames{
    "None", "Thermal", "Game Boy", "Noir", "Cyberpunk", "Sepia"
};

std::vector<CustomEffect> gEffects;
bool gLoaded = false;
std::vector<std::function<void()>> gConfigListeners;

asp::fs::Path effectsStorePath() {
    return Mod::get()->getSaveDir() / "custom-effects.json";
}

matjson::Value effectToJson(const CustomEffect& e) {
    matjson::Value v = matjson::makeObject({
        {"format", "feather-effect-v1"},
        {"name", e.name},
        {"hueShift", e.hueShift},
        {"rainbowSpeed", e.rainbowSpeed},
        {"saturation", e.saturation},
        {"contrast", e.contrast},
        {"palette", e.palette},
        {"invert", e.invert},
        {"waveHeight", e.waveHeight},
        {"waveSpeed", e.waveSpeed},
        {"chromatic", e.chromatic},
        {"diffGlitch", e.diffGlitch},
        {"pixelate", e.pixelate},
        {"neonEdge", e.neonEdge},
        {"scanlines", e.scanlines},
        {"vignette", e.vignette},
        {"grain", e.grain},
        {"audioReact", e.audioReact},
    });
    return v;
}

Result<CustomEffect> effectFromJson(const matjson::Value& json) {
    if (!json.isObject()) return Err("Effect data must be a JSON object");
    CustomEffect e;
    if (auto s = json["name"].asString()) e.name = *s;
    const auto readInt = [&](const char* key, int& dst) {
        if (auto n = json[key].asInt()) dst = static_cast<int>(*n);
    };
    readInt("hueShift", e.hueShift);
    readInt("rainbowSpeed", e.rainbowSpeed);
    readInt("saturation", e.saturation);
    readInt("contrast", e.contrast);
    readInt("palette", e.palette);
    if (auto b = json["invert"].asBool()) e.invert = *b;
    readInt("waveHeight", e.waveHeight);
    readInt("waveSpeed", e.waveSpeed);
    readInt("chromatic", e.chromatic);
    readInt("diffGlitch", e.diffGlitch);
    readInt("pixelate", e.pixelate);
    readInt("neonEdge", e.neonEdge);
    readInt("scanlines", e.scanlines);
    readInt("vignette", e.vignette);
    readInt("grain", e.grain);
    readInt("audioReact", e.audioReact);
    e.clamp();
    return Ok(std::move(e));
}

bool nameConflicts(std::string_view candidate, int ignoreIndex = -1) {
    for (auto builtIn : gdopti::gpu::kBuiltInFilterNames) {
        if (builtIn == candidate) return true;
    }
    for (size_t i = 0; i < gEffects.size(); ++i) {
        if (static_cast<int>(i) == ignoreIndex) continue;
        if (gEffects[i].name == candidate) return true;
    }
    return false;
}

std::string makeUniqueName(std::string base, int ignoreIndex = -1) {

    while (!base.empty() && (base.front() == ' ' || base.front() == '\t')) base.erase(base.begin());
    while (!base.empty() && (base.back() == ' ' || base.back() == '\t')) base.pop_back();
    if (base.empty()) base = "My Effect";
    if (base.size() > 24) base.resize(24);
    if (!nameConflicts(base, ignoreIndex)) return base;
    for (int n = 2; n < 1000; ++n) {
        auto candidate = fmt::format("{} {}", base, n);
        if (!nameConflicts(candidate, ignoreIndex)) return candidate;
    }
    return base + " Copy";
}

void saveEffectsToDisk() {
    auto arr = matjson::Value::array();
    for (const auto& e : gEffects) arr.push(effectToJson(e));
    auto res = geode::utils::file::writeStringSafe(effectsStorePath(), arr.dump(2));
    if (res.isErr()) {
        log::warn("Effect Studio: failed to save custom effects: {}", res.unwrapErr());
    }
}

std::string sanitizeFileName(std::string_view name) {
    std::string out;
    out.reserve(name.size() + 4);
    for (char c : name) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ' ') {
            out.push_back(c);
        }
    }
    if (out.empty()) out = "feather-effect";
    return out + ".txt";
}

class VisualFilterNode;
std::vector<VisualFilterNode*> gFilterNodes;
void refreshAllFilterNodes();

class FilterPreviewNode final : public CCNode {
    static constexpr float kStageW = 420.f;
    static constexpr float kStageH = 236.25f;
    static constexpr float kGroundY = 60.f;
    static constexpr float kLoopUnits = 1860.f;
    static constexpr float kSpeedUnits = 311.58f;
    static constexpr float kJumpVel = 591.6f;
    static constexpr float kGravity = 2700.0f;
    static constexpr float kSpinDegPerSec = 415.38f;

    CustomEffect effect_{};
    bool hasEffect_ = false;
    GLuint tex_ = 0;
    float elapsed_ = 0.f;

    Ref<CCNode> stage_;
    CCNode* world_ = nullptr;
    CCSprite* bg_[3]{};
    float bgStep_ = 512.f;
    CCSprite* ground_[6]{};
    float groundStep_ = 128.f;
    SimplePlayer* player_ = nullptr;

    void addObject(float x, float y, int objectId, int zOrder = 2, bool blackTint = false) {
        const char* frame = ObjectToolbox::sharedState()->intKeyToFrame(objectId);
        if (!frame || !frame[0]) return;
        if (auto* spr = CCSprite::createWithSpriteFrameName(frame)) {
            spr->setPosition({x, kGroundY + y});
            if (blackTint) spr->setColor({0, 0, 0});
            world_->addChild(spr, zOrder);
        }
    }

    void buildCourseAtOffset(float ox) {

        struct Obj { float x, y; int id, z; bool black; };
        static constexpr Obj kPreviewCourse[]{

            { 300.f,  15.f,  8, 3, false},

            { 750.f,   6.f, 39, 3, false},
            { 780.f,  15.f,  8, 3, false},

            {1230.f,  15.f,  8, 3, false},
            {1260.f,  15.f,  8, 3, false},
            {1290.f,  15.f,  1, 2, false},
            {1290.f,  44.f, 16, 1, false},
            {1320.f,   2.f,  9, 1, true},
            {1350.f,   2.f,  9, 1, true},
            {1350.f,  13.f, 20, 1, true},
            {1380.f,   2.f,  9, 1, true},
            {1410.f,   2.f,  9, 1, true},
            {1410.f,  15.f,  7, 2, false},
            {1410.f,  45.f,  1, 2, false},
            {1410.f,  74.f, 16, 1, false},
            {1440.f,   2.f,  9, 1, true},
            {1470.f,   2.f,  9, 1, true},
            {1470.f,  19.f, 19, 1, true},
            {1500.f,   2.f,  9, 1, true},
            {1530.f,  15.f,  7, 2, false},
            {1530.f,  45.f,  7, 2, false},
            {1530.f,  75.f,  1, 2, false},
            {1530.f, 104.f, 16, 1, false},
        };
        for (const auto& o : kPreviewCourse) {
            addObject(ox + o.x, o.y, o.id, o.z, o.black);
        }
    }

    void buildStage() {
        stage_ = CCNode::create();
        stage_->setContentSize({kStageW, kStageH});

        for (int i = 0; i < 3; ++i) {
            if (auto* s = CCSprite::create("game_bg_01_001.png")) {
                s->setAnchorPoint({0.f, 0.f});
                s->setColor({40, 125, 255});
                const float scale = std::max(kStageH / s->getContentHeight(), 0.55f);
                s->setScale(scale);
                bgStep_ = s->getScaledContentWidth();
                s->setPosition({i * bgStep_, 0.f});
                stage_->addChild(s, 0);
                bg_[i] = s;
            }
        }

        world_ = CCNode::create();
        stage_->addChild(world_, 2);
        buildCourseAtOffset(0.f);
        buildCourseAtOffset(kLoopUnits);

        for (int i = 0; i < 6; ++i) {
            if (auto* g = CCSprite::create("groundSquare_01_001.png")) {
                g->setAnchorPoint({0.f, 1.f});
                g->setColor({0, 102, 255});
                groundStep_ = g->getScaledContentWidth();
                g->setPosition({i * groundStep_, kGroundY});
                stage_->addChild(g, 4);
                ground_[i] = g;
            }
        }
        if (auto* line = CCSprite::createWithSpriteFrameName("floorLine_001.png")) {
            line->setPosition({kStageW * 0.5f, kGroundY});
            line->setScaleX(kStageW / std::max(1.f, line->getContentWidth()));
            stage_->addChild(line, 5);
        }

        auto* gm = GameManager::sharedState();
        const int iconId = gm ? gm->getPlayerFrame() : 1;
        player_ = SimplePlayer::create(iconId);
        if (player_) {
            if (gm) {
                player_->setColor(gm->colorForIdx(gm->getPlayerColor()));
                player_->setSecondColor(gm->colorForIdx(gm->getPlayerColor2()));
                if (gm->getPlayerGlow()) {
                    player_->setGlowOutline(gm->colorForIdx(gm->getPlayerGlowColor()));
                }
            }
            stage_->addChild(player_, 6);
        }
        updateStagePose();
    }

    static void evalJump(float x, float xStart, float y0, float rotStart, float rotEnd,
                         float& outY, float& outRot) {
        const float dt = (x - xStart) / kSpeedUnits;
        outY = y0 + kJumpVel * dt - 0.5f * kGravity * dt * dt;
        outRot = std::min(rotEnd, rotStart + kSpinDegPerSec * dt);
    }

    void updateStagePose() {
        if (!stage_ || !world_ || !player_) return;
        const float x = std::fmod(elapsed_ * kSpeedUnits, kLoopUnits);

        constexpr float kFlatDx = 136.53f;
        constexpr float kStepDx = 118.30f;
        constexpr float kDropDx = 80.45f;

        float y = 0.f;
        float rot = 0.f;
        if (x >= 232.f && x < 232.f + kFlatDx) {
            evalJump(x, 232.f, 0.f, 0.f, 180.f, y, rot);
        } else if (x >= 232.f + kFlatDx && x < 695.f) {
            rot = 180.f;
        } else if (x >= 695.f && x < 695.f + kFlatDx) {
            evalJump(x, 695.f, 0.f, 180.f, 360.f, y, rot);
        } else if (x >= 695.f + kFlatDx && x < 1170.f) {
            rot = 360.f;
        } else if (x >= 1170.f && x < 1170.f + kStepDx) {
            evalJump(x, 1170.f, 0.f, 360.f, 540.f, y, rot);
        } else if (x >= 1170.f + kStepDx && x < 1292.f) {
            y = 30.f;
            rot = 540.f;
        } else if (x >= 1292.f && x < 1292.f + kStepDx) {
            evalJump(x, 1292.f, 30.f, 540.f, 720.f, y, rot);
        } else if (x >= 1292.f + kStepDx && x < 1412.f) {
            y = 60.f;
            rot = 720.f;
        } else if (x >= 1412.f && x < 1412.f + kStepDx) {
            evalJump(x, 1412.f, 60.f, 720.f, 900.f, y, rot);
        } else if (x >= 1412.f + kStepDx && x < 1546.f) {
            y = 90.f;
            rot = 900.f;
        } else if (x >= 1546.f && x < 1546.f + kDropDx) {
            const float dt = (x - 1546.f) / kSpeedUnits;
            const float frac = (x - 1546.f) / kDropDx;
            y = std::max(0.f, 90.f - 0.5f * kGravity * dt * dt);
            rot = 900.f + frac * 180.f;
        } else if (x >= 1546.f + kDropDx) {
            y = 0.f;
            rot = 1080.f;
        }

        const float camPx = x - 126.f;
        world_->setPositionX(-camPx);
        player_->setPosition({126.f, kGroundY + 15.f + y});
        player_->setRotation(rot);

        if (bgStep_ > 1.f) {
            const float bx = -std::fmod(elapsed_ * 28.f, bgStep_);
            for (int i = 0; i < 3; ++i) {
                if (bg_[i]) bg_[i]->setPositionX(bx + i * bgStep_);
            }
        }
        if (groundStep_ > 1.f) {
            const float gx = -std::fmod(elapsed_ * kSpeedUnits, groundStep_);
            for (int i = 0; i < 6; ++i) {
                if (ground_[i]) ground_[i]->setPositionX(gx + i * groundStep_);
            }
        }
    }

    bool init(CCSize size) {
        if (!CCNode::init()) return false;
        setContentSize(size);
        setAnchorPoint({0.5f, 0.5f});
        buildStage();
        scheduleUpdate();
        return true;
    }

public:
    void setEffect(const CustomEffect* eff) {
        if (eff) {
            effect_ = *eff;
            hasEffect_ = true;
        } else {
            hasEffect_ = false;
        }
    }

    void update(float dt) override {
        elapsed_ += std::clamp(dt, 0.f, 1.f / 30.f);
        updateStagePose();
        tex_ = gdopti::gpu::renderFilterPreview(effect_, hasEffect_, 320, 180, [this] {
            if (!stage_) return;
            const auto win = CCDirector::sharedDirector()->getWinSize();
            stage_->setScaleX(win.width / kStageW);
            stage_->setScaleY(win.height / kStageH);
            stage_->visit();
        });
    }

    void draw() override {
        if (!tex_) return;
        const float w = getContentWidth();
        const float h = getContentHeight();
#ifdef FEATHER_MOBILE_REPLAY

        const auto win = CCDirector::get()->getWinSize();
        if (win.width > 0 && win.height > 0) {
            GLint viewport[4]{};
            glGetIntegerv(GL_VIEWPORT, viewport);
            const CCPoint bl = convertToWorldSpace({0.f, 0.f});
            const CCPoint tr = convertToWorldSpace({w, h});
            const float sx = viewport[2] / win.width;
            const float sy = viewport[3] / win.height;
            gdopti::gpu::excludeRectFromGlobalVisualFilter(
                static_cast<int>(std::floor(std::min(bl.x, tr.x) * sx)),
                static_cast<int>(std::floor(std::min(bl.y, tr.y) * sy)),
                static_cast<int>(std::ceil(std::max(bl.x, tr.x) * sx)),
                static_cast<int>(std::ceil(std::max(bl.y, tr.y) * sy)));
        }
#else
        if (auto* view = CCEGLView::sharedOpenGLView()) {
            const CCPoint bl = convertToWorldSpace({0.f, 0.f});
            const CCPoint tr = convertToWorldSpace({w, h});
            const auto vp = view->getViewPortRect();
            const float sx = view->getScaleX();
            const float sy = view->getScaleY();
            const int x0 = static_cast<int>(std::floor(vp.origin.x + std::min(bl.x, tr.x) * sx));
            const int y0 = static_cast<int>(std::floor(vp.origin.y + std::min(bl.y, tr.y) * sy));
            const int x1 = static_cast<int>(std::ceil(vp.origin.x + std::max(bl.x, tr.x) * sx));
            const int y1 = static_cast<int>(std::ceil(vp.origin.y + std::max(bl.y, tr.y) * sy));
            gdopti::gpu::excludeRectFromGlobalVisualFilter(x0, y0, x1, y1);
        }
#endif
        const GLfloat verts[8] = {0.f, 0.f, w, 0.f, 0.f, h, w, h};
        const GLfloat uvs[8] = {0.f, 0.f, 1.f, 0.f, 0.f, 1.f, 1.f, 1.f};

        GLint prevArrayBuf = 0;
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevArrayBuf);
        if (prevArrayBuf) glBindBuffer(GL_ARRAY_BUFFER, 0);

        ccGLBindVAO(0);
        auto* prog = CCShaderCache::sharedShaderCache()->programForKey(kCCShader_PositionTexture);
        if (prog) {
            prog->use();
            prog->setUniformsForBuiltins();
            ccGLEnableVertexAttribs(kCCVertexAttribFlag_Position | kCCVertexAttribFlag_TexCoords);
            ccGLBindTexture2D(tex_);
            glVertexAttribPointer(kCCVertexAttrib_Position, 2, GL_FLOAT, GL_FALSE, 0, verts);
            glVertexAttribPointer(kCCVertexAttrib_TexCoords, 2, GL_FLOAT, GL_FALSE, 0, uvs);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            ccGLBindTexture2D(0);
        }

        if (prevArrayBuf) glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevArrayBuf));
    }

    static FilterPreviewNode* create(CCSize size) {
        auto* node = new FilterPreviewNode;
        if (!node->init(size)) return delete node, nullptr;
        node->autorelease();
        return node;
    }
};

class EffectStudioPopup final : public GeodePopup {
    int selected_ = -1;
    std::string initialSelect_;
    std::vector<CustomEffect> working_;
    FilterPreviewNode* preview_ = nullptr;
    ScrollLayer* sidebarScroll_ = nullptr;
    ScrollLayer* editorScroll_ = nullptr;
    TextInput* nameInput_ = nullptr;
    CCLabelBMFont* emptyHint_ = nullptr;
    Button* deleteBtn_ = nullptr;
    Button* exportBtn_ = nullptr;
    Button* useBtn_ = nullptr;
    Button* randBtn_ = nullptr;
    bool refreshing_ = false;
    bool syncingName_ = false;

    struct SliderBinding {
        SliderNode* slider = nullptr;
        CCLabelBMFont* valueLabel = nullptr;
        int CustomEffect::*member = nullptr;
        int minVal = 0;
        int maxVal = 100;
        const char* suffix = "%";
    };
    std::vector<SliderBinding> sliders_;
    CCLabelBMFont* paletteLabel_ = nullptr;
    CCSprite* invertCheck_ = nullptr;

    void rebuildSidebar();
    void selectIndex(int idx);
    void refreshEditor();
    void applyToSelected(std::function<void(CustomEffect&)> fn);
    void addNewEffect();
    void deleteSelected();
    void randomizeSelected();
    void exportSelected();
    void importFromFile();
    void commitChanges(bool setActive);
    bool init() override;

    ~EffectStudioPopup() override {
        gdopti::gpu::releaseFilterPreview();
    }

public:
    static void open(std::string_view selectName = {}) {
        auto* popup = new EffectStudioPopup;
        popup->initialSelect_ = std::string(selectName);
        if (!popup->init()) return delete popup;
        popup->autorelease();
        popup->show();
    }
};

void EffectStudioPopup::rebuildSidebar() {
    if (!sidebarScroll_) return;
    auto* content = sidebarScroll_->m_contentLayer;
    content->removeAllChildrenWithCleanup(true);

    constexpr float itemH = 22.f;
    const float listW = sidebarScroll_->getContentWidth();
    const float totalH = std::max(sidebarScroll_->getContentHeight(), itemH * static_cast<float>(working_.size()));
    content->setContentSize({listW, totalH});

    for (size_t i = 0; i < working_.size(); ++i) {
        const bool active = static_cast<int>(i) == selected_;
        const float y = totalH - (static_cast<float>(i) + 0.5f) * itemH;
        auto* rowBg = CCLayerColor::create(
            active ? ccColor4B{75, 115, 195, 140} : ccColor4B{0, 0, 0, static_cast<GLubyte>(i % 2 == 0 ? 60 : 25)},
            listW, itemH);
        rowBg->ignoreAnchorPointForPosition(false);
        rowBg->setAnchorPoint({0.5f, 0.5f});
        rowBg->setPosition({listW * 0.5f, y});
        content->addChild(rowBg);

        auto* lbl = CCLabelBMFont::create(working_[i].name.c_str(), "bigFont.fnt");
        lbl->limitLabelWidth(listW - 22.f, 0.29f, 0.12f);
        lbl->setColor(active ? ccColor3B{255, 255, 255} : ccColor3B{215, 215, 225});

        auto* hitNode = CCNode::create();
        hitNode->setContentSize({listW, itemH});
        lbl->setAnchorPoint({0.f, 0.5f});
        lbl->setPosition({8.f, itemH * 0.5f});
        hitNode->addChild(lbl);

        auto* btn = Button::createWithNode(hitNode, [this, idx = static_cast<int>(i)](auto*) {
            selectIndex(idx);
        });
        btn->setAnchorPoint({0.f, 0.5f});
        btn->setPosition({0.f, y});
        content->addChild(btn);
    }
    sidebarScroll_->scrollToTop();
}

void EffectStudioPopup::selectIndex(int idx) {
    if (working_.empty()) selected_ = -1;
    else selected_ = std::clamp(idx, 0, static_cast<int>(working_.size()) - 1);
    rebuildSidebar();
    refreshEditor();
}

void EffectStudioPopup::refreshEditor() {
    const bool has = selected_ >= 0 && selected_ < static_cast<int>(working_.size());
    if (editorScroll_) editorScroll_->setVisible(has);
    if (nameInput_) nameInput_->setVisible(has);
    if (emptyHint_) emptyHint_->setVisible(!has);
    if (deleteBtn_) { deleteBtn_->setEnabled(has); deleteBtn_->setOpacity(has ? 255 : 100); }
    if (exportBtn_) { exportBtn_->setEnabled(has); exportBtn_->setOpacity(has ? 255 : 100); }
    if (useBtn_) { useBtn_->setEnabled(has); useBtn_->setOpacity(has ? 255 : 100); }
    if (randBtn_) { randBtn_->setEnabled(has); randBtn_->setOpacity(has ? 255 : 100); }
    if (preview_) preview_->setEffect(has ? &working_[selected_] : nullptr);
    if (!has) return;

    const auto& e = working_[selected_];
    refreshing_ = true;
    syncingName_ = true;
    if (nameInput_) nameInput_->setString(e.name);
    syncingName_ = false;

    for (auto& b : sliders_) {
        const int v = e.*(b.member);
        b.slider->setValue(static_cast<float>(v));
        b.valueLabel->setString(fmt::format("{}{}", v, b.suffix).c_str());
    }
    if (paletteLabel_) {
        paletteLabel_->setString(kPaletteNames[std::clamp(e.palette, 0, 5)].data());
    }
    if (invertCheck_) {
        invertCheck_->setDisplayFrame(CCSpriteFrameCache::get()->spriteFrameByName(
            e.invert ? "GJ_checkOn_001.png" : "GJ_checkOff_001.png"));
    }
    refreshing_ = false;
}

void EffectStudioPopup::applyToSelected(std::function<void(CustomEffect&)> fn) {
    if (refreshing_ || selected_ < 0 || selected_ >= static_cast<int>(working_.size())) return;
    fn(working_[selected_]);
    working_[selected_].clamp();
    refreshEditor();
}

void EffectStudioPopup::addNewEffect() {
    CustomEffect e;

    int num = static_cast<int>(working_.size()) + 1;
    std::string candidate;
    do {
        candidate = fmt::format("Custom {}", num++);
    } while (std::ranges::any_of(working_, [&](const CustomEffect& x) { return x.name == candidate; }) ||
             gdopti::gpu::isBuiltInFilter(candidate));
    e.name = std::move(candidate);
    e.chromatic = 25;
    e.rainbowSpeed = 20;
    working_.push_back(std::move(e));
    selectIndex(static_cast<int>(working_.size()) - 1);
}

void EffectStudioPopup::deleteSelected() {
    if (selected_ < 0 || selected_ >= static_cast<int>(working_.size())) return;
    working_.erase(working_.begin() + selected_);
    selectIndex(std::min(selected_, static_cast<int>(working_.size()) - 1));
}

void EffectStudioPopup::randomizeSelected() {
    if (selected_ < 0 || selected_ >= static_cast<int>(working_.size())) return;
    static std::mt19937 rng{std::random_device{}()};
    auto dist = [](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); };
    auto& e = working_[selected_];
    e.hueShift = dist(0, 360);
    e.rainbowSpeed = dist(0, 100) < 60 ? dist(15, 75) : 0;
    e.saturation = dist(80, 175);
    e.contrast = dist(90, 145);
    e.palette = dist(0, 100) < 35 ? dist(1, 5) : 0;
    e.invert = dist(0, 100) < 15;
    e.waveHeight = dist(0, 100) < 45 ? dist(10, 55) : 0;
    e.waveSpeed = dist(20, 80);
    e.chromatic = dist(0, 100) < 65 ? dist(15, 70) : 0;
    e.diffGlitch = dist(0, 100) < 35 ? dist(20, 75) : 0;
    e.pixelate = dist(0, 100) < 25 ? dist(10, 45) : 0;
    e.neonEdge = dist(0, 100) < 40 ? dist(20, 80) : 0;
    e.scanlines = dist(0, 100) < 50 ? dist(15, 65) : 0;
    e.vignette = dist(0, 100) < 60 ? dist(15, 65) : 0;
    e.grain = dist(0, 100) < 45 ? dist(10, 45) : 0;
    e.audioReact = dist(0, 100) < 65 ? dist(25, 90) : 0;
    e.clamp();
    refreshEditor();
}

void EffectStudioPopup::exportSelected() {
    if (selected_ < 0 || selected_ >= static_cast<int>(working_.size())) return;
    const auto effect = working_[selected_];
    const auto data = effectToJson(effect).dump(2);
    geode::utils::file::FilePickOptions opts;
    opts.defaultPath = Mod::get()->getSaveDir() / sanitizeFileName(effect.name);
    opts.filters.push_back({"Feather Filter (.txt)", {"*.txt", "*.json"}});

    geode::async::spawn(
        geode::utils::file::pick(geode::utils::file::PickMode::SaveFile, std::move(opts)),
        [data, name = effect.name](geode::utils::file::PickResult res) {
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

void EffectStudioPopup::importFromFile() {
    geode::utils::file::FilePickOptions opts;
    opts.defaultPath = Mod::get()->getSaveDir();
    opts.filters.push_back({"Feather Filter (.txt)", {"*.txt", "*.json"}});

    geode::async::spawn(
        geode::utils::file::pick(geode::utils::file::PickMode::OpenFile, std::move(opts)),
        [self = WeakRef<EffectStudioPopup>(this)](geode::utils::file::PickResult res) {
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
                FLAlertLayer::create("Import Failed", "Invalid filter file format.", "OK")->show();
                return;
            }
            auto eff = effectFromJson(*parsed);
            if (eff.isErr()) {
                FLAlertLayer::create("Import Failed", eff.unwrapErr(), "OK")->show();
                return;
            }
            auto imported = eff.unwrap();

            std::string base = imported.name;
            auto taken = [&](std::string_view n) {
                if (gdopti::gpu::isBuiltInFilter(n)) return true;
                return std::ranges::any_of(popup->working_, [&](const CustomEffect& x) { return x.name == n; });
            };
            if (taken(imported.name)) {
                for (int n = 2; n < 1000; ++n) {
                    auto cand = fmt::format("{} {}", base, n);
                    if (!taken(cand)) { imported.name = std::move(cand); break; }
                }
            }
            popup->working_.push_back(std::move(imported));
            popup->selectIndex(static_cast<int>(popup->working_.size()) - 1);
        }
    );
}

void EffectStudioPopup::commitChanges(bool setActive) {

    gEffects.clear();
    for (auto e : working_) {
        e.name = makeUniqueName(e.name);
        e.clamp();
        gEffects.push_back(std::move(e));
    }
    saveEffectsToDisk();

    if (setActive && selected_ >= 0 && selected_ < static_cast<int>(gEffects.size())) {
        gdopti::gpu::setActiveVisualFilterSetting(gEffects[selected_].name);
    } else {

        const auto cur = gdopti::gpu::activeVisualFilterSetting();
        if (!gdopti::gpu::isKnownVisualFilter(cur)) {
            gdopti::gpu::setActiveVisualFilterSetting("Off");
        }
    }
    refreshAllFilterNodes();
    gdopti::gpu::notifyVisualFilterConfigChanged();
}

bool EffectStudioPopup::init() {
    if (!GeodePopup::init(472.f, 292.f)) return false;
    setTitle("Filter Studio", "goldFont.fnt", 0.65f, 15.f);

    gdopti::gpu::loadCustomEffects();
    working_ = gEffects;

    constexpr float leftW = 140.f;
    constexpr float leftCenterX = 14.f + leftW * 0.5f;

    constexpr CCSize prevSize{leftW, 79.f};
    constexpr CCPoint prevCenter{leftCenterX, 210.f};
    preview_ = FilterPreviewNode::create(prevSize);
    preview_->setPosition(prevCenter);
    m_mainLayer->addChild(preview_, 2);

    auto* prevBorder = createGeodeListBorders(prevSize);
    prevBorder->setPosition(prevCenter);
    m_mainLayer->addChild(prevBorder, 5);

    constexpr CCSize sideSize{leftW, 116.f};
    constexpr CCPoint sideCenter{leftCenterX, 102.f};
    auto* sideBg = CCLayerColor::create({0, 0, 0, 75}, sideSize.width, sideSize.height);
    sideBg->ignoreAnchorPointForPosition(false);
    sideBg->setAnchorPoint({0.5f, 0.5f});
    sideBg->setPosition(sideCenter);
    m_mainLayer->addChild(sideBg);

    sidebarScroll_ = ScrollLayer::create(sideSize);
    sidebarScroll_->setPosition(sideCenter);
    m_mainLayer->addChild(sidebarScroll_, 2);

    auto* sideBorder = createGeodeListBorders(sideSize);
    sideBorder->setPosition(sideCenter);
    m_mainLayer->addChild(sideBorder, 5);

    auto* newBtn = Button::createWithNode(createGeodeButton("+ New", false, GeodeButtonSprite::Default), [this](auto*) {
        addNewEffect();
    });
    newBtn->setScale(0.46f);
    m_mainLayer->addChildAtPosition(newBtn, Anchor::BottomLeft, {49.f, 22.f});

    auto* importBtn = Button::createWithNode(createGeodeButton("Import", false, GeodeButtonSprite::Default), [this](auto*) {
        importFromFile();
    });
    importBtn->setScale(0.46f);
    m_mainLayer->addChildAtPosition(importBtn, Anchor::BottomLeft, {119.f, 22.f});

    constexpr float rightLeft = 166.f;
    constexpr float rightW = 280.f;
    constexpr float rightCenterX = rightLeft + rightW * 0.5f;

    nameInput_ = TextInput::create(152.f, "Filter Name", "bigFont.fnt");
    nameInput_->setScale(0.76f);
    nameInput_->setMaxCharCount(24);
    nameInput_->setCommonFilter(CommonFilter::Any);
    nameInput_->setCallback([this](const std::string& text) {
        if (syncingName_ || selected_ < 0 || selected_ >= static_cast<int>(working_.size())) return;
        if (!text.empty()) {
            working_[selected_].name = text;
            rebuildSidebar();
        }
    });
    m_mainLayer->addChildAtPosition(nameInput_, Anchor::BottomLeft, {rightLeft + 60.f, 238.f});

    exportBtn_ = Button::createWithNode(createGeodeButton("Export", false, GeodeButtonSprite::Default), [this](auto*) {
        exportSelected();
    });
    exportBtn_->setScale(0.44f);
    m_mainLayer->addChildAtPosition(exportBtn_, Anchor::BottomLeft, {rightLeft + 188.f, 238.f});

    deleteBtn_ = Button::createWithNode(createGeodeButton("Delete", false, GeodeButtonSprite::Delete), [this](auto*) {
        deleteSelected();
    });
    deleteBtn_->setScale(0.44f);
    m_mainLayer->addChildAtPosition(deleteBtn_, Anchor::BottomLeft, {rightLeft + 250.f, 238.f});

    constexpr CCSize edSize{rightW, 174.f};
    constexpr CCPoint edCenter{rightCenterX, 131.f};
    auto* edBg = CCLayerColor::create({0, 0, 0, 75}, edSize.width, edSize.height);
    edBg->ignoreAnchorPointForPosition(false);
    edBg->setAnchorPoint({0.5f, 0.5f});
    edBg->setPosition(edCenter);
    m_mainLayer->addChild(edBg);

    editorScroll_ = ScrollLayer::create(edSize);
    editorScroll_->setPosition(edCenter);
    m_mainLayer->addChild(editorScroll_, 2);

    auto* edBorder = createGeodeListBorders(edSize);
    edBorder->setPosition(edCenter);
    m_mainLayer->addChild(edBorder, 5);

    if (auto* bar = Scrollbar::create(editorScroll_, Scrollbar::Style::Geode)) {
        bar->setPosition({rightLeft + rightW + 10.f, edCenter.y});
        m_mainLayer->addChild(bar, 5);
    }

    emptyHint_ = CCLabelBMFont::create("Click '+ New' or 'Import'\nto create a custom filter!", "bigFont.fnt");
    emptyHint_->setScale(0.32f);
    emptyHint_->setAlignment(kCCTextAlignmentCenter);
    emptyHint_->setOpacity(180);
    emptyHint_->setPosition(edCenter);
    m_mainLayer->addChild(emptyHint_, 3);

    struct ControlSpec {
        const char* title;
        enum Kind { Slider, Palette, Invert } kind;
        int CustomEffect::*member;
        int minVal;
        int maxVal;
        const char* suffix;
    };

    constexpr ControlSpec controls[]{
        {"Hue Shift",       ControlSpec::Slider,  &CustomEffect::hueShift,     0,   360, " deg"},
        {"Rainbow Speed",   ControlSpec::Slider,  &CustomEffect::rainbowSpeed, 0,   100, "%"},
        {"Saturation",      ControlSpec::Slider,  &CustomEffect::saturation,   0,   200, "%"},
        {"Contrast",        ControlSpec::Slider,  &CustomEffect::contrast,     50,  200, "%"},
        {"Color Palette",   ControlSpec::Palette, nullptr,                     0,   5,   ""},
        {"Invert Colors",   ControlSpec::Invert,  nullptr,                     0,   1,   ""},
        {"Wave Height",     ControlSpec::Slider,  &CustomEffect::waveHeight,   0,   100, "%"},
        {"Wave Speed",      ControlSpec::Slider,  &CustomEffect::waveSpeed,    0,   100, "%"},
        {"Chromatic Split", ControlSpec::Slider,  &CustomEffect::chromatic,    0,   100, "%"},
        {"Diff Glitch",     ControlSpec::Slider,  &CustomEffect::diffGlitch,   0,   100, "%"},
        {"Pixelate",        ControlSpec::Slider,  &CustomEffect::pixelate,     0,   100, "%"},
        {"Neon Edges",      ControlSpec::Slider,  &CustomEffect::neonEdge,     0,   100, "%"},
        {"Scanlines",       ControlSpec::Slider,  &CustomEffect::scanlines,    0,   100, "%"},
        {"Vignette",        ControlSpec::Slider,  &CustomEffect::vignette,     0,   100, "%"},
        {"Film Grain",      ControlSpec::Slider,  &CustomEffect::grain,        0,   100, "%"},
        {"Audio Pulse",     ControlSpec::Slider,  &CustomEffect::audioReact,   0,   100, "%"},
    };

    constexpr float rowH = 24.f;
    const float contentH = rowH * static_cast<float>(std::size(controls));
    auto* edContent = editorScroll_->m_contentLayer;
    edContent->setContentSize({edSize.width, contentH});

    for (size_t i = 0; i < std::size(controls); ++i) {
        const auto& c = controls[i];
        const float y = contentH - (static_cast<float>(i) + 0.5f) * rowH;

        auto* stripe = CCLayerColor::create(
            ccColor4B{0, 0, 0, static_cast<GLubyte>(i % 2 == 0 ? 60 : 20)},
            edSize.width, rowH);
        stripe->ignoreAnchorPointForPosition(false);
        stripe->setAnchorPoint({0.5f, 0.5f});
        stripe->setPosition({edSize.width * 0.5f, y});
        edContent->addChild(stripe);

        auto* lbl = CCLabelBMFont::create(c.title, "bigFont.fnt");
        lbl->limitLabelWidth(112.f, 0.30f, 0.1f);
        lbl->setAnchorPoint({0.f, 0.5f});
        lbl->setPosition({8.f, y});
        edContent->addChild(lbl);

        if (c.kind == ControlSpec::Slider) {
            auto* valLbl = CCLabelBMFont::create("", "bigFont.fnt");
            valLbl->setScale(0.28f);
            valLbl->setAnchorPoint({1.f, 0.5f});
            valLbl->setPosition({174.f, y});
            edContent->addChild(valLbl);

            auto* slider = SliderNode::create([this, mem = c.member, lo = c.minVal, hi = c.maxVal](SliderNode*, float v) {
                applyToSelected([mem, lo, hi, v](CustomEffect& eff) {
                    eff.*mem = std::clamp(static_cast<int>(std::round(v)), lo, hi);
                });
            });
            slider->setMin(static_cast<float>(c.minVal));
            slider->setMax(static_cast<float>(c.maxVal));
            slider->setSnapStep(1.f);
            slider->setScale(0.40f);
            slider->setContentWidth(86.f / slider->getScale());
            slider->setPosition({225.f, y});
            edContent->addChild(slider);

            sliders_.push_back({slider, valLbl, c.member, c.minVal, c.maxVal, c.suffix});
        } else if (c.kind == ControlSpec::Palette) {
            auto cycle = [this](int delta) {
                applyToSelected([delta](CustomEffect& eff) {
                    eff.palette = (eff.palette + delta + 6) % 6;
                });
            };
            auto* lSpr = CCSprite::createWithSpriteFrameName("navArrowBtn_001.png");
            lSpr->setFlipX(true);
            auto* lBtn = Button::createWithNode(lSpr, [cycle](auto*) { cycle(-1); });
            lBtn->setScale(0.22f);
            lBtn->setPosition({184.f, y});
            edContent->addChild(lBtn);

            paletteLabel_ = CCLabelBMFont::create("None", "bigFont.fnt");
            paletteLabel_->setScale(0.29f);
            paletteLabel_->setPosition({225.f, y});
            edContent->addChild(paletteLabel_);

            auto* rSpr = CCSprite::createWithSpriteFrameName("navArrowBtn_001.png");
            auto* rBtn = Button::createWithNode(rSpr, [cycle](auto*) { cycle(1); });
            rBtn->setScale(0.22f);
            rBtn->setPosition({266.f, y});
            edContent->addChild(rBtn);
        } else {
            invertCheck_ = CCSprite::createWithSpriteFrameName("GJ_checkOff_001.png");
            auto* btn = Button::createWithNode(invertCheck_, [this](auto*) {
                applyToSelected([](CustomEffect& eff) { eff.invert = !eff.invert; });
            });
            btn->setScale(0.42f);
            btn->setPosition({260.f, y});
            edContent->addChild(btn);
        }
    }
    editorScroll_->scrollToTop();

    randBtn_ = Button::createWithNode(createGeodeButton("Randomize", false, GeodeButtonSprite::Default), [this](auto*) {
        randomizeSelected();
    });
    randBtn_->setScale(0.50f);
    m_mainLayer->addChildAtPosition(randBtn_, Anchor::BottomLeft, {218.f, 22.f});

    useBtn_ = Button::createWithNode(createGeodeButton("Use", false, GeodeButtonSprite::Default), [this](auto*) {
        commitChanges(true);
        onClose(nullptr);
    });
    useBtn_->setScale(0.50f);
    m_mainLayer->addChildAtPosition(useBtn_, Anchor::BottomLeft, {318.f, 22.f});

    auto* saveBtn = Button::createWithNode(createGeodeButton("Save", false, GeodeButtonSprite::Default), [this](auto*) {
        commitChanges(false);
        onClose(nullptr);
    });
    saveBtn->setScale(0.50f);
    m_mainLayer->addChildAtPosition(saveBtn, Anchor::BottomLeft, {402.f, 22.f});

    const std::string targetName = initialSelect_.empty() ? gdopti::gpu::activeVisualFilterSetting() : initialSelect_;
    int initial = working_.empty() ? -1 : 0;
    for (size_t i = 0; i < working_.size(); ++i) {
        if (working_[i].name == targetName) { initial = static_cast<int>(i); break; }
    }
    selectIndex(initial);
    return true;
}

class VisualFilterSetting final : public SettingBaseValueV3<std::string> {
public:
    using SettingBaseValueV3::parseBaseProperties;

    static Result<std::shared_ptr<SettingV3>> parse(std::string key, std::string modID, const matjson::Value& json) {
        auto setting = std::make_shared<VisualFilterSetting>();
        GEODE_UNWRAP(setting->parseBaseProperties(std::move(key), std::move(modID), json));
        return Ok(std::static_pointer_cast<SettingV3>(setting));
    }

    SettingNodeV3* createNode(float width) override;
};

class VisualFilterNode final : public SettingValueNodeV3<VisualFilterSetting> {
    CCLabelBMFont* valueLabel_ = nullptr;
    Button* customBtn_ = nullptr;
    std::string customBtnName_;
    Button* leftBtn_ = nullptr;
    Button* rightBtn_ = nullptr;

    void cycle(int delta) {
        const auto names = gdopti::gpu::allVisualFilterNames();
        if (names.empty()) return;
        const auto cur = getValue();
        int idx = 0;
        for (size_t i = 0; i < names.size(); ++i) {
            if (names[i] == cur) { idx = static_cast<int>(i); break; }
        }
        const int next = (idx + delta + static_cast<int>(names.size())) % static_cast<int>(names.size());
        setValue(names[next], nullptr);
    }

    void rebuildCustomButton(const std::string& name) {
        if (customBtn_) {
            customBtn_->removeFromParent();
            customBtn_ = nullptr;
        }
        customBtnName_ = name;
        auto* spr = createGeodeButton(name, false, GeodeButtonSprite::Default);
        const float maxW = 108.f;
        const float scale = std::min(0.46f, spr->getContentWidth() > 0.f ? maxW / spr->getContentWidth() : 0.46f);
        customBtn_ = Button::createWithNode(spr, [name](auto*) {
            EffectStudioPopup::open(name);
        });
        customBtn_->setScale(scale);
        getButtonMenu()->addChildAtPosition(customBtn_, Anchor::Center, {0.f, 0.f});
    }

    bool init(std::shared_ptr<VisualFilterSetting> setting, float width) {
        if (!SettingValueNodeV3::init(std::move(setting), width)) return false;
        gFilterNodes.push_back(this);

        auto* menu = getButtonMenu();
        menu->setContentWidth(155.f);

        auto* lSpr = CCSprite::createWithSpriteFrameName("navArrowBtn_001.png");
        lSpr->setFlipX(true);
        leftBtn_ = Button::createWithNode(lSpr, [this](auto*) { cycle(-1); });
        leftBtn_->setScale(0.32f);
        menu->addChildAtPosition(leftBtn_, Anchor::Left, {8.f, 0.f});

        valueLabel_ = CCLabelBMFont::create("Off", "bigFont.fnt");
        valueLabel_->limitLabelWidth(112.f, 0.42f, 0.15f);
        menu->addChildAtPosition(valueLabel_, Anchor::Center, {0.f, 0.f});

        auto* rSpr = CCSprite::createWithSpriteFrameName("navArrowBtn_001.png");
        rightBtn_ = Button::createWithNode(rSpr, [this](auto*) { cycle(1); });
        rightBtn_->setScale(0.32f);
        menu->addChildAtPosition(rightBtn_, Anchor::Right, {-8.f, 0.f});

        updateState(nullptr);
        return true;
    }

    ~VisualFilterNode() override {
        std::erase(gFilterNodes, this);
    }

    void updateState(CCNode* invoker) override {
        SettingValueNodeV3::updateState(invoker);
        const bool enabled = getSetting()->shouldEnable();
        std::string cur = getValue();
        if (!gdopti::gpu::isKnownVisualFilter(cur)) cur = "Off";
        const bool isCustom = !gdopti::gpu::isBuiltInFilter(cur);

        if (valueLabel_) {
            valueLabel_->setVisible(!isCustom);
            if (!isCustom) {
                valueLabel_->setString(cur.c_str());
                valueLabel_->limitLabelWidth(112.f, 0.42f, 0.15f);
                valueLabel_->setOpacity(enabled ? 255 : 125);
            }
        }
        if (isCustom) {
            if (!customBtn_ || customBtnName_ != cur) rebuildCustomButton(cur);
            if (customBtn_) {
                customBtn_->setVisible(true);
                customBtn_->setEnabled(enabled);
                customBtn_->setOpacity(enabled ? 255 : 125);
            }
        } else if (customBtn_) {
            customBtn_->setVisible(false);
        }
        if (leftBtn_) { leftBtn_->setEnabled(enabled); leftBtn_->setOpacity(enabled ? 255 : 125); }
        if (rightBtn_) { rightBtn_->setEnabled(enabled); rightBtn_->setOpacity(enabled ? 255 : 125); }
    }

public:
    void syncFromSetting() {
        setValue(gdopti::gpu::activeVisualFilterSetting(), nullptr);
    }

    static VisualFilterNode* create(std::shared_ptr<VisualFilterSetting> setting, float width) {
        auto* node = new VisualFilterNode;
        if (!node->init(std::move(setting), width)) return delete node, nullptr;
        node->autorelease();
        return node;
    }
};

void refreshAllFilterNodes() {
    for (auto* node : gFilterNodes) {
        if (node) node->syncFromSetting();
    }
}

SettingNodeV3* VisualFilterSetting::createNode(float width) {
    return VisualFilterNode::create(std::static_pointer_cast<VisualFilterSetting>(shared_from_this()), width);
}

class EffectStudioSetting final : public SettingV3 {
public:
    static Result<std::shared_ptr<SettingV3>> parse(std::string key, std::string modID, const matjson::Value& json) {
        auto setting = std::make_shared<EffectStudioSetting>();
        auto root = checkJson(json, "EffectStudioSetting");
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

class EffectStudioNode final : public SettingNodeV3 {
    Button* openBtn_ = nullptr;

    bool init(std::shared_ptr<EffectStudioSetting> setting, float width) {
        if (!SettingNodeV3::init(std::move(setting), width)) return false;
        auto* spr = createGeodeButton("Open", false, GeodeButtonSprite::Default);
        openBtn_ = Button::createWithNode(spr, [](auto*) {
            EffectStudioPopup::open();
        });
        openBtn_->setScale(0.54f);
        getButtonMenu()->addChildAtPosition(openBtn_, Anchor::Right, {-28.f, 0.f});
        updateState(nullptr);
        return true;
    }

    void updateState(CCNode* invoker) override {
        SettingNodeV3::updateState(invoker);
        const bool enabled = getSetting()->shouldEnable();
        if (openBtn_) {
            openBtn_->setEnabled(enabled);
            openBtn_->setOpacity(enabled ? 255 : 125);
        }
    }

    void onCommit() override {}
    void onResetToDefault() override {}

public:
    bool hasUncommittedChanges() const override { return false; }
    bool hasNonDefaultValue() const override { return false; }

    static EffectStudioNode* create(std::shared_ptr<EffectStudioSetting> setting, float width) {
        auto* node = new EffectStudioNode;
        if (!node->init(std::move(setting), width)) return delete node, nullptr;
        node->autorelease();
        return node;
    }
};

SettingNodeV3* EffectStudioSetting::createNode(float width) {
    return EffectStudioNode::create(std::static_pointer_cast<EffectStudioSetting>(shared_from_this()), width);
}

}

namespace gdopti::gpu {

void loadCustomEffects() {
    if (gLoaded) return;
    gLoaded = true;
    auto res = geode::utils::file::readJson(effectsStorePath());
    if (res.isErr() || !res.unwrap().isArray()) return;
    for (const auto& item : res.unwrap().asArray().unwrap()) {
        if (auto eff = effectFromJson(item)) {
            auto e = eff.unwrap();
            e.name = makeUniqueName(e.name);
            gEffects.push_back(std::move(e));
        }
    }
}

const std::vector<CustomEffect>& customEffects() {
    loadCustomEffects();
    return gEffects;
}

const CustomEffect* findCustomEffect(std::string_view name) {
    loadCustomEffects();
    for (const auto& e : gEffects) {
        if (e.name == name) return &e;
    }
    return nullptr;
}

bool isBuiltInFilter(std::string_view name) {
    return std::ranges::find(kBuiltInFilterNames, name) != kBuiltInFilterNames.end();
}

bool isKnownVisualFilter(std::string_view name) {
    return isBuiltInFilter(name) || findCustomEffect(name) != nullptr;
}

std::vector<std::string> allVisualFilterNames() {
    loadCustomEffects();
    std::vector<std::string> names;
    names.reserve(kBuiltInFilterNames.size() + gEffects.size());
    for (auto n : kBuiltInFilterNames) names.emplace_back(n);
    for (const auto& e : gEffects) names.push_back(e.name);
    return names;
}

std::string activeVisualFilterSetting() {
    auto* mod = Mod::get();
    if (!mod) return "Off";
    if (auto setting = mod->getSetting("visual-filter")) {
        if (auto typed = std::dynamic_pointer_cast<VisualFilterSetting>(setting)) {
            return typed->getValue();
        }
    }
    return "Off";
}

void setActiveVisualFilterSetting(std::string_view name) {
    auto* mod = Mod::get();
    if (!mod) return;
    if (auto setting = mod->getSetting("visual-filter")) {
        if (auto typed = std::dynamic_pointer_cast<VisualFilterSetting>(setting)) {
            typed->setValue(std::string(name));
        }
    }
}

void onVisualFilterConfigChanged(std::function<void()> callback) {
    gConfigListeners.push_back(std::move(callback));
}

void notifyVisualFilterConfigChanged() {
    for (auto& cb : gConfigListeners) {
        if (cb) cb();
    }
}

void openEffectStudio(std::string_view initialSelect) {
    EffectStudioPopup::open(std::string(initialSelect));
}

}

$execute {
    auto* mod = Mod::get();
    if (auto r = mod->registerCustomSettingType("visual-filter", &VisualFilterSetting::parse); !r) {
        log::error("Visual Filter setting registration failed: {}", r.unwrapErr());
    }
    if (auto r = mod->registerCustomSettingType("effect-studio", &EffectStudioSetting::parse); !r) {
        log::error("Effect Studio setting registration failed: {}", r.unwrapErr());
    }
    gdopti::gpu::loadCustomEffects();
    SettingChangedEventV3(mod, "visual-filter").listen([](std::shared_ptr<SettingV3>) {
        gdopti::gpu::notifyVisualFilterConfigChanged();
    }).leak();
}
