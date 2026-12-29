#include "LoadProfile.hpp"
#include "Benchmark.hpp"
#include "PlayLayerLifecycle.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/GJSpriteColor.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/ZipUtils.hpp>

#include <bit>

using namespace geode::prelude;

namespace gdopti::load {
namespace {
bool nativeDetailRequested() {
    static const bool enabled = requested() && Mod::get()->getLaunchFlag("profile-load-native");
    return enabled;
}

struct NativePhases {
    double objects = 0;
    double construct = 0;
    double registerObjects = 0;
    double sections = 0;
    double groups = 0;
    double finishCreate = 0;
    double textLayers = 0;
    double specialGroups = 0;
    double spawnRemaps = 0;
    double sortGroups = 0;
    double moveGroups = 0;
    double savePositions = 0;
    double stickyGroups = 0;
    double targetGroups = 0;
    double visibilityGroups = 0;
    double colorGroups = 0;
    double opacityGroups = 0;
    double dynamicSave = 0;
    double layerCapacity = 0;
    double growBatches = 0;
    double reset = 0;
    uint64_t moveGroupFingerprint = 0;
};

struct Sample {
    PlayLayer* layer = nullptr;
    Clock::time_point start;
    Clock::time_point setupStart;
    Clock::time_point setupEnd;
    double initMs = 0;
    double decompressMs = 0;
    double prepareMs = 0;
    double createMs = 0;
    double stockSetupMs = 0;
    NativePhases native;
    unsigned decompressCalls = 0;
    unsigned prepareCalls = 0;
    unsigned createCalls = 0;
    unsigned creationDepth = 0;
    bool inInit = false;
    bool deferred = false;
    bool inDecompress = false;
    bool inObjectParser = false;
};

thread_local Sample sample;

void reportPropertyFingerprint(const PlayLayer& layer) {
    const auto* objects = layer.m_objects->data;
    uint64_t groups = 0xcbf29ce484222325ull;
    uint64_t colors = groups;
    const auto append = [](uint64_t& hash, uint32_t value) { hash = (hash ^ value) * 0x100000001b3ull; };
    for (unsigned i = 0; i < objects->num; ++i) {
        const auto* object = static_cast<const GameObject*>(objects->arr[i]);
        append(groups, object->m_uniqueID);
        append(groups, object->m_objectID);
        append(groups, object->m_groups != nullptr);
        append(groups, object->m_groupCount);
        if (object->m_groups) {
            const auto* ids = reinterpret_cast<const short*>(object->m_groups);
            for (int group = 0; group < object->m_groupCount; ++group) append(groups, ids[group]);
        }
        for (const auto* color : {object->m_baseColor, object->m_detailColor}) {
            append(colors, color != nullptr);
            if (!color) continue;
            const auto& hsv = color->m_hsv;
            append(colors, color->m_usesHSV);
            append(colors, std::bit_cast<uint32_t>(hsv.h));
            append(colors, std::bit_cast<uint32_t>(hsv.s));
            append(colors, std::bit_cast<uint32_t>(hsv.v));
            append(colors, hsv.absoluteSaturation);
            append(colors, hsv.absoluteBrightness);
        }
    }
    log::info("Load property fingerprints: objects={} groupIds={:016x} spriteHsv={:016x}", objects->num, groups, colors);
}

void reportIfReady() {
    if (!sample.layer || sample.inInit || sample.creationDepth || sample.setupEnd == Clock::time_point{}) return;
    const auto& name = sample.layer->m_level->m_levelName;
    log::info("Load profile: level='{}' readyMs={:.3f} initReturnMs={:.3f} decompressMs={:.3f} "
              "prepareMs={:.3f} createMs={:.3f} stockSetupMs={:.3f} decompressCalls={} prepareCalls={} createCalls={}",
              name, milliseconds(sample.setupEnd - sample.start), sample.initMs, sample.decompressMs,
              sample.prepareMs, sample.createMs, sample.stockSetupMs, sample.decompressCalls,
              sample.prepareCalls, sample.createCalls);
    if (nativeDetailRequested()) {
        const auto& p = sample.native;
        log::info("Load native creation: tokenizeLoopMs={:.3f} propertyDispatchMs={:.3f} constructMs={:.3f} "
                  "registerOtherMs={:.3f} sectionInsertMs={:.3f} groupInsertMs={:.3f} finishCreateMs={:.3f}",
                  std::max(0.0, sample.createMs - p.objects - p.registerObjects - p.finishCreate),
                  std::max(0.0, p.objects - p.construct), p.construct,
                  std::max(0.0, p.registerObjects - p.sections - p.groups), p.sections, p.groups, p.finishCreate);
        log::info("Load native setup: textLayersMs={:.3f} specialGroupsMs={:.3f} colorGroupsMs={:.3f} "
                  "opacityGroupsMs={:.3f} dynamicSaveMs={:.3f} layerCapacityMs={:.3f} growBatchesMs={:.3f} "
                  "resetLevelMs={:.3f} setupOtherMs={:.3f}",
                  p.textLayers, p.specialGroups, p.colorGroups, p.opacityGroups, p.dynamicSave, p.layerCapacity,
                  p.growBatches, p.reset, std::max(0.0, sample.stockSetupMs - p.textLayers - p.specialGroups -
                  p.colorGroups - p.opacityGroups - p.dynamicSave - p.layerCapacity - p.growBatches - p.reset));
        log::info("Load special groups: spawnRemapsMs={:.3f} sortGroupsMs={:.3f} moveGroupsMs={:.3f} "
                  "savePositionsMs={:.3f} stickyGroupsMs={:.3f} targetGroupsMs={:.3f} visibilityGroupsMs={:.3f} "
                  "specialOtherMs={:.3f} moveGroupFingerprint={:016x}", p.spawnRemaps, p.sortGroups, p.moveGroups, p.savePositions,
                  p.stickyGroups, p.targetGroups, p.visibilityGroups, std::max(0.0, p.specialGroups -
                  p.spawnRemaps - p.sortGroups - p.moveGroups - p.savePositions - p.stickyGroups -
                  p.targetGroups - p.visibilityGroups), p.moveGroupFingerprint);
    }
    if (Mod::get()->getLaunchFlag("verify-load-properties")) reportPropertyFingerprint(*sample.layer);
    sample = {};
    if (Mod::get()->getLaunchFlag("load-only") && benchmark::fullRun()) {
        benchmark::fullRunFinished(name, "load profile completed");
    }
}

template<class Decompress>
std::string timeDecompression(Decompress&& decompress) {
    if (!sample.layer || sample.inDecompress) return decompress();
    sample.inDecompress = true;
    ++sample.decompressCalls;
    Timer timer(&sample.decompressMs);
    auto result = decompress();
    sample.inDecompress = false;
    return result;
}

void enableWhenRequested(auto& modification, bool enabled = requested()) {
    if (enabled) return;
    for (auto& [name, hook] : modification.m_hooks) hook->setAutoEnable(false);
}

double* creationPhase(const GJBaseGameLayer* layer, double NativePhases::* field) {
    return sample.layer && (!layer || sample.layer == layer) && sample.creationDepth &&
        sample.setupStart == Clock::time_point{} ? &(sample.native.*field) : nullptr;
}

double* setupPhase(const GJBaseGameLayer* layer, double NativePhases::* field) {
    return sample.layer == layer && sample.setupStart != Clock::time_point{} &&
        sample.setupEnd == Clock::time_point{} ? &(sample.native.*field) : nullptr;
}
}

bool requested() {
    static const bool enabled = Mod::get()->getLaunchFlag("profile-load");
    return enabled;
}

double* stockSetupTime(PlayLayer* layer) {
    return sample.layer == layer ? &sample.stockSetupMs : nullptr;
}

void deferSetup(PlayLayer* layer) {
    if (sample.layer == layer) sample.deferred = true;
}

void finishSetup(PlayLayer* layer, bool cancelled) {
    if (sample.layer != layer || !sample.deferred) return;
    if (cancelled) {
        sample = {};
        return;
    }
    sample.setupEnd = Clock::now();
    reportIfReady();
}

class $modify(LoadProfilePlayLayer, PlayLayer) {
    static void onModify(auto& modification) {
        enableWhenRequested(modification);
        (void)modification.setHookPriority("PlayLayer::init", -100);
        (void)modification.setHookPriority("PlayLayer::prepareCreateObjectsFromSetup", -100);
        (void)modification.setHookPriority("PlayLayer::setupHasCompleted", -100);
    }

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        sample = {.layer = this, .start = Clock::now(), .inInit = true};
        const bool initialized = PlayLayer::init(level, dontCreateObjects);
        if (!initialized) {
            sample = {};
            return false;
        }
        sample.initMs = milliseconds(Clock::now() - sample.start);
        sample.inInit = false;
        reportIfReady();
        return true;
    }

    void prepareCreateObjectsFromSetup(std::string& levelString) {
        if (sample.layer != this) return PlayLayer::prepareCreateObjectsFromSetup(levelString);
        ++sample.prepareCalls;
        Timer timer(&sample.prepareMs);
        PlayLayer::prepareCreateObjectsFromSetup(levelString);
    }

    void processCreateObjectsFromSetup() {
        if (sample.layer != this) return PlayLayer::processCreateObjectsFromSetup();
        ++sample.createCalls;
        ++sample.creationDepth;
        const auto start = Clock::now();
        PlayLayer::processCreateObjectsFromSetup();

        const auto end = sample.setupStart == Clock::time_point{} ? Clock::now() : sample.setupStart;
        sample.createMs += milliseconds(end - start);
        --sample.creationDepth;
        reportIfReady();
    }

    void setupHasCompleted() {
        if (sample.layer != this) return PlayLayer::setupHasCompleted();
        sample.setupStart = Clock::now();
        PlayLayer::setupHasCompleted();
        if (sample.deferred) return;
        sample.setupEnd = Clock::now();
        reportIfReady();
    }

    void onExit() {
        if (sample.layer == this && !gdopti::isPausing(this)) sample = {};
        PlayLayer::onExit();
    }
};

class $modify(LoadProfileZipUtils, ZipUtils) {
    static void onModify(auto& modification) { enableWhenRequested(modification); }

    static std::string decompressString(const std::string& data, bool encrypt, int key) {
        return timeDecompression([&] { return ZipUtils::decompressString(data, encrypt, key); });
    }

    static std::string decompressString2(unsigned char* data, bool encrypt, int size, int key) {
        return timeDecompression([&] { return ZipUtils::decompressString2(data, encrypt, size, key); });
    }
};

class $modify(LoadProfileGameObject, GameObject) {
    static void onModify(auto& modification) { enableWhenRequested(modification, nativeDetailRequested()); }

    static GameObject* objectFromVector(std::vector<std::string>& values, std::vector<void*>& present,
                                        GJBaseGameLayer* layer, bool lowDetail) {
        auto* elapsed = creationPhase(layer, &NativePhases::objects);
        if (!elapsed || sample.inObjectParser) return GameObject::objectFromVector(values, present, layer, lowDetail);
        Timer timer(elapsed);
        sample.inObjectParser = true;
        auto* result = GameObject::objectFromVector(values, present, layer, lowDetail);
        sample.inObjectParser = false;
        return result;
    }

    static GameObject* createWithKey(int key) {
        Timer timer(sample.inObjectParser ? &sample.native.construct : nullptr);
        return GameObject::createWithKey(key);
    }
};

class $modify(LoadProfileNativePlayLayer, PlayLayer) {
    static void onModify(auto& modification) { enableWhenRequested(modification, nativeDetailRequested()); }

    void addObject(GameObject* object) {
        Timer timer(creationPhase(this, &NativePhases::registerObjects));
        PlayLayer::addObject(object);
    }
    void createObjectsFromSetupFinished() {
        Timer timer(creationPhase(this, &NativePhases::finishCreate));
        PlayLayer::createObjectsFromSetupFinished();
    }
    void optimizeColorGroups() {
        Timer timer(setupPhase(this, &NativePhases::colorGroups));
        PlayLayer::optimizeColorGroups();
    }
    void optimizeOpacityGroups() {
        Timer timer(setupPhase(this, &NativePhases::opacityGroups));
        PlayLayer::optimizeOpacityGroups();
    }
    void scanDynamicSaveObjects() {
        Timer timer(setupPhase(this, &NativePhases::dynamicSave));
        PlayLayer::scanDynamicSaveObjects();
    }
    void resetLevel() {
        Timer timer(setupPhase(this, &NativePhases::reset));
        PlayLayer::resetLevel();
    }
};

class $modify(LoadProfileBaseGameLayer, GJBaseGameLayer) {
    static void onModify(auto& modification) {
        enableWhenRequested(modification, nativeDetailRequested());
        (void)modification.setHookPriority("GJBaseGameLayer::optimizeMoveGroups", -100);
    }

    void addToSection(GameObject* object) {
        Timer timer(creationPhase(this, &NativePhases::sections));
        GJBaseGameLayer::addToSection(object);
    }
    void addToGroups(GameObject* object, bool duplicateTrigger) {
        Timer timer(creationPhase(this, &NativePhases::groups));
        GJBaseGameLayer::addToGroups(object, duplicateTrigger);
    }
    void createTextLayers() {
        Timer timer(setupPhase(this, &NativePhases::textLayers));
        GJBaseGameLayer::createTextLayers();
    }
    void updateSpecialGroupData() {
        Timer timer(setupPhase(this, &NativePhases::specialGroups));
        GJBaseGameLayer::updateSpecialGroupData();
    }
    void generateSpawnRemap() {
        Timer timer(setupPhase(this, &NativePhases::spawnRemaps));
        GJBaseGameLayer::generateSpawnRemap();
    }
    void sortGroups() {
        Timer timer(setupPhase(this, &NativePhases::sortGroups));
        GJBaseGameLayer::sortGroups();
    }
    void optimizeMoveGroups() {
        auto* elapsed = setupPhase(this, &NativePhases::moveGroups);
        Timer timer(elapsed);
        GJBaseGameLayer::optimizeMoveGroups();
        timer.switchTo(nullptr);
        if (!elapsed) return;
        uint64_t fingerprint = 0xcbf29ce484222325ull;
        const auto append = [&](uint32_t value) { fingerprint = (fingerprint ^ value) * 0x100000001b3ull; };
        for (const auto* groups : {&m_groups, &m_staticGroups, &m_optimizedGroups}) {
            append(static_cast<uint32_t>(groups->size()));
            for (const auto* group : *groups) {
                if (!group || !group->data) {
                    append(UINT32_MAX);
                    continue;
                }
                append(group->data->num);
                for (unsigned i = 0; i < group->data->num; ++i) {
                    const auto* obj = static_cast<GameObject*>(group->data->arr[i]);
                    append(obj ? static_cast<uint32_t>(obj->m_uniqueID) : UINT32_MAX);
                }
            }
        }
        sample.native.moveGroupFingerprint = fingerprint;
    }
    void prepareSavePositionObjects() {
        Timer timer(setupPhase(this, &NativePhases::savePositions));
        GJBaseGameLayer::prepareSavePositionObjects();
    }
    void sortStickyGroups() {
        Timer timer(setupPhase(this, &NativePhases::stickyGroups));
        GJBaseGameLayer::sortStickyGroups();
    }
    void generateTargetGroups() {
        Timer timer(setupPhase(this, &NativePhases::targetGroups));
        GJBaseGameLayer::generateTargetGroups();
    }
    void generateVisibilityGroups() {
        Timer timer(setupPhase(this, &NativePhases::visibilityGroups));
        GJBaseGameLayer::generateVisibilityGroups();
    }
    void updateLayerCapacity(std::string capacityString) {
        Timer timer(setupPhase(this, &NativePhases::layerCapacity));
        GJBaseGameLayer::updateLayerCapacity(std::move(capacityString));
    }
    void increaseBatchNodeCapacity() {
        Timer timer(setupPhase(this, &NativePhases::growBatches));
        GJBaseGameLayer::increaseBatchNodeCapacity();
    }
};
}
