#pragma once

#include <Geode/Geode.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/utils/file.hpp>
#include <algorithm>
#include <string_view>
#include <vector>

namespace gdopti::gpu {

class CosmeticCompatibility {
    static constexpr auto layout = "Show Layout / Layout Mode";
    static constexpr auto visibility = "Force Visibility / Show Hidden Objects";
    static constexpr auto qol = "thesillydoggo.qolmod";
    static constexpr auto mega = "absolllute.megahack";

    static const char* configReason(const matjson::Value& json, bool megaHack) {
        if (!json.isObject()) return nullptr;
        if (megaHack) {

            const auto profile = json["PROFILE"].asString().unwrapOr("DEFAULT");
            const auto& enabled = json["PROFILES"][profile];
            if (profile.empty() || !enabled.isArray()) return nullptr;
            for (const auto& item : enabled) {
                const auto path = item.asString().unwrapOr("");
                const auto id = std::string_view(path).substr(path.rfind('/') + 1);
                if (id == "HACK_SHOW_LAYOUT" || id == "HACK_LAYOUT_MODE") return layout;
                if (id == "HACK_FORCE_VISIBILITY" || id == "HACK_SHOW_HIDDEN_OBJECTS") return visibility;
            }
            return nullptr;
        }

        for (auto key : {"level.layoutmode", "level.layout", "level.showlayout", "layoutmode",
                         "layout-mode_enabled", "show-layout_enabled", "layout-mode", "show-layout",
                         "showlayout", "Show Layout", "Layout Mode"})
            if (json[key].asBool().unwrapOr(false)) return layout;
        for (auto key : {"level.visibility", "level.forcevisibility", "level.showhiddenobjects",
                         "force-visibility_enabled", "show-hidden-objects_enabled", "no-invisible-objects_enabled",
                         "force-visibility", "forcevisibility", "show-hidden-objects", "showhiddenobjects",
                         "Force Visibility", "Show Hidden Objects"})
            if (json[key].asBool().unwrapOr(false)) return visibility;
        return nullptr;
    }

    static const char* savedReason(geode::Mod* mod, bool megaHack) {
        const auto dir = mod->getSaveDir();
        const auto read = [&](const char* file) -> const char* {
            auto result = geode::utils::file::readJson(dir / file);
            return result ? configReason(*result, megaHack) : nullptr;
        };
        if (megaHack) return read("v9/hackpro.json");
        for (auto file : {"config.json", "saved.json", "settings.json"})
            if (auto reason = read(file)) return reason;
        return nullptr;
    }

    PlayLayer* owner = nullptr;
    const char* pending = nullptr;
    geode::Ref<GameObject> decoration;
    std::vector<geode::Ref<GameObject>> ordinary;
    const geode::Mod* qolMod = nullptr;
    unsigned poll = 0;

    bool layoutOverride() const {

        if (!ordinary.empty() && std::ranges::all_of(ordinary, [](const auto& obj) {
            return obj->m_isHide || obj->m_isInvisible;
        })) return true;
        if (!decoration) return false;
        decoration->setVisible(false);
        decoration->setVisible(true);
        decoration->setOpacity(255);
        return decoration->m_isHide || decoration->m_isInvisible || !decoration->isVisible() || !decoration->getOpacity();
    }

public:
    bool watching(const PlayLayer* layer) const { return owner == layer; }
    void clear(const PlayLayer* layer) {
        if (watching(layer)) *this = {};
    }

    void begin(PlayLayer* layer) {
        *this = {};
        for (std::string_view id : {mega, "eclipse.eclipse-menu", qol, "prevter.openhack"}) {
            auto* mod = geode::Loader::get()->getLoadedMod(id);
            if (!mod) continue;
            owner = layer;
            if (id == qol) {
                qolMod = mod;
                if ((pending = configReason(mod->getSaveContainerConst(), false))) return;
            }
            if ((pending = savedReason(mod, id == mega))) return;
        }
        if (!owner) return;
        if (layer->m_objects) {
            for (auto* obj : geode::cocos::CCArrayExt<GameObject*>(layer->m_objects)) {
                if (!obj || obj->m_isTrigger || obj->m_isHide || obj->m_isInvisible ||
                    obj->m_objectType != GameObjectType::Decoration) continue;
                ordinary.emplace_back(obj);
                if (ordinary.size() == 16) break;
            }
        }
        decoration = GameObject::createWithKey(1764);

        if (decoration) decoration->m_objectType = GameObjectType::Decoration;
        if (layoutOverride()) pending = layout;
    }

    const char* entryReason(PlayLayer* layer) {
        if (!watching(layer)) return nullptr;
        if (!pending && layoutOverride()) pending = layout;
        return pending;
    }

    void observe(PlayLayer* layer) {
        if (pending) return;

        if (qolMod && (poll++ & 7u) == 0) {
            pending = configReason(qolMod->getSaveContainerConst(), false);
            if (pending) return;
        }
        if (layoutOverride()) {
            pending = layout;
            return;
        }

        const auto& active = layer->m_activeObjects;
        const size_t count = std::min<size_t>(active.size(), std::max(0, layer->m_activeObjectsCount));
        unsigned suppressed = 0, visible = 0;

        for (size_t i = 0; i < count; ++i) {
            auto* obj = active[i];
            if (!obj || !obj->m_isActivated || obj->m_isTrigger || obj->m_isGroupDisabled ||
                obj->m_isGroupDisabledTemp || !obj->getParent() || obj->getDontDraw()) continue;
            if (obj->m_isHide || obj->m_isInvisible) {
                if (obj->isVisible() && obj->getOpacity() > 0) {
                    pending = visibility;
                    return;
                }
            } else if (obj->m_objectType == GameObjectType::Decoration &&
                       obj->m_classType == GameObjectClassType::Game && obj->getOpacity() > 0) {
                if (obj->isVisible()) ++visible;
                else ++suppressed;
            }
        }

        if (!visible && suppressed >= 4) pending = layout;
    }

    const char* pendingFor(PlayLayer* layer, const auto& renderer) const {

        return pending && watching(layer) && renderer.isActive() && renderer.ownsLayer(layer) ? pending : nullptr;
    }
};

}
