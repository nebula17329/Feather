#include "FrameExtrapolation.hpp"
#include "Benchmark.hpp"
#include "MiniStatsHud.hpp"
#include "gpu/LivePixelDiff.hpp"
#include "gpu/RendererAccess.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/GJGroundLayer.hpp>
#include <Geode/binding/GJMGLayer.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/HardStreak.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/binding/PlayerObject.hpp>
#include <Geode/loader/GameEvent.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/Style.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace geode::prelude;

namespace gdopti::extrap {
namespace {

constexpr double kBaseTickSec = 1.0 / 240.0;
constexpr double kAlphaEpsilon = 1e-4;
constexpr float kCameraPosSnapPerTick = 120.0f;
constexpr float kCameraZoomSnapPerTick = 0.25f;
constexpr float kCameraAngleSnapPerTick = 25.0f;
constexpr float kPlayerPosSnapPerTick = 60.0f;
constexpr float kPlayerRotSnapPerTick = 45.0f;
constexpr float kObjPosSnapPerTick = 80.0f;
constexpr float kObjRotSnapPerTick = 45.0f;
constexpr float kObjScaleSnapPerTick = 0.5f;

#ifdef GEODE_IS_WINDOWS
constexpr const char* kDismissMhProPopupKey = "dismiss-mh-pro-extrap-popup";
bool gPopupShownThisSession = false;
#endif

std::atomic<bool> gSettingEnabled{false};
std::atomic<bool> gModEnabled{true};
bool gLaunchOverride = false;
bool gDiagnostics = false;

float wrapAngleDelta(float delta) {
    while (delta > 180.0f) delta -= 360.0f;
    while (delta < -180.0f) delta += 360.0f;
    return delta;
}

float wrapPeriodicDelta(float delta, float period) {
    if (period <= 1.0f || !std::isfinite(period)) return delta;
    if (delta > period * 0.5f) delta -= period;
    else if (delta < -period * 0.5f) delta += period;
    return delta;
}

struct NodePose {
    bool valid = false;
    CCPoint pos{};
    float scaleX = 1.0f;
    float scaleY = 1.0f;
};

struct GroundPose {
    NodePose layer{};
    bool hasG1 = false;
    CCPoint g1Pos{};
    bool hasG2 = false;
    CCPoint g2Pos{};
    float texWidth = 0.0f;
};

struct PlayerPose {
    bool valid = false;
    CCPoint pos{};
    CCPoint mPos{};
    float nodeRot = 0.0f;
    float mainRot = 0.0f;
    bool isDead = false;
    bool isHidden = false;
    bool isDart = false;
};

struct TickSnapshot {
    bool valid = false;
    CCPoint camPos{};
    float camZoom = 1.0f;
    float camAngle = 0.0f;
    float flipProgress = 0.0f;
    float cameraFlip = 1.0f;
    float timeWarp = 1.0f;
    NodePose objectLayer{};
    NodePose bg{};
    float bgWrapWidth = 0.0f;
    GroundPose ground1{};
    GroundPose ground2{};
    GroundPose mg{};
    PlayerPose p1{};
    PlayerPose p2{};
    bool dualMode = false;
};

struct CpuObjEntry {
    CCPoint pos{};
    float rotX = 0.0f, rotY = 0.0f;
    float scaleX = 1.0f, scaleY = 1.0f;
    uint32_t lastTick = 0;
};

struct MovingCpuObj {
    GameObject* obj = nullptr;
    CCPoint dPos{};
    float dRotX = 0.0f;
    float dRotY = 0.0f;
    float dScaleX = 0.0f;
    float dScaleY = 0.0f;
};

struct SavedSprite {
    CCSprite* sprite = nullptr;
    CCPoint pos{};
    float rotX = 0.0f, rotY = 0.0f;
    float scaleX = 1.0f, scaleY = 1.0f;
};

struct VisAnchor {
    bool valid = false;
    CCPoint camPos{};
    CCPoint camLastPos{};
    CCPoint p1Pos{};
    struct SampleObj {
        GameObject* obj = nullptr;
        double x = 0.0;
        double y = 0.0;
    };
    std::vector<SampleObj> sampleObjs;
};

struct ExtrapState {
    PlayLayer* layer = nullptr;
    TickSnapshot prev{};
    TickSnapshot curr{};
    VisAnchor vis{};
    uint32_t tickId = 0;
    int ticksRan = 1;
    int snapFrames = 0;
    int snapP1Frames = 0;
    int snapP2Frames = 0;
    double pendingAlpha = 0.0;
    double pendingSubTickSec = 0.0;
    bool activeForDraw = false;
    double drawAlpha = 0.0;
    double drawSubTickSec = 0.0;
    bool externalActive = false;
    bool externalObservedInLevel = false;
    uint32_t noExternalFrames = 0;
    bool mhProDetected = false;
    bool mhProPopupArmed = false;
    ExtrapStatus lastReportedHudStatus = ExtrapStatus::Off;

    std::unordered_map<GameObject*, CpuObjEntry> cpuHistory;

    struct CpuSlot {
        GameObject* object = nullptr;
        CpuObjEntry* entry = nullptr;
    };
    std::vector<CpuSlot> cpuSlots;
    std::vector<MovingCpuObj> movingCpu;
    std::vector<SavedSprite> savedCpu;

    uint64_t diagDraws = 0;
    uint64_t diagApplied = 0;
    uint64_t diagZeroTickApplied = 0;
    uint64_t diagYieldedExternal = 0;
    uint64_t diagCpuMovedTotal = 0;

    void resetHistory() {
        prev = {};
        curr = {};
        vis = {};
        ticksRan = 1;
        snapFrames = 2;
        snapP1Frames = 0;
        snapP2Frames = 0;
        pendingAlpha = 0.0;
        pendingSubTickSec = 0.0;
        cpuSlots.clear();
        cpuHistory.clear();
        movingCpu.clear();
        savedCpu.clear();
    }

    void clearAll() {
        resetHistory();
        layer = nullptr;
        tickId = 0;
        activeForDraw = false;
        drawAlpha = 0.0;
        drawSubTickSec = 0.0;
        externalActive = false;
        externalObservedInLevel = false;
        noExternalFrames = 0;
        mhProDetected = false;
        mhProPopupArmed = false;
        lastReportedHudStatus = ExtrapStatus::Off;
        diagDraws = 0;
        diagApplied = 0;
        diagZeroTickApplied = 0;
        diagYieldedExternal = 0;
        diagCpuMovedTotal = 0;
    }
};

ExtrapState gState;

#ifdef GEODE_IS_WINDOWS
class MhProExtrapPopup final : public GeodePopup {
    CCSprite* checkSprite_ = nullptr;
    bool dontShowAgain_ = false;

    bool init() override {
        if (!GeodePopup::init(378.f, 212.f)) return false;
        setTitle("MegaHack Extrapolation Pro", "goldFont.fnt", 0.62f, 16.f);

        auto* body = CCLabelBMFont::create(
            "MegaHack's Frame Extrapolation Pro shifts native objects in a way that\n"
            "can cause slight visual mismatches with Feather's GPU renderer.\n\n"
            "For the cleanest results, switch MegaHack to Frame Extrapolation Classic,\n"
            "or disable it in MegaHack and turn on Feather's built-in Frame Extrapolation\n"
            "under Feather's General settings.",
            "chatFont.fnt"
        );
        body->setAlignment(kCCTextAlignmentCenter);
        body->limitLabelWidth(342.f, 0.66f, 0.35f);
        body->setColor({230, 235, 245});
        m_mainLayer->addChildAtPosition(body, Anchor::Center, {0.f, 14.f});

        checkSprite_ = CCSprite::createWithSpriteFrameName("GJ_checkOff_001.png");
        checkSprite_->setScale(0.62f);
        auto* checkBtn = Button::createWithNode(checkSprite_, [this](auto*) {
            dontShowAgain_ = !dontShowAgain_;
            checkSprite_->setDisplayFrame(CCSpriteFrameCache::get()->spriteFrameByName(
                dontShowAgain_ ? "GJ_checkOn_001.png" : "GJ_checkOff_001.png"));
        });
        checkBtn->setID("dont-show-again-toggle");
        m_mainLayer->addChildAtPosition(checkBtn, Anchor::Bottom, {-52.f, 52.f});

        auto* checkLabel = CCLabelBMFont::create("Don't show again", "bigFont.fnt");
        checkLabel->setScale(0.36f);
        checkLabel->setAnchorPoint({0.f, 0.5f});
        m_mainLayer->addChildAtPosition(checkLabel, Anchor::Bottom, {-34.f, 52.f});

        auto* okSpr = createGeodeButton("OK", false, GeodeButtonSprite::Default);
        auto* okBtn = Button::createWithNode(okSpr, [this](auto*) { onClose(nullptr); });
        okBtn->setScale(0.56f);
        okBtn->setID("mh-pro-popup-ok");
        m_mainLayer->addChildAtPosition(okBtn, Anchor::Bottom, {0.f, 22.f});

        return true;
    }

    void onClose(CCObject* sender) override {
        if (dontShowAgain_) {
            Mod::get()->setSavedValue(kDismissMhProPopupKey, true);
        }
        GeodePopup::onClose(sender);
    }

public:
    static void open() {
        auto* popup = new MhProExtrapPopup;
        if (!popup->init()) return delete popup;
        popup->autorelease();
        popup->show();
    }
};

const char* probeMegaHackExtrapConfig() {
    auto* mh = Loader::get()->getLoadedMod("absolllute.megahack");
    if (!mh) return "";
    const auto cfgPath = std::filesystem::path(mh->getSaveDir().native()) / "v9" / "hackpro.json";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(cfgPath, ec)) return "Off";
    std::ifstream in(cfgPath, std::ios::binary);
    if (!in) return "Off";
    auto parsed = matjson::parse(in);
    if (!parsed) return "Off";
    const auto& root = *parsed;
    const auto profileName = root["PROFILE"].asString().unwrapOr("DEFAULT");
    const auto& profiles = root["PROFILES"];
    if (!profiles.isObject() || !profiles.contains(profileName)) return "Off";
    const auto& active = profiles[profileName];
    if (!active.isArray()) return "Off";
    bool hasClassic = false;
    for (const auto& item : active) {
        const auto s = item.asString().unwrapOr("");
        if (s == "DISPLAY/HACK_FRAME_EXTRAPOLATION_PRO") return "Pro";
        if (s == "DISPLAY/HACK_FRAME_EXTRAPOLATION") hasClassic = true;
    }
    return hasClassic ? "Classic" : "Off";
}

bool isMegaHackProConfigured() {
    return std::string_view(probeMegaHackExtrapConfig()) == "Pro";
}

void maybeShowMhProPopupOnMenu() {
    if (gPopupShownThisSession) return;
    if (!gModEnabled.load(std::memory_order_relaxed)) return;
    if (Mod::get()->getSavedValue<bool>(kDismissMhProPopupKey, false)) return;
    if (benchmark::fullRun() || Mod::get()->getLaunchFlag("frame-only")) return;
    if (!isMegaHackProConfigured()) return;
    log::info("Detected MegaHack Frame Extrapolation Pro on main menu; showing one-time notice");
    gPopupShownThisSession = true;
    Loader::get()->queueInMainThread([] {
        if (Mod::get()->getSavedValue<bool>(kDismissMhProPopupKey, false)) return;
        MhProExtrapPopup::open();
    });
}

void maybeShowMhProPopup(bool pauseIfPlaying) {
    if (!gState.mhProPopupArmed) return;
    gState.mhProPopupArmed = false;
    if (gPopupShownThisSession) return;
    if (!gModEnabled.load(std::memory_order_relaxed)) return;
    if (Mod::get()->getSavedValue<bool>(kDismissMhProPopupKey, false)) return;
    if (benchmark::fullRun() || Mod::get()->getLaunchFlag("frame-only")) return;
    gPopupShownThisSession = true;
    Loader::get()->queueInMainThread([pauseIfPlaying] {
        if (Mod::get()->getSavedValue<bool>(kDismissMhProPopupKey, false)) return;
        if (pauseIfPlaying) {
            if (auto* pl = PlayLayer::get(); pl && !pl->m_isPaused && !pl->m_hasCompletedLevel) {
                pl->pauseGame(false);
            }
        }
        MhProExtrapPopup::open();
    });
}

#else
const char* probeMegaHackExtrapConfig() { return ""; }
void maybeShowMhProPopup(bool) {}
#endif

NodePose sampleLayer(CCNode* node) {
    if (!node) return {};
    return {true, node->getPosition(), node->getScaleX(), node->getScaleY()};
}

GroundPose sampleGround(auto* g) {
    GroundPose out;
    if (!g) return out;
    out.layer = sampleLayer(g);
    out.texWidth = g->m_textureWidth;
    if (g->m_ground1Sprite) {
        out.hasG1 = true;
        out.g1Pos = g->m_ground1Sprite->getPosition();
    }
    if (g->m_ground2Sprite) {
        out.hasG2 = true;
        out.g2Pos = g->m_ground2Sprite->getPosition();
    }
    return out;
}

PlayerPose samplePlayer(PlayerObject* p) {
    PlayerPose out;
    if (!p) return out;
    out.valid = true;
    out.pos = p->getPosition();
    out.mPos = p->m_position;
    out.nodeRot = p->getRotation();
    out.mainRot = p->m_mainLayer ? p->m_mainLayer->getRotation() : 0.0f;
    out.isDead = p->m_isDead;
    out.isHidden = p->m_isHidden;
    out.isDart = p->m_isDart;
    return out;
}

TickSnapshot sampleTickSnapshot(PlayLayer* layer) {
    TickSnapshot snap;
    if (!layer) return snap;
    const auto& gs = layer->m_gameState;
    snap.valid = true;
    snap.camPos = gs.m_cameraPosition;
    snap.camZoom = gs.m_cameraZoom;
    snap.camAngle = gs.m_cameraAngle;
    snap.flipProgress = gs.m_levelFlipProgress;
    snap.cameraFlip = layer->m_cameraFlip;
    snap.timeWarp = gs.m_timeWarp;
    snap.objectLayer = sampleLayer(layer->m_objectLayer);
    snap.bg = sampleLayer(layer->m_background);
    if (snap.bg.valid) snap.bgWrapWidth = gs.m_backgroundWidth * snap.bg.scaleX;
    snap.ground1 = sampleGround(layer->m_groundLayer);
    snap.ground2 = sampleGround(layer->m_groundLayer2);
    snap.mg = sampleGround(layer->m_middleground);
    snap.p1 = samplePlayer(layer->m_player1);
    snap.dualMode = gs.m_isDualMode;
    if (snap.dualMode) snap.p2 = samplePlayer(layer->m_player2);
    return snap;
}

void updateCpuObjectsOnTick(PlayLayer* layer, int ticksRan, bool snapped) {
    gState.movingCpu.clear();
    const auto* gpu = gpu::activeRenderer();
    const auto& active = layer->m_activeObjects;
    const size_t rawCount = std::min<size_t>(std::max(0, layer->m_activeObjectsCount), active.size());
    const uint32_t tid = gState.tickId;
    const float invTicks = 1.0f / static_cast<float>(std::max(1, ticksRan));

    auto& slots = gState.cpuSlots;
    slots.resize(rawCount);

    constexpr size_t lookahead = 16;
    for (size_t i = 0; i < rawCount; ++i) {
        if (i + lookahead < rawCount) {
            if (const auto* ahead = active[i + lookahead]) {
                __builtin_prefetch(&ahead->m_bVisible);
                __builtin_prefetch(&ahead->m_uID);
                __builtin_prefetch(&ahead->m_obPosition);
                __builtin_prefetch(&ahead->m_isGroupDisabled);
                __builtin_prefetch(&ahead->m_objectType);
                __builtin_prefetch(&ahead->m_isTrigger);
                __builtin_prefetch(&ahead->m_isHide);
                const auto& next = slots[rawCount - 1 - (i + lookahead)];
                if (next.entry) __builtin_prefetch(next.entry);
            }
        }
        auto* obj = active[i];
        if (!obj || !obj->m_bVisible || obj->m_isTrigger || obj->m_isHide ||
            obj->m_isGroupDisabled || obj->m_isGroupDisabledTemp ||
            obj->m_objectType == GameObjectType::Modifier || (gpu && gpu->ownsExtrapolationRoot(obj))) continue;

        const auto pos = obj->m_obPosition;
        if (!std::isfinite(pos.x) || !std::isfinite(pos.y)) continue;
        auto& slot = slots[rawCount - 1 - i];
        if (slot.object != obj) slot = {obj, &gState.cpuHistory[obj]};
        auto& entry = *slot.entry;
        if (pos.x == entry.pos.x && pos.y == entry.pos.y &&
            obj->m_fRotationX == entry.rotX && obj->m_fRotationY == entry.rotY &&
            obj->m_fScaleX == entry.scaleX && obj->m_fScaleY == entry.scaleY) {
            entry.lastTick = tid;
            continue;
        }

        const auto prev = std::exchange(entry, CpuObjEntry{
            pos, obj->m_fRotationX, obj->m_fRotationY, obj->m_fScaleX, obj->m_fScaleY, tid});
        if (snapped || !prev.lastTick || prev.lastTick + 1u != tid) continue;
        const float dx = (pos.x - prev.pos.x) * invTicks;
        const float dy = (pos.y - prev.pos.y) * invTicks;
        const float dRotX = wrapAngleDelta(entry.rotX - prev.rotX) * invTicks;
        const float dRotY = wrapAngleDelta(entry.rotY - prev.rotY) * invTicks;
        const float dScaleX = (entry.scaleX - prev.scaleX) * invTicks;
        const float dScaleY = (entry.scaleY - prev.scaleY) * invTicks;

        const bool posMoved = (dx != 0.0f || dy != 0.0f);
        const bool rotMoved = (dRotX != 0.0f || dRotY != 0.0f);
        const bool scaleMoved = (dScaleX != 0.0f || dScaleY != 0.0f);
        if (!posMoved && !rotMoved && !scaleMoved) continue;

        MovingCpuObj m;
        m.obj = obj;
        if (posMoved && std::fabs(dx) <= kObjPosSnapPerTick && std::fabs(dy) <= kObjPosSnapPerTick) {
            m.dPos = CCPoint{dx, dy};
        }
        if (rotMoved && std::fabs(dRotX) <= kObjRotSnapPerTick && std::fabs(dRotY) <= kObjRotSnapPerTick) {
            m.dRotX = dRotX;
            m.dRotY = dRotY;
        }
        if (scaleMoved && std::fabs(dScaleX) <= kObjScaleSnapPerTick && std::fabs(dScaleY) <= kObjScaleSnapPerTick) {
            m.dScaleX = dScaleX;
            m.dScaleY = dScaleY;
        }
        if (m.dPos.x != 0.0f || m.dPos.y != 0.0f || m.dRotX != 0.0f || m.dRotY != 0.0f ||
            m.dScaleX != 0.0f || m.dScaleY != 0.0f) {
            gState.movingCpu.push_back(m);
        }
    }

    if ((tid & 63u) == 0u && gState.cpuHistory.size() > rawCount * 2u + 256u) {

        slots.clear();
        std::erase_if(gState.cpuHistory, [tid](const auto& kv) {
            return tid - kv.second.lastTick > 4u;
        });
    }
}

void detectExternalExtrapolation(PlayLayer* layer) {
    gState.externalActive = false;
    if (!gState.vis.valid || !layer) return;
    const auto& gs = layer->m_gameState;
    const CCPoint p1Pos = layer->m_player1 ? layer->m_player1->m_position : CCPoint{};

    const bool camShifted =
        gs.m_cameraPosition.x != gState.vis.camPos.x ||
        gs.m_cameraPosition.y != gState.vis.camPos.y ||
        gs.m_cameraLastPosition.x != gState.vis.camLastPos.x ||
        gs.m_cameraLastPosition.y != gState.vis.camLastPos.y;
    const bool p1Shifted = p1Pos.x != gState.vis.p1Pos.x || p1Pos.y != gState.vis.p1Pos.y;

    if (!camShifted && !p1Shifted) {
        if (gState.externalObservedInLevel && ++gState.noExternalFrames >= 12u) {
            gState.externalObservedInLevel = false;
            gState.mhProDetected = false;
        }
        return;
    }
    gState.externalActive = true;
    gState.externalObservedInLevel = true;
    gState.noExternalFrames = 0;
    if (gDiagnostics && gState.diagYieldedExternal < 3) {
        log::info("Frame Extrapolation external-yield sample: camShifted={} ({},{} vs {},{}) last=({},{} vs {},{}) p1Shifted={} ({},{} vs {},{})",
                  camShifted, gs.m_cameraPosition.x, gs.m_cameraPosition.y, gState.vis.camPos.x, gState.vis.camPos.y,
                  gs.m_cameraLastPosition.x, gs.m_cameraLastPosition.y, gState.vis.camLastPos.x, gState.vis.camLastPos.y,
                  p1Shifted, p1Pos.x, p1Pos.y, gState.vis.p1Pos.x, gState.vis.p1Pos.y);
    }

#ifdef GEODE_IS_WINDOWS
    if (!gState.mhProDetected) {
        for (const auto& s : gState.vis.sampleObjs) {
            if (s.obj->m_positionX != s.x || s.obj->m_positionY != s.y) {
                notifyExternalMovingShift();
                break;
            }
        }
    }
#endif
}

CCPoint expectedObjectLayerPos(CCPoint camPos, float zoom, float cameraFlip, float winWidth) {
    if (cameraFlip == -1.0f) {
        return {camPos.x * zoom + winWidth, -camPos.y * zoom};
    }
    return {-camPos.x * zoom, -camPos.y * zoom};
}

void applySpriteDelta(CCSprite* sprite, CCPoint pos, float rx, float ry, float sx, float sy) {
    auto& saved = gState.savedCpu.emplace_back(sprite, sprite->m_obPosition,
        sprite->m_fRotationX, sprite->m_fRotationY, sprite->m_fScaleX, sprite->m_fScaleY);
    if (pos.x != 0.0f || pos.y != 0.0f) {
        sprite->CCSprite::setPosition({saved.pos.x + pos.x, saved.pos.y + pos.y});
    }
    if (rx != 0.0f) sprite->setRotationX(saved.rotX + rx);
    if (ry != 0.0f) sprite->setRotationY(saved.rotY + ry);
    if (sx != 0.0f) sprite->setScaleX(saved.scaleX + sx);
    if (sy != 0.0f) sprite->setScaleY(saved.scaleY + sy);
}

void restoreSprite(const SavedSprite& saved) {
    auto* sprite = saved.sprite;

    sprite->CCSprite::setPosition(saved.pos);
    sprite->setRotationX(saved.rotX);
    sprite->setRotationY(saved.rotY);
    sprite->setScaleX(saved.scaleX);
    sprite->setScaleY(saved.scaleY);
}

struct DrawExtrapScope {
    PlayLayer* layer = nullptr;
    bool applied = false;
    bool gpuApplied = false;

    CCPoint savedCamPos{};
    float savedCamZoom = 1.0f;
    float savedCamAngle = 0.0f;
    float savedFlipProgress = 0.0f;
    bool savedObjLayer = false;
    CCPoint savedObjPos{};
    float savedObjScaleX = 1.0f;
    float savedObjScaleY = 1.0f;

    NodePose savedBg{};

    GroundPose savedG1{};
    GroundPose savedG2{};
    GroundPose savedMg{};

    struct SavedPlayer {
        PlayerObject* p = nullptr;
        CCPoint pos{};
        CCPoint mPos{};
        float nodeRot = 0.0f;
        float mainRot = 0.0f;
        bool hasWave = false;
        CCPoint wavePoint{};
    };
    SavedPlayer savedP1{};
    SavedPlayer savedP2{};

    explicit DrawExtrapScope(PlayLayer* pl) : layer(pl) {
        if (!pl || pl != gState.layer) return;
        if (gDiagnostics) ++gState.diagDraws;

        detectExternalExtrapolation(pl);
        const auto curSt = currentStatus();
        if (curSt != gState.lastReportedHudStatus) {
            gState.lastReportedHudStatus = curSt;
            gdopti::refreshMiniStatsHud();
        }
        if (gState.externalActive) {
            if (gDiagnostics) ++gState.diagYieldedExternal;
            return;
        }
        if (!isEnabled() || gpu::isLivePixelDiffActive()) return;
        if (pl->m_isPaused || pl->m_hasCompletedLevel) return;
        if (!gState.prev.valid || !gState.curr.valid || gState.snapFrames > 0) return;
        const double alpha = gState.pendingAlpha;
        if (std::fabs(alpha) < kAlphaEpsilon) return;

        const float scale = static_cast<float>(alpha / static_cast<double>(std::max(1, gState.ticksRan)));
        const auto& prev = gState.prev;
        const auto& curr = gState.curr;
        auto& gs = pl->m_gameState;

        savedCamPos = gs.m_cameraPosition;
        savedCamZoom = gs.m_cameraZoom;
        savedCamAngle = gs.m_cameraAngle;
        savedFlipProgress = gs.m_levelFlipProgress;

        CCPoint extrapCamPos = savedCamPos;
        float extrapZoom = savedCamZoom;
        float extrapAngle = savedCamAngle;
        const bool sameFlip = prev.cameraFlip == curr.cameraFlip;
        if (sameFlip) {
            const float dx = curr.camPos.x - prev.camPos.x;
            const float dy = curr.camPos.y - prev.camPos.y;
            const float invT = 1.0f / static_cast<float>(std::max(1, gState.ticksRan));
            if (std::fabs(dx) * invT <= kCameraPosSnapPerTick &&
                std::fabs(dy) * invT <= kCameraPosSnapPerTick) {
                extrapCamPos = CCPoint{savedCamPos.x + dx * scale, savedCamPos.y + dy * scale};
            }
            const float dz = curr.camZoom - prev.camZoom;
            if (std::fabs(dz) * invT <= kCameraZoomSnapPerTick) {
                extrapZoom = std::max(0.05f, savedCamZoom + dz * scale);
            }
            const float da = wrapAngleDelta(curr.camAngle - prev.camAngle);
            if (std::fabs(da) * invT <= kCameraAngleSnapPerTick) {
                extrapAngle = savedCamAngle + da * scale;
            }
        }
        gs.m_cameraPosition = extrapCamPos;
        gs.m_cameraZoom = extrapZoom;
        gs.m_cameraAngle = extrapAngle;

        if (curr.flipProgress > 0.0f && curr.flipProgress < 1.0f &&
            prev.flipProgress > 0.0f && prev.flipProgress < 1.0f) {
            const float df = curr.flipProgress - prev.flipProgress;
            gs.m_levelFlipProgress = std::clamp(savedFlipProgress + df * scale, 0.001f, 0.999f);
        }

        if (pl->m_objectLayer && curr.objectLayer.valid) {
            savedObjLayer = true;
            savedObjPos = pl->m_objectLayer->getPosition();
            savedObjScaleX = pl->m_objectLayer->getScaleX();
            savedObjScaleY = pl->m_objectLayer->getScaleY();
            const float winW = CCDirector::get()->getWinSize().width;
            const CCPoint baseNow = expectedObjectLayerPos(savedCamPos, savedCamZoom, curr.cameraFlip, winW);
            const CCPoint shakeNow = {savedObjPos.x - baseNow.x, savedObjPos.y - baseNow.y};
            const float zoomRatio = savedCamZoom > 1e-4f ? (extrapZoom / savedCamZoom) : 1.0f;
            const CCPoint baseExtrap = expectedObjectLayerPos(extrapCamPos, extrapZoom, curr.cameraFlip, winW);
            const CCPoint newObjPos = {baseExtrap.x + shakeNow.x * zoomRatio, baseExtrap.y + shakeNow.y * zoomRatio};
            const float newSX = curr.cameraFlip * extrapZoom;
            const float newSY = extrapZoom;
            auto syncLayer = [&](CCLayer* l) {
                if (!l) return;
                l->setScaleX(newSX);
                l->setScaleY(newSY);
                l->setPosition(newObjPos);
            };
            syncLayer(pl->m_objectLayer);
            syncLayer(pl->m_inShaderObjectLayer);
            syncLayer(pl->m_aboveShaderObjectLayer);
        }

        const float invTicks = 1.0f / static_cast<float>(std::max(1, gState.ticksRan));

        auto layerScale = [&](float base, float from, float to) {
            const float delta = to - from;
            if (from * to <= 0.0f || base * to <= 0.0f ||
                std::fabs(delta) * invTicks > kCameraZoomSnapPerTick) return base;
            const float value = base + delta * scale;
            return base < 0.0f ? std::min(-0.05f, value) : std::max(0.05f, value);
        };
        auto applyLayer = [&](CCNode* node, const NodePose& from, const NodePose& to, NodePose& saved, float wrapWidth) {
            if (!node || !from.valid || !to.valid || !sameFlip) return;
            saved = sampleLayer(node);
            const float dx = wrapPeriodicDelta(to.pos.x - from.pos.x, wrapWidth);
            const float dy = to.pos.y - from.pos.y;
            if (std::fabs(dx) * invTicks <= kCameraPosSnapPerTick && std::fabs(dy) * invTicks <= kCameraPosSnapPerTick) {
                node->setPosition({saved.pos.x + dx * scale, saved.pos.y + dy * scale});
            }
            node->setScaleX(layerScale(saved.scaleX, from.scaleX, to.scaleX));
            node->setScaleY(layerScale(saved.scaleY, from.scaleY, to.scaleY));
        };
        applyLayer(pl->m_background, prev.bg, curr.bg, savedBg, curr.bgWrapWidth);

        auto applyGroundLike = [&](auto* g, const GroundPose& gp, const GroundPose& gc, GroundPose& saved) {
            applyLayer(g, gp.layer, gc.layer, saved.layer, 0.0f);
            if (!saved.layer.valid) return;
            if (g->m_ground1Sprite && gp.hasG1 && gc.hasG1) {
                saved.hasG1 = true;
                saved.g1Pos = g->m_ground1Sprite->getPosition();
                const float dx = wrapPeriodicDelta(gc.g1Pos.x - gp.g1Pos.x, gc.texWidth);
                const float dy = gc.g1Pos.y - gp.g1Pos.y;
                if (std::fabs(dx) * invTicks <= kCameraPosSnapPerTick && std::fabs(dy) * invTicks <= kCameraPosSnapPerTick) {
                    g->m_ground1Sprite->setPosition({saved.g1Pos.x + dx * scale, saved.g1Pos.y + dy * scale});
                }
            }
            if (g->m_ground2Sprite && gp.hasG2 && gc.hasG2) {
                saved.hasG2 = true;
                saved.g2Pos = g->m_ground2Sprite->getPosition();
                const float dx = wrapPeriodicDelta(gc.g2Pos.x - gp.g2Pos.x, gc.texWidth);
                const float dy = gc.g2Pos.y - gp.g2Pos.y;
                if (std::fabs(dx) * invTicks <= kCameraPosSnapPerTick && std::fabs(dy) * invTicks <= kCameraPosSnapPerTick) {
                    g->m_ground2Sprite->setPosition({saved.g2Pos.x + dx * scale, saved.g2Pos.y + dy * scale});
                }
            }
        };
        applyGroundLike(pl->m_groundLayer, prev.ground1, curr.ground1, savedG1);
        applyGroundLike(pl->m_groundLayer2, prev.ground2, curr.ground2, savedG2);
        applyGroundLike(pl->m_middleground, prev.mg, curr.mg, savedMg);

        auto applyPlayer = [&](PlayerObject* p, const PlayerPose& pp, const PlayerPose& pc, bool snapP, SavedPlayer& sp) {
            if (!p || !pp.valid || !pc.valid || snapP) return;
            if (p->m_isDead || p->m_isHidden || pp.isDead || pp.isHidden) return;
            sp.p = p;
            sp.pos = p->getPosition();
            sp.mPos = p->m_position;
            sp.nodeRot = p->getRotation();
            sp.mainRot = p->m_mainLayer ? p->m_mainLayer->getRotation() : 0.0f;

            const float invT = 1.0f / static_cast<float>(std::max(1, gState.ticksRan));
            const float dx = pc.pos.x - pp.pos.x;
            const float dy = pc.pos.y - pp.pos.y;
            CCPoint newPos = sp.pos;
            if (std::fabs(dx) * invT <= kPlayerPosSnapPerTick && std::fabs(dy) * invT <= kPlayerPosSnapPerTick) {
                newPos = CCPoint{sp.pos.x + dx * scale, sp.pos.y + dy * scale};
                p->CCNode::setPosition(newPos);
                p->m_position = CCPoint{sp.mPos.x + (pc.mPos.x - pp.mPos.x) * scale,
                                        sp.mPos.y + (pc.mPos.y - pp.mPos.y) * scale};
            }
            const float dNodeRot = wrapAngleDelta(pc.nodeRot - pp.nodeRot);
            if (std::fabs(dNodeRot) * invT <= kPlayerRotSnapPerTick && dNodeRot != 0.0f) {
                p->CCNode::setRotation(sp.nodeRot + dNodeRot * scale);
            }
            if (p->m_mainLayer) {
                const float dMainRot = wrapAngleDelta(pc.mainRot - pp.mainRot);
                if (std::fabs(dMainRot) * invT <= kPlayerRotSnapPerTick && dMainRot != 0.0f) {
                    p->m_mainLayer->setRotation(sp.mainRot + dMainRot * scale);
                }
            }
            if (p->m_isDart && p->m_waveTrail && p->m_waveTrail->m_drawStreak &&
                (newPos.x != sp.pos.x || newPos.y != sp.pos.y)) {
                sp.hasWave = true;
                sp.wavePoint = p->m_waveTrail->m_currentPoint;
                p->m_waveTrail->m_currentPoint = newPos;
                p->m_waveTrail->updateStroke(0.0f);
            }
        };
        applyPlayer(pl->m_player1, prev.p1, curr.p1, gState.snapP1Frames > 0, savedP1);
        if (gs.m_isDualMode && prev.dualMode && curr.dualMode) {
            applyPlayer(pl->m_player2, prev.p2, curr.p2, gState.snapP2Frames > 0, savedP2);
        }

        gState.savedCpu.clear();
        const float fAlpha = static_cast<float>(alpha);
        const auto& moving = gState.movingCpu;
        constexpr size_t lookahead = 12;
        for (size_t i = 0; i < moving.size(); ++i) {
            if (i + lookahead < moving.size()) {
                auto* next = moving[i + lookahead].obj;
                __builtin_prefetch(&next->m_obPosition);
                __builtin_prefetch(&next->m_bTransformDirty);
                __builtin_prefetch(&next->m_colorSprite);
                __builtin_prefetch(&next->m_glowSprite);
            }
            const auto& m = moving[i];
            auto* obj = m.obj;
            const CCPoint offset{m.dPos.x * fAlpha, m.dPos.y * fAlpha};
            const auto apply = [&](CCSprite* sprite) {
                applySpriteDelta(sprite, offset, m.dRotX * fAlpha, m.dRotY * fAlpha,
                                 m.dScaleX * fAlpha, m.dScaleY * fAlpha);
            };
            apply(obj);
            for (auto* child : {obj->m_colorSprite, obj->m_glowSprite}) {
                if (child && child != obj && child->getParent() != obj) apply(child);
            }
        }
        if (gDiagnostics) gState.diagCpuMovedTotal += moving.size();

        gState.activeForDraw = true;
        gState.drawAlpha = alpha;
        gState.drawSubTickSec = gState.pendingSubTickSec;
        if (auto* gpu = gpu::activeRenderer(); gpu && gpu->isActive() && !gpu::isLivePixelDiffActive()) {
            gpu->beginFeatherExtrapDraw(alpha, gState.pendingSubTickSec);
            gpuApplied = true;
        }
        applied = true;
        if (gDiagnostics) ++gState.diagApplied;
    }

    ~DrawExtrapScope() {
        if (!applied || !layer) return;
        if (gpuApplied) {
            if (auto* gpu = gpu::activeRenderer(); gpu && gpu->isActive()) {
                gpu->endFeatherExtrapDraw();
            }
        }
        gState.activeForDraw = false;
        gState.drawAlpha = 0.0;
        gState.drawSubTickSec = 0.0;

        constexpr size_t lookahead = 12;
        for (size_t i = gState.savedCpu.size(); i > 0; --i) {
            if (i > lookahead) {
                auto* next = gState.savedCpu[i - 1 - lookahead].sprite;
                __builtin_prefetch(&next->m_obPosition);
                __builtin_prefetch(&next->m_bTransformDirty);
            }
            restoreSprite(gState.savedCpu[i - 1]);
        }
        gState.savedCpu.clear();

        auto restorePlayer = [](const SavedPlayer& sp) {
            if (!sp.p) return;
            sp.p->CCNode::setPosition(sp.pos);
            sp.p->m_position = sp.mPos;
            sp.p->CCNode::setRotation(sp.nodeRot);
            if (sp.p->m_mainLayer) sp.p->m_mainLayer->setRotation(sp.mainRot);
            if (sp.hasWave && sp.p->m_waveTrail) {
                sp.p->m_waveTrail->m_currentPoint = sp.wavePoint;
                sp.p->m_waveTrail->updateStroke(0.0f);
            }
        };
        restorePlayer(savedP2);
        restorePlayer(savedP1);

        auto restoreLayerPose = [](CCNode* node, const NodePose& saved) {
            node->setPosition(saved.pos);
            node->setScaleX(saved.scaleX);
            node->setScaleY(saved.scaleY);
        };
        auto restoreGround = [&](auto* g, const GroundPose& s) {
            if (!g || !s.layer.valid) return;
            restoreLayerPose(g, s.layer);
            if (s.hasG1 && g->m_ground1Sprite) g->m_ground1Sprite->setPosition(s.g1Pos);
            if (s.hasG2 && g->m_ground2Sprite) g->m_ground2Sprite->setPosition(s.g2Pos);
        };
        restoreGround(layer->m_middleground, savedMg);
        restoreGround(layer->m_groundLayer2, savedG2);
        restoreGround(layer->m_groundLayer, savedG1);

        if (savedBg.valid && layer->m_background) restoreLayerPose(layer->m_background, savedBg);

        if (savedObjLayer) {
            auto restoreLayer = [&](CCLayer* l) {
                if (!l) return;
                l->setScaleX(savedObjScaleX);
                l->setScaleY(savedObjScaleY);
                l->setPosition(savedObjPos);
            };
            restoreLayer(layer->m_objectLayer);
            restoreLayer(layer->m_inShaderObjectLayer);
            restoreLayer(layer->m_aboveShaderObjectLayer);
        }

        auto& gs = layer->m_gameState;
        gs.m_cameraPosition = savedCamPos;
        gs.m_cameraZoom = savedCamZoom;
        gs.m_cameraAngle = savedCamAngle;
        gs.m_levelFlipProgress = savedFlipProgress;
    }
};

void refreshSettings() {
    auto* mod = Mod::get();
    gModEnabled.store(mod->getSettingValue<bool>("enabled"), std::memory_order_relaxed);
    gSettingEnabled.store(mod->getSettingValue<bool>("frame-extrapolation"), std::memory_order_relaxed);
}

}

bool isEnabled() {
    return gModEnabled.load(std::memory_order_relaxed) &&
        (gLaunchOverride || gSettingEnabled.load(std::memory_order_relaxed));
}

const char* megaHackConfiguredMode() {
    return probeMegaHackExtrapConfig();
}

ExtrapStatus currentStatus() {

    if (gState.mhProDetected) return ExtrapStatus::YieldedMhPro;
    if (gState.externalObservedInLevel || gState.externalActive) {
        return ExtrapStatus::YieldedExternal;
    }
    if (gpu::isLivePixelDiffActive()) return ExtrapStatus::Off;
    return isEnabled() ? ExtrapStatus::Active : ExtrapStatus::Off;
}

bool isActiveForDraw() {
    return gState.activeForDraw;
}

double currentAlpha() {
    return gState.activeForDraw ? gState.drawAlpha : 0.0;
}

double currentSubTickSec() {
    return gState.activeForDraw ? gState.drawSubTickSec : 0.0;
}

bool isExternalActive() {
    return gState.externalActive;
}

void notifyExternalMovingShift() {
#ifdef GEODE_IS_WINDOWS
    if (gState.mhProDetected) return;
    gState.mhProDetected = true;
    gState.mhProPopupArmed = true;
    log::info("Detected external moving-object frame extrapolation (MegaHack Pro); Feather will yield");
#endif
}

void onLevelEnter(PlayLayer* layer) {
    gState.clearAll();
    gState.layer = layer;
    gState.snapFrames = 2;
    gState.lastReportedHudStatus = currentStatus();
}

void reportDiagIfRequested() {
    if (!gDiagnostics) return;
    if (gState.diagDraws == 0 && gState.diagApplied == 0 && gState.diagYieldedExternal == 0) return;
    log::info("Frame Extrapolation diag: draws={}, applied={}, zeroTickApplied={}, yieldedExternal={}, cpuMovedTotal={}, mhProDetected={}",
              gState.diagDraws, gState.diagApplied, gState.diagZeroTickApplied,
              gState.diagYieldedExternal, gState.diagCpuMovedTotal, gState.mhProDetected);
}

void onLevelExit(PlayLayer* layer) {
    if (gState.layer != layer) return;
    reportDiagIfRequested();
    maybeShowMhProPopup(false);
    gState.clearAll();
}

void onLevelReset(PlayLayer* layer) {
    if (gState.layer != layer) return;
    gState.resetHistory();
}

void onCheckpointRestore(PlayLayer* layer) {
    if (gState.layer != layer) return;
    gState.resetHistory();
}

void onPause(PlayLayer* layer) {
    if (gState.layer != layer) return;
    gState.resetHistory();
    maybeShowMhProPopup(false);
}

void onResume(PlayLayer* layer) {
    if (gState.layer != layer) return;
    gState.resetHistory();
}

void onVisibilityFinished(PlayLayer* layer) {
    if (!layer || gState.layer != layer) return;

#ifdef GEODE_IS_WINDOWS
    const bool needDetect = gModEnabled.load(std::memory_order_relaxed) &&
        !gState.mhProDetected && !gPopupShownThisSession &&
        !Mod::get()->getSavedValue<bool>(kDismissMhProPopupKey, false);
    if (!isEnabled() && !needDetect) return;
#else
    if (!isEnabled()) return;
#endif

    const auto& gs = layer->m_gameState;
    gState.vis.valid = true;
    gState.vis.camPos = gs.m_cameraPosition;
    gState.vis.camLastPos = gs.m_cameraLastPosition;
    gState.vis.p1Pos = layer->m_player1 ? layer->m_player1->m_position : CCPoint{};
#ifdef GEODE_IS_WINDOWS
    gState.vis.sampleObjs.clear();
    if (!gState.mhProDetected) {
        const size_t rawCount = layer->m_activeObjectsCount > 0
            ? std::min<size_t>(static_cast<size_t>(layer->m_activeObjectsCount), layer->m_activeObjects.size())
            : 0u;
        const size_t stride = std::max<size_t>(1u, rawCount / 32u);
        for (size_t i = 0; i < rawCount && gState.vis.sampleObjs.size() < 32u; i += stride) {
            auto* obj = layer->m_activeObjects[i];
            if (!obj || obj->m_isTrigger || obj->m_isHide) continue;
            gState.vis.sampleObjs.push_back({obj, obj->m_positionX, obj->m_positionY});
        }
    }
#endif
}

}

class $modify(FrameExtrapBaseGameLayer, GJBaseGameLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("GJBaseGameLayer::update", Priority::First);
        (void)self.setHookPriority("GJBaseGameLayer::visit", Priority::First);
    }

    void update(float dt) {
        auto* pl = gdopti::extrap::gState.layer;
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this ||
            !gdopti::extrap::isEnabled() || gdopti::gpu::isLivePixelDiffActive()) {
            GJBaseGameLayer::update(dt);
            return;
        }

        const double prevExtra = m_extraDelta;
        const double prevTotalTime = m_gameState.m_totalTime;
        const double prevLevelTime = m_gameState.m_levelTime;
        const float prevTimeWarp = m_gameState.m_timeWarp;

        GJBaseGameLayer::update(dt);

        auto& st = gdopti::extrap::gState;
        if (pl->m_isPaused || pl->m_hasCompletedLevel) {
            st.pendingAlpha = 0.0;
            st.pendingSubTickSec = 0.0;
            return;
        }

        const double stepSec = static_cast<double>(std::min(1.0f, std::max(0.01f, m_gameState.m_timeWarp))) *
            gdopti::extrap::kBaseTickSec;
        const double prevStepSec = static_cast<double>(std::min(1.0f, std::max(0.01f, prevTimeWarp))) *
            gdopti::extrap::kBaseTickSec;
        const bool ticked = (m_gameState.m_totalTime != prevTotalTime) || (m_gameState.m_levelTime != prevLevelTime);

        if (ticked) {
            ++st.tickId;
            const double total = static_cast<double>(static_cast<float>(static_cast<double>(dt) + prevExtra));
            const int ticksRan = std::clamp(
                static_cast<int>(std::llround((total - m_extraDelta) / prevStepSec)), 1, 24);
            const bool warpChanged = m_gameState.m_timeWarp != prevTimeWarp;
            if (warpChanged) st.snapFrames = std::max(st.snapFrames, 1);
            const bool snapped = st.snapFrames > 0;
            if (st.snapFrames > 0) --st.snapFrames;

            st.prev = st.curr;
            st.curr = gdopti::extrap::sampleTickSnapshot(pl);
            st.ticksRan = ticksRan;
            gdopti::extrap::updateCpuObjectsOnTick(pl, ticksRan, snapped);
            if (auto* gpu = gdopti::gpu::activeRenderer(); gpu && gpu->isActive()) {
                gpu->onFeatherExtrapTick(ticksRan, snapped);
            }
            if (st.snapP1Frames > 0) --st.snapP1Frames;
            if (st.snapP2Frames > 0) --st.snapP2Frames;
        }

        if (st.snapFrames > 0 || !st.prev.valid || !st.curr.valid) {
            st.pendingAlpha = 0.0;
            st.pendingSubTickSec = 0.0;
        } else {

            st.pendingAlpha = std::clamp(m_extraDelta / stepSec, -0.5, 0.5);
            st.pendingSubTickSec = st.pendingAlpha * stepSec;
            if (!ticked && gdopti::extrap::gDiagnostics &&
                std::fabs(st.pendingAlpha) >= gdopti::extrap::kAlphaEpsilon) {
                ++st.diagZeroTickApplied;
            }
        }
    }

    void visit() {
        auto* pl = gdopti::extrap::gState.layer;
        if (pl && static_cast<GJBaseGameLayer*>(pl) == this) {
            {
                gdopti::extrap::DrawExtrapScope scope(pl);
                GJBaseGameLayer::visit();
            }
            if (gdopti::extrap::gState.mhProPopupArmed && !pl->m_isPaused &&
                !pl->m_hasCompletedLevel && m_gameState.m_totalTime > 0.0) {
                gdopti::extrap::maybeShowMhProPopup(true);
            }
            return;
        }
        GJBaseGameLayer::visit();
    }

    void teleportPlayer(TeleportPortalObject* portal, PlayerObject* player) {
        GJBaseGameLayer::teleportPlayer(portal, player);
        auto* pl = gdopti::extrap::gState.layer;
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this) return;
        if (player == pl->m_player1) gdopti::extrap::gState.snapP1Frames = 2;
        else if (player == pl->m_player2) gdopti::extrap::gState.snapP2Frames = 2;
    }
};

#ifdef GEODE_IS_WINDOWS
class $modify(FrameExtrapMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        gdopti::extrap::maybeShowMhProPopupOnMenu();
        return true;
    }
};
#endif

class $modify(FrameExtrapPlayLayer, PlayLayer) {
    void resume() {
        PlayLayer::resume();
        gdopti::extrap::onResume(this);
    }
};

$execute {
    gdopti::extrap::gLaunchOverride = Mod::get()->getLaunchFlag("frame-extrapolation");
    gdopti::extrap::gDiagnostics = Mod::get()->getLaunchFlag("frame-extrapolation-diag");
    gdopti::extrap::refreshSettings();
    listenForSettingChanges<bool>("enabled", [](bool) { gdopti::extrap::refreshSettings(); });
    listenForSettingChanges<bool>("frame-extrapolation", [](bool) { gdopti::extrap::refreshSettings(); });
    geode::GameEvent(geode::GameEventType::Exiting).listen([] {
        gdopti::extrap::reportDiagIfRequested();
        if (auto* gpu = gdopti::gpu::activeRenderer()) gpu->reportFeatherExtrapDiag();
    }).leak();
}
