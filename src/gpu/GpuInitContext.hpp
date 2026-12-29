#pragma once

#include "AutoTuning.hpp"
#include "GpuStaticRendererInternal.hpp"
#include "SpriteClassifier.hpp"
#include "SpritePacker.hpp"
#include "TriggerGraph.hpp"
#include "../LoadProfile.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace gdopti::gpu::setup {

template<class T, class Base = GameObject>
struct InitCast {
    struct Entry {
        uintptr_t vtable = 0, adjustment = 0;
        bool matches = false;
    };
    std::array<Entry, 64> entries{};
    T* operator()(Base* object) {
        if (!object) return nullptr;
        uintptr_t table;
        std::memcpy(&table, static_cast<const void*>(object), sizeof(table));
        auto& cached = entries[(table / alignof(void*)) % entries.size()];
        const auto address = reinterpret_cast<uintptr_t>(object);
        if (cached.vtable == table)
            return cached.matches ? reinterpret_cast<T*>(address + cached.adjustment) : nullptr;
        auto* result = typeinfo_cast<T*>(object);
        cached = {table, reinterpret_cast<uintptr_t>(result) - address, result != nullptr};
        return result;
    }
};

struct InitContext {
    InitContext(PlayLayer* layer, bool keepNativeDecorations, bool forceReplay)
      : layer(layer), keepNativeDecorations(keepNativeDecorations), forceReplay(forceReplay) {}

    InitContext(const InitContext&) = delete;
    InitContext& operator=(const InitContext&) = delete;

    PlayLayer* layer;
    bool keepNativeDecorations;
    bool forceReplay;
    bool staged = false;

    std::chrono::steady_clock::time_point initStart = std::chrono::steady_clock::now();
    bool profileLoad = gdopti::load::requested();
    double prescanMs = 0, classifyMs = 0, packMs = 0, detachMs = 0, shadersMs = 0, uploadMs = 0;
    double spriteUploadMs = 0, frameStoresMs = 0;
    gdopti::load::Timer phase{profileLoad ? &prescanMs : nullptr};
    const char* mode = forceReplay ? "always" : "auto";

    const char* vendor = nullptr;
    const char* renderer = nullptr;
    bool potato = false;
    unsigned int count = 0;
    GameObject** arr = nullptr;
    uint32_t firstObjectId = UINT32_MAX, lastObjectId = 0;
    size_t shaderTypes = 0;
    AutoThresholds autoThresholds;
    double minimumAverageDensity = 0;
    size_t minimumPeakDensity = 0;

    std::array<CCSpriteBatchNode*, 18> textBatches{};
    struct FontUsage {
        size_t quads = 0;
        size_t mobile = 0;
        size_t guard = SIZE_MAX;
    };
    std::unordered_map<const CCSpriteBatchNode*, FontUsage> fontUsage;

    const Mod* mod = nullptr;
    bool approximateTransforms = false;
    bool allowScale = false;
    GLint storageBindings = 0;
    GLint computeStorageBlocks = 0;
    bool allowArea = false;
    bool allowEnter = false;
    bool allowRandomEnter = false;

    TriggerGraph graph;

    double sectionFactor = 0;
    double sectionWidth = 0;
    double levelLength = 0;
    std::vector<size_t> replayWindows;
    size_t peakReplayDensity = 0;

    SpriteClassification cls;
    ClassificationStats stats;

    size_t liveCpuTotal = 0;
    size_t classified = 0;
    double coverage = 0;
    std::string density;
    int64_t storageLimit = 0;

    PackState pack;

    bool fontAtlasMayOverflow(const CCSpriteBatchNode* batch) const {
        return batch && fontUsage.contains(batch);
    }

    bool isLevelBatch(CCSpriteBatchNode* batch) const {
        if (!batch) return false;
        const auto* parent = batch->getParent();
        return parent && (parent == layer->m_objectLayer || parent == layer->m_inShaderObjectLayer ||
                          parent == layer->m_aboveShaderObjectLayer || parent == layer->m_uiTriggerUI);
    }

    InitCast<CCSpriteBatchNode, CCNode> asBatch;
    InitCast<CCSprite, CCObject> asSprite;

    void measureReplayDensity() {
        sectionFactor = layer->m_sectionXFactor;
        sectionWidth = sectionFactor > 0.0 ? 1.0 / sectionFactor : 0.0;
        levelLength = std::isfinite(layer->m_levelLength) && layer->m_levelLength > 0.0f
            ? layer->m_levelLength : layer->m_sections.size() * sectionWidth;
        replayWindows.assign(layer->m_sections.size(), 0);
    }

    double averageReplayDensity(size_t replay) const {
        return levelLength > 0.0 ? 1000.0 * replay / levelLength : 0.0;
    }

    void countReplayObject(const GameObject& obj) {
        const double section = obj.m_outerSectionIndex >= 0 ? obj.m_outerSectionIndex :
            std::max(obj.m_positionX, 0.0) * sectionFactor;
        if (!(section >= 0.0 && section < replayWindows.size())) return;
        const size_t last = static_cast<size_t>(section);
        const size_t first = last + 1 > kReplayDensityWindowSections ? last + 1 - kReplayDensityWindowSections : 0;

        for (size_t i = first; i <= last; ++i) {
            peakReplayDensity = std::max(peakReplayDensity, ++replayWindows[i]);
        }
    }

    std::string_view replayRejection(size_t replay, size_t liveCpu, size_t& requiredCoverage) const;

};

}
