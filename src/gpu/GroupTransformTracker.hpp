#pragma once

#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/PlayLayer.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace gdopti::gpu {

struct GroupComboKey {
    std::array<int16_t, 10> ids{};
    uint8_t count = 0;

    bool operator==(const GroupComboKey& other) const noexcept;
};

struct GroupComboKeyHash {
    size_t operator()(const GroupComboKey& key) const noexcept;
};

struct GroupComboState {
    double m00 = 1.0;
    double m01 = 0.0;
    double m10 = 0.0;
    double m11 = 1.0;
    double tx = 0.0;
    double ty = 0.0;
    float rotDeg = 0.0f;
    float opacity = 1.0f;
    bool visible = true;
};

struct EligibilityStats {
    size_t totalObjects = 0;
    size_t eligibleObjects = 0;
    size_t eligibleWithColorSprite = 0;
    size_t eligibleWithGlowSprite = 0;
    size_t rejectedNonDeco = 0;
    size_t rejectedClassType = 0;
    size_t rejectedTriggerOrParticle = 0;
    size_t rejectedProtected = 0;
    size_t rejectedHasChildren = 0;
    size_t rejectedNoTexture = 0;
    size_t uniqueGroupCombos = 0;
};

class GroupTransformTracker {
public:
    EligibilityStats buildFromLayer(PlayLayer* layer);
    void clear();

    const std::vector<GameObject*>& eligible() const noexcept { return eligibleObjects_; }
    const std::vector<uint32_t>& comboIndices() const noexcept { return objectComboIndex_; }
    const std::vector<GroupComboState>& states() const noexcept { return comboStates_; }

private:
    std::vector<GameObject*> eligibleObjects_;
    std::vector<uint32_t> objectComboIndex_;
    std::vector<GroupComboState> comboStates_;
    std::unordered_map<int16_t, std::vector<uint32_t>> groupToCombos_;
};

}
