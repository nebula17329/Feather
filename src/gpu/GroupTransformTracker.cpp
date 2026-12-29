#include "AppleMetal.hpp"
#include "GroupTransformTracker.hpp"

#include <Geode/Geode.hpp>

#include <algorithm>
#include <unordered_set>

using namespace geode::prelude;

namespace gdopti::gpu {

#ifdef GEODE_IS_WINDOWS
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(GameObject, m_followers) == 0x258);
static_assert(offsetof(GameObject, m_glowSprite) == 0x2f0);
static_assert(offsetof(GameObject, m_colorSprite) == 0x380);
#pragma clang diagnostic pop
#endif

bool GroupComboKey::operator==(const GroupComboKey& other) const noexcept {
    if (count != other.count) return false;
    for (uint8_t i = 0; i < count; ++i) {
        if (ids[i] != other.ids[i]) return false;
    }
    return true;
}

size_t GroupComboKeyHash::operator()(const GroupComboKey& key) const noexcept {
    uint64_t hash = 0xcbf29ce484222325ULL;
    hash = (hash ^ key.count) * 0x100000001b3ULL;
    for (uint8_t i = 0; i < key.count; ++i) {
        hash = (hash ^ static_cast<uint16_t>(key.ids[i])) * 0x100000001b3ULL;
    }
    return static_cast<size_t>(hash);
}

void GroupTransformTracker::clear() {
    eligibleObjects_.clear();
    objectComboIndex_.clear();
    comboStates_.clear();
    groupToCombos_.clear();
}

EligibilityStats GroupTransformTracker::buildFromLayer(PlayLayer* layer) {
    clear();
    EligibilityStats stats;
    if (!layer || !layer->m_objects || !layer->m_objects->data) return stats;

    std::unordered_set<GameObject*> protectedObjs;
    const std::array<const std::vector<CCArray*>*, 3> groupVecs = {
        &layer->m_groups, &layer->m_staticGroups, &layer->m_optimizedGroups,
    };
    for (const auto* vec : groupVecs) {
        for (CCArray* arr : *vec) {
            if (arr && arr->data && arr->data->num > 0 && arr->data->arr[0]) {
                if (auto* first = typeinfo_cast<GameObject*>(arr->data->arr[0])) protectedObjs.insert(first);
            }
        }
    }
    if (layer->m_parentGroupsDict) {
        for (auto [key, entry] : CCDictionaryExt<int, CCObject*>(layer->m_parentGroupsDict)) {
            if (!entry) continue;
            if (auto* parent = typeinfo_cast<GameObject*>(entry)) {
                protectedObjs.insert(parent);
            } else if (auto* parents = typeinfo_cast<CCArray*>(entry); parents && parents->data) {
                for (auto* member : CCArrayExt<CCObject*>(parents)) {
                    if (member) {
                        if (auto* obj = typeinfo_cast<GameObject*>(member)) protectedObjs.insert(obj);
                    }
                }
            }
        }
    }

    std::unordered_map<GroupComboKey, uint32_t, GroupComboKeyHash> comboMap;
    comboStates_.push_back(GroupComboState{});
    comboMap[GroupComboKey{}] = 0;

    const unsigned int count = layer->m_objects->data->num;
    auto** arr = layer->m_objects->data->arr;
    eligibleObjects_.reserve(count);
    objectComboIndex_.reserve(count);
    stats.totalObjects = count;

    for (unsigned int i = 0; i < count; ++i) {
        auto* obj = arr[i] ? typeinfo_cast<GameObject*>(arr[i]) : nullptr;
        if (!obj) continue;

        if (obj->m_objectType != GameObjectType::Decoration) {
            ++stats.rejectedNonDeco;
            continue;
        }
#ifdef FEATHER_MOBILE_REPLAY
        if (obj->m_classType != GameObjectClassType::Game && obj->m_classType != GameObjectClassType::Enhanced) {
#else
        if (obj->m_classType != GameObjectClassType::Game) {
#endif
            ++stats.rejectedClassType;
            continue;
        }
        if (obj->m_isTrigger || obj->m_hasParticles || obj->m_particle != nullptr) {
            ++stats.rejectedTriggerOrParticle;
            continue;
        }
        if (protectedObjs.contains(obj)) {
            ++stats.rejectedProtected;
            continue;
        }

        if (obj->m_hasFollower && obj->m_followers) {
            ++stats.rejectedHasChildren;
            continue;
        }
#ifdef FEATHER_MOBILE_REPLAY

        if (!obj->getDontDraw() && obj->getTexture() == nullptr) {
#else
        if (obj->getTexture() == nullptr) {
#endif
            ++stats.rejectedNoTexture;
            continue;
        }

        ++stats.eligibleObjects;
        if (obj->m_glowSprite) ++stats.eligibleWithColorSprite;
        if (obj->m_colorSprite) ++stats.eligibleWithGlowSprite;

        GroupComboKey key;
        if (obj->m_groups && obj->m_groupCount > 0) {
            const uint8_t n = static_cast<uint8_t>(std::min<int>(obj->m_groupCount, 10));
            for (uint8_t g = 0; g < n; ++g) {
                key.ids[g] = (*obj->m_groups)[g];
            }
            std::sort(key.ids.begin(), key.ids.begin() + n);
            key.count = static_cast<uint8_t>(
                std::unique(key.ids.begin(), key.ids.begin() + n) - key.ids.begin()
            );
        }

        auto [it, inserted] = comboMap.emplace(key, static_cast<uint32_t>(comboStates_.size()));
        if (inserted) {
            const uint32_t idx = it->second;
            comboStates_.push_back(GroupComboState{});
            for (uint8_t g = 0; g < key.count; ++g) {
                groupToCombos_[key.ids[g]].push_back(idx);
            }
        }

        eligibleObjects_.push_back(obj);
        objectComboIndex_.push_back(it->second);
    }

    stats.uniqueGroupCombos = comboStates_.size();
    return stats;
}

}
