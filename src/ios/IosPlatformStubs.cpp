#include "IosHardwareProbe.hpp"
#include "../Benchmark.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>

namespace benchmark {
bool fullRun() { return false; }
}

#ifdef GEODE_IS_IOS
void gdopti::ios::setDirectorInterval(double seconds) {
    if (auto* director = cocos2d::CCDirector::get()) director->setAnimationInterval(seconds);
}

void gdopti::ios::logDisplayCadence(const std::string& summary) {
    geode::log::info("iOS display link:{}", summary);
}

namespace {
void refreshDisplayLink() {
    auto* mod = geode::Mod::get();
    gdopti::ios::configureHighRefresh(mod->getSettingValue<bool>("enabled") &&
                                      mod->getSettingValue<bool>("ios-high-refresh"));
}
}

$execute {
    refreshDisplayLink();
    const auto refresh = [](bool) { refreshDisplayLink(); };
    geode::listenForSettingChanges<bool>("enabled", refresh);
    geode::listenForSettingChanges<bool>("ios-high-refresh", refresh);
}
#endif

class $modify(FeatherAppleMenuProbe, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
#ifdef GEODE_IS_IOS
        refreshDisplayLink();
#endif
        static bool logged = false;
        if (!logged) {
            logged = true;
            geode::log::info(GEODE_PLATFORM_NAME " Hardware Probe:\n{}", gdopti::ios::hardwareProbeSummary());
        }
        return true;
    }
};
