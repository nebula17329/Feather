#pragma once

#include "GpuStaticRendererInternal.hpp"

#include <Geode/binding/EnhancedGameObject.hpp>

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <span>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <vector>

namespace gdopti::gpu::setup {

inline unsigned animationClockSlot(const GpuSprite& sprite, bool journalAreaScale, bool audioScale) {
    if (!journalAreaScale) return 6;
    return sprite.radius == kRotatingChildWithReplayAxes && !audioScale ? 3 : 5;
}

struct SortEntry {
    CCSpriteBatchNode* targetBatch;
    int zOrder;
    uint32_t drawOrder;
    uint32_t subIndex = 0;
    int objId;
    uint32_t quadIndex;
    bool boundsRadius = false;
    bool duplicateQuad = false;
    bool resetDetailAffine = false;
    GameObject* sourceObject = nullptr;
    GameObject* splitRoot = nullptr;
    uint32_t sectionSlot = 0;
    GpuSprite sprite{};
    GameObject* pendingBoundsObject = nullptr;
    EnhancedGameObject* pendingHeldObject = nullptr;
    CCSprite* pendingHeldSprite = nullptr;
    GameObject* varianceObject = nullptr;
    GameObject* randomEnterObject = nullptr;
    std::array<float, 2> checkpointBaseAngles{};

    SortEntry(CCSpriteBatchNode* batch, int z, uint32_t order, uint32_t sub, int id, uint32_t quad)
      : targetBatch(batch), zOrder(z), drawOrder(order), subIndex(sub), objId(id), quadIndex(quad) {}
};

struct SpriteQuadInput {
    CCAffineTransform transform;
    float left, bottom, right, top;
};

struct GradientTile {
    uint32_t entry;
    const CCSpriteFrame* frame;
};

constexpr size_t kMaxInitWorkers = 8;

inline size_t initWorkerCount(size_t items, size_t itemsPerWorker) {
    const auto available = std::clamp<size_t>(std::thread::hardware_concurrency(), 2, kMaxInitWorkers);
    return std::clamp(items / itemsPerWorker, size_t{1}, available);
}

void runInitWorkers(size_t workers, const auto& work) {
    std::array<std::jthread, kMaxInitWorkers - 1> threads;
    size_t i = 1;
    for (; i < workers; ++i) {
        try {
            threads[i - 1] = std::jthread(work, i);
        } catch (const std::system_error&) {
            break;
        }
    }
    work(0);
    for (; i < workers; ++i) work(i);
}

struct SortKey {
    uint64_t order;
    uint32_t subIndex;
    uint32_t entryIndex;
};

struct SortedBatch {
    CCSpriteBatchNode* target;
    uint32_t first;
    uint32_t count;
};

class InitObjectSet {
public:
    InitObjectSet(uint32_t first, uint32_t last, size_t count) : first_(first) {
        const auto span = first <= last ? size_t{last} - first + 1 : 0;
        if (span <= count * 8 + 4096) byId_.resize(span);
        else overflow_.reserve(count);
    }

    bool insert(GameObject* obj) {
        const auto index = obj->m_uID - first_;
        if (index < byId_.size() && !byId_[index]) {
            byId_[index] = obj;
        } else if ((index < byId_.size() && byId_[index] == obj) || !overflow_.insert(obj).second) {
            return false;
        }
        return true;
    }

    bool contains(GameObject* obj) const {
        const auto index = obj->m_uID - first_;
        return (index < byId_.size() && byId_[index] == obj) ||
            (!overflow_.empty() && overflow_.contains(obj));
    }

private:
    uint32_t first_;
    std::vector<const GameObject*> byId_;
    std::unordered_set<GameObject*> overflow_;
};

class PromotedObjects : public InitObjectSet {
public:
    PromotedObjects(uint32_t first, uint32_t last, size_t count) : InitObjectSet(first, last, count) {
        objects.reserve(count);
    }

    void insert(GameObject* obj) {
        if (!InitObjectSet::insert(obj)) return;
        objects.push_back(obj);
        const bool inSection = obj->m_outerSectionIndex >= 0;
        sectionCount += inSection;
        constexpr int kCollisionBlockObjectId = 1816;
        if (obj->m_isActivated || (inSection &&
            (obj->m_objectType != GameObjectType::Decoration || obj->m_objectID == kCollisionBlockObjectId))) {
            nativeSectionRemovals.push_back(obj);
        }
    }

    std::vector<GameObject*> objects;
    std::vector<GameObject*> nativeSectionRemovals;
    size_t sectionCount = 0;
};

void detachPromotedSections(PlayLayer* layer, const PromotedObjects& promoted);
void detachPotatoSprites(GameObject& object);

struct HeldInput {
    EnhancedGameObject* object;
    CCSprite* sprite;
    CCAffineTransform transform;
    uint32_t index;
    bool boundsRadius;
};

struct PackState {

    std::vector<CCArray*> linkedGroups;
    std::vector<CCSprite*> suppressedRoots;
    size_t alignedGradientEdges = 0;
    std::vector<SortedBatch> sortedBatches;
    std::vector<SortKey> sortedKeys;
    std::vector<HeldInput> held;
    std::span<GpuSprite> gpuSprites;
    size_t chunks = 0;
    std::bitset<kColorChannelCount> usedChannels;
};

}
