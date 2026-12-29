#include "MiniStatsHud.hpp"
#include "FrameExtrapolation.hpp"
#include "LevelQoL.hpp"
#include "TriggerOverrides.hpp"
#include "gpu/EffectStudio.hpp"
#include "gpu/LivePixelDiff.hpp"
#include "gpu/RendererAccess.hpp"
#include "gpu/VisualFilters.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/PlayLayer.hpp>

using namespace geode::prelude;

namespace {
PlayLayer* loadingLayer = nullptr;
PlayLayer* activeLayer = nullptr;
gdopti::Graphics loadingGraphics, activeGraphics;
Ref<CCLabelBMFont> label;

void removeLabel() {
    if (label) label->removeFromParentAndCleanup(true);
    label = nullptr;
}

void refresh() {
    if (!activeLayer) return;
    const auto* mod = Mod::get();
    const bool enabled = mod->getSettingValue<bool>("enabled") && !gdopti::gpu::isLivePixelDiffActive();
    const auto filter = enabled ? gdopti::effectiveVisualFilter(activeLayer->m_level) : std::string{"Off"};
    const auto filterName = gdopti::gpu::setVisualFilter(*activeLayer, filter);

    if (!enabled || !mod->getSettingValue<bool>("debug-options") || !mod->getSettingValue<bool>("mini-stats-hud")) return removeLabel();

    const auto* renderer = gdopti::gpu::activeRenderer();
    const auto suffix = activeGraphics.name() == "Exact" ? std::string{} : fmt::format(" ({})", activeGraphics.name());
    std::string text;
    if (renderer && renderer->ownsLayer(activeLayer)) {
        const auto objects = renderer->promotedCount();
        const auto classified = renderer->classifiedCount();
        const auto coverage = classified ? 100.0 * objects / classified : 0.0;
        const auto count = objects >= 1000 ? fmt::format("{:.1f}k", objects / 1000.0) : fmt::format("{}", objects);
        text = fmt::format("GPU{} | {:.1f}% ({})", suffix, coverage, count);
    } else {
        text = "CPU" + suffix;
    }
    if (!filterName.empty()) {
        text += " | ";
        text += filterName;
    }
    switch (gdopti::extrap::currentStatus()) {
        case gdopti::extrap::ExtrapStatus::Active:
            text += " | Extrap";
            break;
        case gdopti::extrap::ExtrapStatus::YieldedMhPro:
        case gdopti::extrap::ExtrapStatus::YieldedMhClassic:
        case gdopti::extrap::ExtrapStatus::YieldedExternal:
#ifdef GEODE_IS_WINDOWS
            text += " | MH Extrap";
#else
            text += " | External Extrap";
#endif
            break;
        default:
            break;
    }
    if (gdopti::isSafeModeActive()) {
        text += " | SAFE";
    }

    if (mod->getLaunchFlag("profile") || mod->getLaunchFlag("setup-audit")) log::info("Mini Stats HUD: {}", text);
    if (label) {
        label->setString(text.c_str());
    } else if (auto* hud = CCLabelBMFont::create(text.c_str(), "bigFont.fnt")) {
        hud->setID("nebula17329.feather/mini-stats-hud");
        hud->setAnchorPoint({0.0f, 0.0f});
#if defined(GEODE_IS_IOS) || defined(GEODE_IS_ANDROID)
        hud->setPosition({34.0f, 10.0f});
#else
        hud->setPosition({6.0f, 6.0f});
#endif
        hud->setScale(0.32f);
        hud->setOpacity(195);
        activeLayer->addChild(hud, 10000);
        label = hud;
    }
}

template <class T>
void refreshOnMainThread(T) {
    Loader::get()->queueInMainThread(refresh);
}
}

void gdopti::beginLevelLoad(PlayLayer& layer) {
    loadingLayer = &layer;
    const auto* mod = Mod::get();
    if (mod->getSettingValue<bool>("enabled")) {
        loadingGraphics = resolveLevelGraphicsOverride(layer.m_level).value_or(graphicsSettings());
    } else {
        loadingGraphics = Graphics{};
    }
#ifdef GEODE_IS_WINDOWS

    if (mod->getSettingValue<bool>("debug-options") && mod->getSettingValue<bool>("live-pixel-diff")) {

        if (loadingGraphics.skipGuards || loadingGraphics.fp32Math) {
            loadingGraphics = Graphics::fromCustom({.skipGuards = loadingGraphics.skipGuards,
                                                     .fp32Math = loadingGraphics.fp32Math});
        } else {
            loadingGraphics = Graphics::fromPreset(Graphics::kExact);
        }
    }
#endif
}

void gdopti::finishLevelLoad(PlayLayer& layer) {
    if (loadingLayer != &layer) return;
    loadingLayer = nullptr;
    if (activeLayer && activeLayer != &layer) clearLevelVisuals(*activeLayer);
    activeGraphics = loadingGraphics;
    activeLayer = &layer;
    recordLevelDiagnostics(layer, activeGraphics);
    refresh();
}

void gdopti::clearLevelVisuals(const PlayLayer& layer) {
    if (loadingLayer == &layer) loadingLayer = nullptr;
    if (activeLayer != &layer) return;
    gpu::setVisualFilter(*activeLayer, "Off");
    removeLabel();
    activeLayer = nullptr;
}

void gdopti::refreshMiniStatsHud() {
    Loader::get()->queueInMainThread(refresh);
}

gdopti::Graphics gdopti::levelGraphics(const PlayLayer& layer) {
    if (loadingLayer == &layer) return loadingGraphics;
    return activeLayer == &layer ? activeGraphics : Graphics{};
}

CCLabelBMFont* gdopti::miniStatsHud(const PlayLayer& layer) {
    return activeLayer == &layer && label && label->getParent() == &layer ? label.data() : nullptr;
}

$execute {
    listenForSettingChanges<bool>("enabled", &refreshOnMainThread<bool>);
    listenForSettingChanges<bool>("debug-options", &refreshOnMainThread<bool>);
    listenForSettingChanges<bool>("mini-stats-hud", &refreshOnMainThread<bool>);
    listenForSettingChanges<bool>("frame-extrapolation", &refreshOnMainThread<bool>);
    listenForSettingChanges<bool>("visual-filter-gameplay-only", &refreshOnMainThread<bool>);
    gdopti::gpu::onVisualFilterConfigChanged([] { Loader::get()->queueInMainThread(refresh); });
}
