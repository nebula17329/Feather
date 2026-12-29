#include "TriggerOverrides.hpp"
#include "gpu/LivePixelDiff.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/EndLevelLayer.hpp>

#include <algorithm>

using namespace geode::prelude;

namespace {
constexpr const char* kBadgeId = "nebula17329.feather/completion-badge";
constexpr GLubyte kBadgeOpacity = 50;
constexpr float kBadgeFadeDuration = 0.5f;
}

class $modify(FeatherEndLevelBadge, EndLevelLayer) {
    void customSetup() {
        EndLevelLayer::customSetup();

        const auto* mod = Mod::get();
        if (!mod->getSettingValue<bool>("enabled") ||
            gdopti::gpu::isLivePixelDiffActive() ||
            gdopti::gpu::pairedDiffRequested()) {
            return;
        }

        auto* badge = CCSprite::create("feather-badge.png"_spr);
        if (!badge) return;

        const auto winSize = CCDirector::sharedDirector()->getWinSize();
        const auto size = badge->getContentSize();
        const float maxDim = std::max(size.width, size.height);
        if (maxDim > 0.0f) {
            badge->setScale(16.0f / maxDim);
        }

        badge->setID(kBadgeId);
        badge->setAnchorPoint({1.0f, 0.0f});
        badge->setPosition({winSize.width - 7.0f, 7.0f});
        badge->setOpacity(0);
        this->addChild(badge, 100);

        if (gdopti::isSafeModeActive()) {
            if (auto* safeLbl = CCLabelBMFont::create("Feather Safe Mode - Progress Not Saved", "bigFont.fnt")) {
                safeLbl->setScale(0.36f);
                safeLbl->setColor({255, 195, 85});
                safeLbl->setAnchorPoint({0.5f, 0.0f});
                safeLbl->setPosition({winSize.width * 0.5f, 10.0f});
                this->addChild(safeLbl, 100);
            }
        }
    }

    void showLayer(bool instant) {
        EndLevelLayer::showLayer(instant);

        auto* badge = typeinfo_cast<CCSprite*>(this->getChildByID(kBadgeId));
        if (!badge) return;

        badge->stopAllActions();
        if (instant) {
            badge->setOpacity(kBadgeOpacity);
        } else {
            badge->setOpacity(0);
            badge->runAction(CCFadeTo::create(kBadgeFadeDuration, kBadgeOpacity));
        }
    }
};
