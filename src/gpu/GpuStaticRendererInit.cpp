#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRendererInternal.hpp"
#include <Geode/Geode.hpp>
#include "../MiniStatsHud.hpp"

using namespace geode::prelude;
namespace gdopti::gpu {

bool GpuStaticRenderer::collectBatches() {
    auto* layer = layer_;

#define FEATHER_SHEETS(z) \
    {layer->m_glowLayer##z, "glow" #z}, {layer->m_gameLayer##z, "g" #z}, \
    {layer->m_gameBlendingLayer##z, "gb" #z}, {layer->m_game2Layer##z, "g2" #z}, \
    {layer->m_game2BlendingLayer##z, "g2b" #z}, {layer->m_pixelLayer##z, "px" #z}, \
    {layer->m_pixelBlendingLayer##z, "pxb" #z}, {layer->m_fireLayer##z, "fire" #z}, \
    {layer->m_fireBlendingLayer##z, "fireb" #z}
    const std::unordered_map<CCObject*, const char*> sheets{
        FEATHER_SHEETS(T4), FEATHER_SHEETS(T3), FEATHER_SHEETS(T2), FEATHER_SHEETS(T1),
        FEATHER_SHEETS(B1), FEATHER_SHEETS(B2), FEATHER_SHEETS(B3), FEATHER_SHEETS(B4),
        FEATHER_SHEETS(B5),
        {layer->m_fireBlendingLayerT5, "firebT5"}, {layer->m_pixelBlendingLayerT5, "pxbT5"},
        {layer->m_fireBlendingLayerB0, "firebB0"}, {layer->m_pixelBlendingLayerB0, "pxbB0"},
        {layer->m_gameBlendingLayerT5, "gbT5"}, {layer->m_game2BlendingLayerT5, "g2bT5"},
        {layer->m_game2LayerB0, "g2B0"}, {layer->m_gameBlendingLayerB0, "gbB0"},
        {layer->m_game2BlendingLayerB0, "g2bB0"}};
#undef FEATHER_SHEETS
    std::unordered_set<CCArray*> sceneArrays{layer->m_objects, layer->m_pChildren};
    for (auto* parent : {layer->m_objectLayer, layer->m_inShaderObjectLayer, layer->m_aboveShaderObjectLayer}) {
        if (!parent || !parent->m_pChildren) continue;
        sceneArrays.insert(parent->m_pChildren);
        auto* data = parent->m_pChildren->data;
        if (!data || data->num > data->max || (data->num && !data->arr)) return false;
        for (unsigned i = 0; i < data->num; ++i) {
            auto* child = data->arr[i];
            auto nameIt = child ? sheets.find(child) : sheets.end();
            if (nameIt == sheets.end()) continue;
            auto* batch = typeinfo_cast<Batch*>(child);
            if (!batch || batch->getParent() != parent || batches_.contains(batch)) continue;
            sceneArrays.insert(batch->m_pChildren);
            sceneArrays.insert(batch->getDescendants());
            auto& plan = batches_[batch];
            plan.owner = batch;
            plan.name = nameIt->second;
        }
    }

    for (auto* groups : {&layer->m_groups, &layer->m_staticGroups, &layer->m_optimizedGroups}) {
        for (auto* group : *groups) {
            if (!group) continue;
            if (sceneArrays.contains(group) || !typeinfo_cast<CCArray*>(static_cast<CCObject*>(group))) return false;
            auto* data = group->data;
            if (!data || data->num > data->max || (data->num && !data->arr)) return false;
        }
    }
    return true;
}

void GpuStaticRenderer::initSteps(PlayLayer* layer, bool force) {
    shutdown();
    debug_ = Mod::get()->getSettingValue<bool>("debug-options");
    auto* objects = layer && layer->m_objects ? layer->m_objects->data : nullptr;
    if (debug_) {
        trace_.start(Mod::get()->getSaveDir().native());
        std::string title = layer && layer->m_level ? layer->m_level->m_levelName.c_str() : "?";
        for (auto& c : title) if (c == '\r' || c == '\n') c = ' ';
        trace_.line(fmt::format("initSteps: enter level={} force={} totalObjects={}",
            title, int(force), objects ? objects->num : 0));
    }
    const auto available = ios::availableMemoryMb();
    if (!ios::replayAllowance(available)) {
        if (debug_) trace_.line("initSteps: fallback=memory-budget");
        *this = GpuStaticRenderer{};
        return;
    }
    const auto profile = ios::deviceProfile();
    warnings_.seen = ios::memoryWarningCount();
    const auto budget = ios::replayBudget(profile.physicalMemoryMb, available, sizeof(GpuSprite));
    slotCap_ = budget.slots;
    visibleCap_ = budget.visible;
    indexPageCap_ = budget.page;
    if (debug_) trace_.line(fmt::format("budget=[ram={}MB avail={}MB slotCap={} visCap={} pageCap={}]",
        profile.physicalMemoryMb, available, slotCap_, visibleCap_, indexPageCap_));

    if (!slotCap_ || (objects && uint64_t(objects->num) * 64 > ios::replayAllowance(available))) {
        if (debug_) trace_.line("initSteps: fallback=memory-budget");
        *this = GpuStaticRenderer{};
        return;
    }
    const auto& caps = ComputeBackend::capabilities();
#ifdef GEODE_IS_ANDROID
    constexpr int requiredSlots = 14;
#else
    constexpr int requiredSlots = 16;
#endif
    if (!objects || !objects->arr || objects->num > objects->max || !layer->m_objectLayer ||
        !caps.supported || caps.supportsFp64 || caps.maxWorkGroupSizeX < 128 ||
        caps.maxStorageBindings < requiredSlots || caps.maxComputeStorageBlocks < requiredSlots || !mobile::healthy()) {
        if (debug_) trace_.line("initSteps: fallback=preconditions");
        *this = GpuStaticRenderer{};
        return;
    }
    layer_ = layer;
    stripGlow_ = levelGraphics(*layer_).stripGlow;
    mobile::diagnostics(debug_);
    const char* reason = nullptr;
    if (!collectBatches()) reason = "scene arrays";
    else if (!classifySprites(force)) reason = "admission";
#ifdef GEODE_IS_ANDROID
    else if ((slots_ + 127) / 128 > unsigned(caps.maxWorkGroupCountX) ||
             uint64_t(slots_) * sizeof(GpuSprite) > uint64_t(caps.maxStorageBlockSize))
        reason = "GLES level exceeds dispatch or storage limit";
#endif
    if (!reason && ios::availableMemoryMb() <= ios::jetsamFloorMb) reason = "memory-budget";
    if (!reason) {
        const bool ok = submitComputePrograms();
        if (debug_) trace_.line(ok ? "programs: ok" : "programs: fail");
        if (!ok) reason = "pipeline creation";
    }

    const auto uploadMb = (budget.estimatedBytes() + (2u << 20) - 1) >> 21;
    if (!reason && ios::availableMemoryMb() <= ios::jetsamFloorMb + uploadMb) reason = "memory-budget";
    if (!reason) {
        const bool ok = uploadReplayBuffers();
        if (debug_) trace_.line(fmt::format("upload: {} slots={} capacity={} batches={}",
            ok ? "ok" : "fail", slots_, capacity_, batches_.size()));
        if (!ok) reason = "uploadReplayBuffers";
    }
    if (!reason && ios::availableMemoryMb() <= ios::jetsamFloorMb) reason = "memory-budget";
    if (!reason) {
        const bool ok = detachPromotedSections();
        if (debug_) trace_.line(fmt::format("detach: {} members={} backups={}",
            ok ? "ok" : "fail", members_.size(), backups_.size()));
        if (!ok) reason = "detachPromotedSections";
    }
    if (!reason && ios::availableMemoryMb() <= ios::jetsamFloorMb) reason = "memory-budget";
    if (reason) {
        if (debug_) trace_.line(fmt::format("initSteps: fallback={}", reason));
        if (debug_) log::info(FEATHER_REPLAY_NAME " replay native fallback at {} ({} candidates of {}, {})", reason,
            promotedCount(), classifiedCount(), force ? "Always GPU" : "Auto");
        shutdown();
        return;
    }

    for (const auto& member : members_)
        if (member.removed && !combos_[member.combo].anchors.empty())
            moving_.emplace(member.object.data(), &member);
    active_ = true;
    if (debug_) trace_.line("initSteps: active=1");
    if (debug_) log::info(FEATHER_REPLAY_NAME " promoted {} of {} non-trigger objects ({} decorations), {} quads, poseSlots={}, {} combos, {} anchors, {} channels ({})",
        promotedCount(), classifiedCount(), decorations_, slots_, liveParts_.size(), combos_.size(), anchors_.size(), channels_.size(),
        force ? "Always GPU bypassed density gate" : "Auto passed coverage and density");
}

}
#else
#include "GpuInitContext.hpp"
#include "GpuStaticRendererInternal.hpp"
#include "AutoCalibration.hpp"

#include "../LoadProfile.hpp"
#include "../MiniStatsHud.hpp"
#include "../RotationOptimization.hpp"
#include "../ScaleOptimization.hpp"

#include <Geode/Geode.hpp>
#include <Geode/utils/string.hpp>

#include <algorithm>
#include <array>
#include <bitset>
#include <charconv>
#include <chrono>
#include <fmt/format.h>
#include <limits>
#include <span>
#include <string_view>

using namespace geode::prelude;

namespace gdopti::gpu {

using namespace setup;

std::string_view InitContext::replayRejection(size_t replay, size_t liveCpu, size_t& requiredCoverage) const {

    const size_t effectWeightedReplay =
        replay + std::min(replay, stats.promotedArea + stats.promotedEnter + stats.promotedScale);
    const double avgDensity = averageReplayDensity(effectWeightedReplay);
    requiredCoverage = effectiveMinimumCoverage(
        autoThresholds, replay, avgDensity, peakReplayDensity, shaderTypes);
    log::info("{} level avg={:.0f} peak={} coverage={}% potato={} mode={}", autoCalibrationSummary(),
              minimumAverageDensity, minimumPeakDensity, requiredCoverage, potato, mode);
    if (replay == 0) return "no replay candidates";
    if (forceReplay) return {};
    if (100 * replay < requiredCoverage * (replay + liveCpu)) return "replay share below the minimum";
    if (peakReplayDensity < minimumPeakDensity && avgDensity < minimumAverageDensity) {
        return "replay density below the minimum";
    }
    return {};
}

std::generator<float> GpuStaticRenderer::initSteps(PlayLayer* layer, bool keepNativeDecorations, bool forceReplay, bool staged) {
    InitContext ctx(layer, keepNativeDecorations, forceReplay);
    ctx.staged = staged;
    shutdown();
    if (!checkInitPreconditions(ctx)) co_return;

    snapshotChannelBlending(ctx);
    readInitCapabilities(ctx);
    co_yield 85.5f;
    buildTriggerGraph(ctx);

    trackCpuTransforms_ = !replayTransforms_ || ctx.mod->hasLaunchArgument("snapshot-second") ||
        ctx.mod->hasLaunchArgument("snapshot-percent");
    ctx.measureReplayDensity();
    onVisibility(layer);

    co_yield 86.5f;
    prepareClassification(ctx);
    for (float progress : classifySprites(ctx)) co_yield progress;
    if (ctx.profileLoad && ctx.mod->getLaunchFlag("object-census")) {
        struct Bucket { uint32_t first = 0, split = 0; bool shared = false, sorted = false; };
        std::map<CCSpriteBatchNode*, std::map<int, Bucket>> batches;
        for (auto& entry : ctx.cls.entries) {
            auto& bucket = batches[entry.targetBatch][entry.zOrder];
            const auto id = entry.drawOrder;
            if (bucket.first && bucket.first != id) bucket.shared = true;
            bucket.first = id;
            if (entry.splitRoot) {
                if (bucket.split && bucket.split != id) bucket.sorted = true;
                bucket.split = id;
            }
        }
        size_t split = 0, shared = 0, sorted = 0, groups = 0, affected = 0;
        for (auto& [batch, depths] : batches) {
            bool hasSplit = false, hasSort = false;
            for (auto& [z, bucket] : depths) {
                if (!bucket.split) continue;
                hasSplit = true;
                hasSort |= bucket.sorted && batch->getBlendFunc().dst != GL_ONE;
                ++split;
                shared += bucket.shared;
                sorted += bucket.sorted && batch->getBlendFunc().dst != GL_ONE;
            }
            groups += hasSplit;
            affected += hasSort;
        }
        log::info("GPU sprite layouts: batches={} splitBatches={} splitDepths={} sharedDepths={} sortBatches={} sortDepths={}",
                  batches.size(), groups, split, shared, affected, sorted);
    }
    if (!acceptReplayCoverage(ctx)) co_return;

    std::unordered_map<CCSpriteBatchNode*, std::unordered_map<int, GameObject*>> firstSplit;
    size_t inspected = 0;
    for (auto& entry : ctx.cls.entries) {
        if (++inspected % 65536 == 0)
            co_yield 92.8f + 0.19f * static_cast<float>(inspected) / ctx.cls.entries.size();
        hasDualBlend_ |= (entry.sprite.flags & 6u) == 6u;

        if (!entry.splitRoot || entry.targetBatch->getBlendFunc().dst == GL_ONE) {
            entry.splitRoot = nullptr;
            continue;
        }
        auto*& first = firstSplit[entry.targetBatch][entry.zOrder];
        if (!first) first = entry.splitRoot;
        hasArrivalSort_ |= first != entry.splitRoot;
        entry.sectionSlot = static_cast<uint32_t>(entry.splitRoot->m_someOtherIndex);
        entry.drawOrder |= 0x80000000u;
    }
    co_yield 93.f;
    if (!prepareReplayPrograms(ctx)) co_return;

    co_yield 94.f;
    buildComboRoutes(ctx);
    co_yield 95.f;
    for (float progress : packSprites(ctx)) co_yield progress;
    co_yield 96.5f;
    indexReplayRoots(ctx);
    buildNodeGroups(ctx);
    co_yield 97.f;
    for (float progress : prepareOverdrawPass(ctx)) co_yield progress;
    totalPromotedQuads_ = overdrawPass_.hasTightHulls() ? overdrawPass_.totalPromotedQuads() : totalSprites_;

    for (float progress : uploadReplayBuffers(ctx, stitchProgram_ != 0, comboPatchProgram_ || spritePatchProgram_))
        co_yield progress;
    co_yield 99.f;

    ctx.phase.switchTo(ctx.profileLoad ? &ctx.shadersMs : nullptr);
    if (staged) {
        const auto start = gdopti::load::Clock::now();
        while (!areProgramsReady()) {
            const auto elapsed = gdopti::load::milliseconds(gdopti::load::Clock::now() - start);
            co_yield kLinkProgress + static_cast<float>(0.45 * elapsed / (1000. + elapsed));
        }
    }
    if (!finishComputePrograms()) {
        log::info("GPU renderer skipped: required replay shaders failed to link (mode={})", ctx.mode);
        shutdown();
        co_return;
    }
    ctx.phase.switchTo(nullptr);
    if (overdrawPassWanted_) {
        const auto& stats = overdrawPass_.stats();
        log::info("GPU depth pre-pass: enabled={}, blockingBatches={}, blockerSprites={} (uniqueRects={}), tightHulls={} (+{} quads, meanArea={:.1f}%), readbacks={}, rects={}, "
                  "cachedRects={}, analysisMs={:.1f}", overdrawPass_.enabled(), stats.eligibleGroups, stats.blockerSprites,
                  stats.uniqueBlockerRects,
                  stats.tightHullSprites, stats.tightHullExtraQuads, stats.tightHullMeanArea * 100.0,
                  stats.analyzedTextures, stats.analyzedRects, stats.cachedRects, stats.analysisMs);
    }

    if (hasScreenSprites_ && !keepNativeDecorations_ && !setUiPivotHook(true)) {
        shutdown();
        co_return;
    }
    detachPromotedObjects(ctx);
    parkSectionOrderObjects();
    detachGroupRoutes(ctx);
    registerPendingHeldFrames(ctx);
    for (auto* sprite : ctx.pack.suppressedRoots) {
        if (ctx.asBatch(sprite->getParent())) sprite->removeFromParentAndCleanup(false);
    }

    ctx.phase.switchTo(nullptr);
    active_ = true;
    lastComputedFrame_ = 0xFFFFFFFFu;
    setActiveRenderer(this);
    logInitSummary(ctx);
}

bool GpuStaticRenderer::checkInitPreconditions(InitContext& ctx) {
    auto& layer = ctx.layer;
    auto& keepNativeDecorations = ctx.keepNativeDecorations;
    auto& forceReplay = ctx.forceReplay;
    auto& mode = ctx.mode;
    auto& vendor = ctx.vendor;
    auto& renderer = ctx.renderer;
    auto& potato = ctx.potato;
    auto& count = ctx.count;
    auto& arr = ctx.arr;
    auto& firstObjectId = ctx.firstObjectId;
    auto& lastObjectId = ctx.lastObjectId;
    auto& shaderTypes = ctx.shaderTypes;
    auto& autoThresholds = ctx.autoThresholds;
    auto& minimumAverageDensity = ctx.minimumAverageDensity;
    auto& minimumPeakDensity = ctx.minimumPeakDensity;
    auto& textBatches = ctx.textBatches;

    if (!layer || !layer->m_objects || !layer->m_objects->data || !layer->m_objectLayer) {
        log::info("GPU renderer skipped: level has no object layer (mode={})", mode);
        return false;
    }
    if (!rotationHooksActive()) {
        log::info("GPU renderer skipped: compatible rotation hooks are unavailable (mode={})", mode);
        return false;
    }
    vendor = ComputeBackend::vendor();
    renderer = ComputeBackend::renderer();
    const auto adapter = utils::string::toLower(fmt::format("{} {}", vendor, renderer));
    if (!forceReplay && softwareRasterizer(adapter)) {
        log::info("GPU renderer skipped: software rasterizer (mode={}, vendor='{}', renderer='{}')", mode, vendor, renderer);
        return false;
    }
    const auto graphics = gdopti::levelGraphics(*layer);
    potato = !keepNativeDecorations && graphics.skipGuards && graphics.cullDeco && graphics.stripGlow &&
        graphics.stripParticles && graphics.worldPercent < 100;
    count = layer->m_objects->data->num;
    arr = reinterpret_cast<GameObject**>(layer->m_objects->data->arr);
    std::bitset<kLastShaderTrigger - kFirstShaderTrigger + 1> shaderTriggerTypes;
    firstObjectId = UINT32_MAX;
    lastObjectId = 0;

    std::array<const uint64_t*, 256> repeatedDepths{};
    for (auto* object : std::span(arr, count)) {
        if (!object) continue;
        const auto key = SpriteClassification::depth(*object);
        auto& repeated = repeatedDepths[static_cast<uint8_t>(key)];
        if (!repeated || *repeated != key) {
            const auto [depth, first] = ctx.cls.uniqueDepth.try_emplace(key, true);
            if (!first) {
                depth->second = false;
                repeated = &depth->first;
            }
        }
        firstObjectId = std::min(firstObjectId, object->m_uID);
        lastObjectId = std::max(lastObjectId, object->m_uID);
        const auto id = object->m_objectID;
        if (id >= kFirstShaderTrigger && id <= kLastShaderTrigger) shaderTriggerTypes.set(id - kFirstShaderTrigger);
    }
    shaderTypes = shaderTriggerTypes.count();
    if (!ComputeBackend::capabilities().supported) {
        log::info("GPU renderer skipped: required compute support is unavailable (mode={}, vendor='{}', renderer='{}')",
                  mode, vendor, renderer);
        return false;
    }
    autoThresholds = levelAutoThresholds(shaderTypes, potato);
    minimumAverageDensity = autoThresholds.minimumAverageDensity;
    minimumPeakDensity = autoThresholds.minimumPeakDensity;

    layer_ = layer;
    keepNativeDecorations_ = keepNativeDecorations;
    shaderLevel_ = shaderTypes != 0 && !potato;

    textBatches = {
        layer->m_textLayerT4, layer->m_textBlendingLayerT4,
        layer->m_textLayerT3, layer->m_textBlendingLayerT3,
        layer->m_textLayerT2, layer->m_textBlendingLayerT2,
        layer->m_textLayerT1, layer->m_textBlendingLayerT1,
        layer->m_textLayerB1, layer->m_textBlendingLayerB1,
        layer->m_textLayerB2, layer->m_textBlendingLayerB2,
        layer->m_textLayerB3, layer->m_textBlendingLayerB3,
        layer->m_textLayerB4, layer->m_textBlendingLayerB4,
        layer->m_textLayerB5, layer->m_textBlendingLayerB5,
    };
    return true;
}

void GpuStaticRenderer::readInitCapabilities(InitContext& ctx) {
    auto& potato = ctx.potato;
    auto& mod = ctx.mod;
    auto& approximateTransforms = ctx.approximateTransforms;
    auto& allowScale = ctx.allowScale;
    auto& storageBindings = ctx.storageBindings;
    auto& computeStorageBlocks = ctx.computeStorageBlocks;
    auto& allowArea = ctx.allowArea;
    auto& allowEnter = ctx.allowEnter;
    auto& allowRandomEnter = ctx.allowRandomEnter;

    mod = Mod::get();
    const auto graphics = gdopti::levelGraphics(*ctx.layer);
    skipGuards_ = graphics.skipGuards;
    fixRenderBugs_ = mod->getSettingValue<bool>("fix-gd-render-bugs");
    stripGlow_ = graphics.stripGlow && !keepNativeDecorations_;
    cullDeco_ = graphics.cullDeco && !keepNativeDecorations_;
    potatoMode_ = potato;
    profileStages_ = mod->getLaunchFlag("profile-gpu-stages");
    profileGpuElapsed_ = profileStages_ && elapsedQueries_.init();
    if (profileGpuElapsed_) {
        if (const auto ranges = mod->getLaunchArgument("profile-gpu-windows")) {
            const char* next = ranges->data();
            const auto* end = next + ranges->size();
            while (next != end) {
                unsigned start = 0, stop = 0;
                const auto [dash, firstError] = std::from_chars(next, end, start);
                if (firstError != std::errc{} || dash == end || *dash != '-') break;
                const auto [comma, lastError] = std::from_chars(dash + 1, end, stop);
                if (lastError != std::errc{} || stop <= start || (comma != end && *comma != ',')) break;
                elapsedQueries_.windows.push_back({start, stop});
                next = comma == end ? end : comma + 1;
            }
        }
    }
    if (profileStages_ && !profileGpuElapsed_) log::warn("GPU elapsed timer queries unavailable");
    approximateTransforms = mod->getLaunchFlag("gpu-test-approximate-transforms");
    allowScale = !approximateTransforms;
    storageBindings = 0;
    computeStorageBlocks = 0;
    if (!approximateTransforms) {
        storageBindings = ComputeBackend::capabilities().maxStorageBindings;
        computeStorageBlocks = ComputeBackend::capabilities().maxComputeStorageBlocks;
    }
    allowArea = storageBindings > static_cast<GLint>(kAreaBinding) &&
        computeStorageBlocks > static_cast<GLint>(kAreaBinding);
    allowEnter = storageBindings > static_cast<GLint>(kEnterBinding) &&
        computeStorageBlocks > static_cast<GLint>(kEnterBinding);
    allowRandomEnter = storageBindings > static_cast<GLint>(kRandomEnterRootsBinding) &&
        computeStorageBlocks > static_cast<GLint>(kRandomEnterRootsBinding) &&
        !mod->getLaunchFlag("gpu-disable-random-enter");

    overdrawPassWanted_ = graphics.worldPercent > 25 &&
        GpuOverdrawPass::available(storageBindings, computeStorageBlocks);
    consolidatedAdditive_.setEnabled(graphics.halfResAdditive && !keepNativeDecorations_);
}

bool GpuStaticRenderer::acceptReplayCoverage(InitContext& ctx) {
    auto& keepNativeDecorations = ctx.keepNativeDecorations;
    auto& forceReplay = ctx.forceReplay;
    auto& mode = ctx.mode;
    auto& vendor = ctx.vendor;
    auto& renderer = ctx.renderer;
    auto& potato = ctx.potato;
    auto& count = ctx.count;
    auto& shaderTypes = ctx.shaderTypes;
    auto& minimumAverageDensity = ctx.minimumAverageDensity;
    auto& minimumPeakDensity = ctx.minimumPeakDensity;
    auto& sectionWidth = ctx.sectionWidth;
    auto& levelLength = ctx.levelLength;
    auto& peakReplayDensity = ctx.peakReplayDensity;
    auto& liveCpuTotal = ctx.liveCpuTotal;
    auto& classified = ctx.classified;
    auto& coverage = ctx.coverage;
    auto& density = ctx.density;
    auto& storageLimit = ctx.storageLimit;
    auto& entries = ctx.cls.entries;
    auto& promoted = *ctx.cls.promoted;
    auto& nativeObjectsWithReplayedVisuals = ctx.cls.nativeObjectsWithReplayedVisuals;
    auto& nativeOrderMotion = ctx.cls.nativeOrderMotion;
    auto& rejFlags = ctx.stats.rejFlags;
    auto& hiddenFlags = ctx.stats.hiddenFlags;
    auto& audioFlags = ctx.stats.audioFlags;
    auto& containerFlags = ctx.stats.containerFlags;
    auto& diagnosticFlags = ctx.stats.diagnosticFlags;
    auto& hideFlags = ctx.stats.hideFlags;
    auto& invisibleFlags = ctx.stats.invisibleFlags;
    auto& disabledFlags = ctx.stats.disabledFlags;
    auto& disabled2Flags = ctx.stats.disabled2Flags;
    auto& invisibleBlockFlags = ctx.stats.invisibleBlockFlags;
    auto& usesAudioScaleFlags = ctx.stats.usesAudioScaleFlags;
    auto& customAudioScaleFlags = ctx.stats.customAudioScaleFlags;
    auto& nodeContainerFlags = ctx.stats.nodeContainerFlags;
    auto& uiObjectFlags = ctx.stats.uiObjectFlags;
    auto& replayedGameplay = ctx.stats.replayedGameplay;
    auto& promotedSolids = ctx.stats.promotedSolids;
    auto& promotedSlopes = ctx.stats.promotedSlopes;
    auto& promotedHazards = ctx.stats.promotedHazards;
    auto& liveGameplayCounts = ctx.stats.liveGameplayCounts;
    auto& liveDecorationCounts = ctx.stats.liveDecorationCounts;
    auto& liveContainerCounts = ctx.stats.liveContainerCounts;
    const auto averageReplayDensity = [&ctx](size_t replay) { return ctx.averageReplayDensity(replay); };

    size_t gameplayCount = promotedSolids + promotedSlopes + promotedHazards;
    for (auto count : liveGameplayCounts) gameplayCount += count;
    size_t liveDecorationCount = 0;
    for (auto count : liveDecorationCounts) liveDecorationCount += count;
    for (auto count : liveContainerCounts) liveDecorationCount += count;
    liveCpuTotal = gameplayCount + liveDecorationCount;
    if (!nativeOrderMotion.empty()) log::info("GPU retained native activation order: {} moving decorations", nativeOrderMotion.size());
    promotedCount_ = promoted.objects.size() + nativeObjectsWithReplayedVisuals.size();
    classified = promotedCount_ + liveCpuTotal;
    classifiedCount_ = classified;
    coverage = classified ? 100.0 * promotedCount_ / classified : 0.0;
    if (potatoMode_) {
        const auto decorationReplay = promotedCount_ - replayedGameplay;
        const auto decorations = decorationReplay + liveDecorationCount;
        log::info("Potato decoration coverage: {:.2f}% ({}/{}); retained gameplay={}",
            decorations ? 100.0 * decorationReplay / decorations : 0.0, decorationReplay, decorations,
            gameplayCount + replayedGameplay);
    }
    density = fmt::format("levelLength={:.2f} averageReplayPer1000={:.2f} peakReplay={} windowSections={} windowWidth={:.2f}",
        levelLength, averageReplayDensity(promotedCount_), peakReplayDensity, kReplayDensityWindowSections,
        kReplayDensityWindowSections * sectionWidth);
    size_t requiredCoverage = 0;
    if (const auto reason = ctx.replayRejection(promotedCount_, liveCpuTotal, requiredCoverage); !reason.empty()) {
        log::info("GPU renderer skipped: {} (mode={}, gpuReplay={}, liveCpu={}, coverage={:.2f}%, total={}, "
                  "shaderLevel={}, shaderTypes={}, minCoverage={}%, minAverageReplayPer1000={:.0f}, minPeakReplay={}, {}, "
                  "vendor='{}', renderer='{}')",
                  reason, mode, promotedCount_, liveCpuTotal, coverage, count, shaderLevel_, shaderTypes,
                  requiredCoverage, minimumAverageDensity, minimumPeakDensity, density, vendor, renderer);
        shutdown();
        return false;
    }
    const auto liveCount = [&](LiveDecoration category) { return liveDecorationCounts[static_cast<size_t>(category)]; };
    log::info("GPU object flags: hidden={}, audioOnly={}, customContainer={}, diagnostic={}, audioPromoted={}, rejected={} "
              "[m_isHide={}, m_isInvisible={}, m_isDisabled={}, m_isDisabled2={}, m_isInvisibleBlock={}, "
              "m_usesAudioScale={}, m_customAudioScale={}, m_addToNodeContainer={}, m_isUIObject={}]",
              hiddenFlags, audioFlags, containerFlags, diagnosticFlags, liveCount(LiveDecoration::AudioScale), rejFlags,
              hideFlags, invisibleFlags, disabledFlags, disabled2Flags, invisibleBlockFlags,
              usesAudioScaleFlags, customAudioScaleFlags, nodeContainerFlags, uiObjectFlags);
    storageLimit = ComputeBackend::capabilities().maxStorageBlockSize;
    const auto spriteLimit = static_cast<uint64_t>(storageLimit) /
        std::max(sizeof(GpuSprite), sizeof(ccV3F_C4B_T2F_Quad));
    if (entries.size() > spriteLimit) {
        log::info("GPU renderer skipped: {} sprites exceed GPU storage limit of {} (mode={})",
                  entries.size(), spriteLimit, mode);
        shutdown();
        return false;
    }
    return true;
}

bool GpuStaticRenderer::prepareReplayPrograms(InitContext& ctx) {
    auto& profileLoad = ctx.profileLoad;
    auto& shadersMs = ctx.shadersMs;
    auto& uploadMs = ctx.uploadMs;
    auto& phase = ctx.phase;
    auto& mode = ctx.mode;
    auto& zeroLengthEnterChannels = ctx.graph.zeroLengthEnterChannels;
    auto& classicEnterGeometry = ctx.graph.classicEnterGeometry;
    auto& scaleJournal = ctx.graph.scaleJournal;
    auto& hasMirrorPortals = ctx.graph.hasMirrorPortals;
    auto& entries = ctx.cls.entries;
    auto& spriteTreeSteps = ctx.cls.spriteTreeSteps;
    auto& syncedFrames = ctx.cls.syncedFrames;
    auto& allowGlow = ctx.cls.allowGlow;
    auto& allowSpriteTrees = ctx.cls.allowSpriteTrees;
    auto& replayedAudio = ctx.stats.replayedAudio;
    auto& promotedRotatedScale = ctx.stats.promotedRotatedScale;
    auto& promotedSkewComposites = ctx.stats.promotedSkewComposites;
    auto& promotedOffsetBounds = ctx.stats.promotedOffsetBounds;
    auto& promotedOrientedBounds = ctx.stats.promotedOrientedBounds;
    auto& pendingBoundsCount = ctx.stats.pendingBoundsCount;
    auto& promotedArea = ctx.stats.promotedArea;
    auto& journaledAreaScale = ctx.stats.journaledAreaScale;
    auto& journaledAreaRotate = ctx.stats.journaledAreaRotate;
    auto& promotedAreaVariance = ctx.stats.promotedAreaVariance;
    auto& promotedLinkedArea = ctx.stats.promotedLinkedArea;
    auto& usedEnterChannels = ctx.stats.usedEnterChannels;
    auto& promotedEnter = ctx.stats.promotedEnter;
    auto& promotedEdgeFade = ctx.stats.promotedEdgeFade;
    auto& promotedCustomGlow = ctx.stats.promotedCustomGlow;
    auto& rotatingDecorations = ctx.stats.rotatingDecorations;
    auto& syncedDecorations = ctx.stats.syncedDecorations;
    auto& disabledRotations = ctx.stats.disabledRotations;

    if (promotedArea) {
        pendingAreas_.resize(comboCpu_.size());
        activeAreaModes_.resize(comboCpu_.size());
        hasArea_ = true;
        areaUsesVariance_ = promotedAreaVariance != 0;
    }
    if (promotedEnter || areaFadeChannel_) {
        hasEnter_ = true;
        for (size_t channel = 0; channel < usedEnterChannels.size(); ++channel) {
            if (usedEnterChannels[channel]) {
                enterChannels_.push_back(static_cast<int>(channel));
                hasClassicEnter_ |= classicEnterGeometry[channel];
                static_assert(kEnterChannelWords == 4);
                if (ctx.graph.enterRotationState[channel]) enterRotationState_[channel / 32] |= 1u << (channel % 32);
                hasZeroLengthEnter_ |= zeroLengthEnterChannels[channel];
            }
        }
    }
    if (spriteTreeSteps.size() > (1u << 24u)) {
        log::info("GPU renderer skipped: {} sprite tree steps exceed the replay index limit (mode={})",
                  spriteTreeSteps.size(), mode);
        shutdown();
        return false;
    }
    phase.switchTo(profileLoad ? &uploadMs : nullptr);
    if (!spriteTreeSteps.empty()) {
        spriteTreeSsbo_ = ComputeBackend::createBuffer();
        ComputeBackend::bindUpload(spriteTreeSsbo_);
        ComputeBackend::upload(spriteTreeSteps.size() * sizeof(SpriteTreeTransform),
                     spriteTreeSteps.data(), BufferUsage::Static);
        ComputeBackend::bindUpload({});
    }
    ordinaryEdgeFade_ = promotedEdgeFade > 0;
    hasRotatingDecorations_ = rotatingDecorations != 0;
    if (hasRotatingDecorations_) log::info("GPU rotating decorations: {} replay objects", rotatingDecorations);
    if (disabledRotations) log::info("GPU disabled rotations: {} replay objects", disabledRotations);
    if (syncedDecorations) {
        syncedFramesSsbo_ = ComputeBackend::createBuffer();
        ComputeBackend::bindUpload(syncedFramesSsbo_);
        ComputeBackend::upload(syncedFrames.size() * sizeof(SyncedAtlasFrame), syncedFrames.data(), BufferUsage::Static);
        ComputeBackend::bindUpload({});
        log::info("GPU synced decorations: {} replay objects, {} atlas frames", syncedDecorations, syncedFrames.size());
    }
    hasAreaFadeState_ = hasArea_ && !fixRenderBugs_ && std::ranges::any_of(comboCpu_, [](const auto& combo) {
        return (combo.areaModes & areaModeBit(GJAreaActionType::Fade)) != 0u;
    });
    if (hasAreaFadeState_) {
        areaFadeStateBase_ = static_cast<uint32_t>(initialAnimationState_.size());
        initialAnimationState_.resize(areaFadeStateBase_ + 2u * entries.size(), 0u);
    } else {
        areaFadeStateBase_ = 0u;
    }
    if (hasRotatingDecorations_ && initialAnimationState_.empty()) initialAnimationState_.push_back(0u);
    if (!initialAnimationState_.empty()) {
        animationStateSsbo_ = ComputeBackend::createBuffer();
        ComputeBackend::bindUpload(animationStateSsbo_);
        ComputeBackend::upload(initialAnimationState_.size() * sizeof(uint32_t), initialAnimationState_.data(), BufferUsage::Dynamic);
        ComputeBackend::bindUpload({});
    }

    if ((replayTransforms_ || pendingBoundsCount || ctx.stats.varianceSpriteCount) &&
        !ComputeBackend::supportsBindingRestore()) {
        log::info("GPU renderer skipped: indexed buffer queries unavailable for replay");
        shutdown();
        return false;
    }
    if (journaledAreaScale) areaJournalModes_ |= areaModeBit(GJAreaActionType::Scale);
    if (journaledAreaRotate) areaJournalModes_ |= areaModeBit(GJAreaActionType::Rotate);
    phase.switchTo(profileLoad ? &shadersMs : nullptr);
    if (!submitComputePrograms(promotedRotatedScale > 0 || promotedLinkedArea > 0, allowGlow || allowSpriteTrees || promotedSkewComposites > 0,
                               promotedCustomGlow > 0, promotedOffsetBounds > 0 || promotedOrientedBounds > 0 || pendingBoundsCount > 0,
                               promotedAreaVariance != 0, hasMirrorPortals, replayedAudio != 0,
                               ctx.stats.classicScaleHandoff,
                               pendingBoundsCount || ctx.stats.varianceSpriteCount || std::ranges::any_of(entries, [](const auto& entry) {
                                   return entry.pendingHeldObject != nullptr;
                               }), !ctx.cls.vertexWeights.empty(), ctx.cls.blackChildOpacity, ctx.cls.rotatingDetail)) {
        log::info("GPU renderer skipped: required replay shaders are unavailable (mode={})", mode);
        shutdown();
        return false;
    }
    phase.switchTo(profileLoad ? &uploadMs : nullptr);

    if (replayTransforms_ && !entries.empty()) {
        const auto bytes = entries.size() * sizeof(ResetSeed);
        resetSeedSsbo_ = ComputeBackend::createBuffer();
        ComputeBackend::bindUpload(resetSeedSsbo_);
        ComputeBackend::resize(bytes, BufferUsage::Static);
        const auto allocated = ComputeBackend::allocatedSize();
        ComputeBackend::bindUpload({});
        if (!resetSeedSsbo_ || allocated != bytes) {
            log::info("GPU renderer skipped: cannot allocate reset data ({} bytes)", bytes);
            shutdown();
            return false;
        }
    }
    if (scaleJournal && !gdopti::enableScaleReplayHooks()) {
        log::info("GPU renderer skipped: required transform journaling hooks are unavailable (mode={})", mode);
        shutdown();
        return false;
    }
    return true;
}

std::generator<float> GpuStaticRenderer::prepareOverdrawPass(InitContext& ctx) {
    if (Mod::get()->getLaunchFlag("alpha-trim-audit")) {
        ctx.phase.switchTo(nullptr);
        logEmptyAlphaAudit(std::span(cpuSprites_.get(), totalSprites_), nodeGroups_);
    }
    ctx.phase.switchTo(nullptr);
    if (!overdrawPassWanted_) co_return;
    const auto graphics = gdopti::levelGraphics(*layer_);
    const bool buildTightHulls = !Mod::get()->getLaunchFlag("no-tight-hulls") &&
        (graphics.tightSprites || Mod::get()->getLaunchFlag("tight-hulls")) &&
        !ctx.keepNativeDecorations;
    std::vector<std::array<uint32_t, 2>> skipTightRanges;
    if (buildTightHulls && !detailDepths_.empty()) {
        skipTightRanges.reserve(detailDepths_.size());
        for (const auto& d : detailDepths_) skipTightRanges.push_back({d.first, d.end});
    }
    for (float fraction : overdrawPass_.prepare(std::span(cpuSprites_.get(), totalSprites_), nodeGroups_,
                                                layer_->m_uiTriggerUI, buildTightHulls, skipTightRanges))
        co_yield 97.f + 0.45f * fraction;
}

void GpuStaticRenderer::logInitSummary(InitContext& ctx) {
    auto& keepNativeDecorations = ctx.keepNativeDecorations;
    auto& forceReplay = ctx.forceReplay;
    auto& initStart = ctx.initStart;
    auto& profileLoad = ctx.profileLoad;
    auto& prescanMs = ctx.prescanMs;
    auto& classifyMs = ctx.classifyMs;
    auto& packMs = ctx.packMs;
    auto& detachMs = ctx.detachMs;
    auto& shadersMs = ctx.shadersMs;
    auto& uploadMs = ctx.uploadMs;
    auto& spriteUploadMs = ctx.spriteUploadMs;
    auto& frameStoresMs = ctx.frameStoresMs;
    auto& mode = ctx.mode;
    auto& vendor = ctx.vendor;
    auto& renderer = ctx.renderer;
    auto& potato = ctx.potato;
    auto& count = ctx.count;
    auto& shaderTypes = ctx.shaderTypes;
    auto& autoThresholds = ctx.autoThresholds;
    auto& allowScale = ctx.allowScale;
    auto& peakReplayDensity = ctx.peakReplayDensity;
    auto& liveCpuTotal = ctx.liveCpuTotal;
    auto& classified = ctx.classified;
    auto& coverage = ctx.coverage;
    auto& density = ctx.density;
    auto& affectedEnterChannels = ctx.graph.affectedEnterChannels;
    auto& scaleGroups = ctx.graph.scaleGroups;
    auto& nativeScaleGroups = ctx.graph.nativeScaleGroups;
    auto& areaGroups = ctx.graph.areaGroups;
    auto& nativeAreaGroups = ctx.graph.nativeAreaGroups;
    auto& nativeMotionGroups = ctx.graph.nativeMotionGroups;
    auto& promoted = *ctx.cls.promoted;
    auto& gradientTiles = ctx.cls.gradientTiles;
    auto& allowColorSprites = ctx.cls.allowColorSprites;
    auto& allowGlow = ctx.cls.allowGlow;
    auto& allowSpriteTrees = ctx.cls.allowSpriteTrees;
    auto& promotedSharedMotion = ctx.stats.promotedSharedMotion;
    auto& promotedFollowY = ctx.stats.promotedFollowY;
    auto& promotedKeyframe = ctx.stats.promotedKeyframe;
    auto& promotedCompositeBasicGlow = ctx.stats.promotedCompositeBasicGlow;
    auto& promotedKeyframeEnter = ctx.stats.promotedKeyframeEnter;
    auto& promotedDynamicRotate = ctx.stats.promotedDynamicRotate;
    auto& rejProt = ctx.stats.rejProt;
    auto& rejSubSprite = ctx.stats.rejSubSprite;
    auto& rejFlags = ctx.stats.rejFlags;
    auto& rejColorId = ctx.stats.rejColorId;
    auto& rejParent = ctx.stats.rejParent;
    auto& rejTexMismatch = ctx.stats.rejTexMismatch;
    auto& rejDynBlend = ctx.stats.rejDynBlend;
    auto& rejUnsupported = ctx.stats.rejUnsupported;
    auto& promotedGroupFollow = ctx.stats.promotedGroupFollow;
    auto& liveLayoutReasons = ctx.stats.liveLayoutReasons;
    auto& liveScaleReasons = ctx.stats.liveScaleReasons;
    auto& liveAreaReasons = ctx.stats.liveAreaReasons;
    auto& replayedRootVertexMods = ctx.stats.replayedRootVertexMods;
    auto& liveAreaEffects = ctx.stats.liveAreaEffects;
    auto& liveScaleEffects = ctx.stats.liveScaleEffects;
    auto& liveEnterEffects = ctx.stats.liveEnterEffects;
    auto& liveEdgeFades = ctx.stats.liveEdgeFades;
    auto& areaTriggerRejections = ctx.stats.areaTriggerRejections;
    auto& areaEnterRejections = ctx.stats.areaEnterRejections;
    auto& areaTintRejections = ctx.stats.areaTintRejections;
    auto& areaEdgeRejections = ctx.stats.areaEdgeRejections;
    auto& areaInstantScaleRejections = ctx.stats.areaInstantScaleRejections;
    auto& edgeBlendRejections = ctx.stats.edgeBlendRejections;
    auto& edgeEnterRejections = ctx.stats.edgeEnterRejections;
    auto& edgeAxisRejections = ctx.stats.edgeAxisRejections;
    auto& edgeTransformRejections = ctx.stats.edgeTransformRejections;
    auto& edgeGlowRejections = ctx.stats.edgeGlowRejections;
    auto& edgeIgnoreRejections = ctx.stats.edgeIgnoreRejections;
    auto& enterBasicBlackRejections = ctx.stats.enterBasicBlackRejections;
    auto& enterBasicGlowRejections = ctx.stats.enterBasicGlowRejections;
    auto& zeroBaseOp = ctx.stats.zeroBaseOp;
    auto& zeroQuad = ctx.stats.zeroQuad;
    auto& promotedScale = ctx.stats.promotedScale;
    auto& promotedRotatedScale = ctx.stats.promotedRotatedScale;
    auto& promotedScaleRotate = ctx.stats.promotedScaleRotate;
    auto& promotedAsymmetricScale = ctx.stats.promotedAsymmetricScale;
    auto& promotedSkewScale = ctx.stats.promotedSkewScale;
    auto& promotedSkewComposites = ctx.stats.promotedSkewComposites;
    auto& promotedCustomScaleBounds = ctx.stats.promotedCustomScaleBounds;
    auto& promotedOffsetBounds = ctx.stats.promotedOffsetBounds;
    auto& promotedOrientedBounds = ctx.stats.promotedOrientedBounds;
    auto& pendingBoundsCount = ctx.stats.pendingBoundsCount;
    auto& promotedArea = ctx.stats.promotedArea;
    auto& promotedRoutedTint = ctx.stats.promotedRoutedTint;
    auto& promotedInstantMoveArea = ctx.stats.promotedInstantMoveArea;
    auto& promotedBasicEnterAreaGeometry = ctx.stats.promotedBasicEnterAreaGeometry;
    auto& promotedEditedAreaMove = ctx.stats.promotedEditedAreaMove;
    auto& journaledAreaScale = ctx.stats.journaledAreaScale;
    auto& journaledAreaRotate = ctx.stats.journaledAreaRotate;
    auto& sampledAreaAffines = ctx.stats.sampledAreaAffines;
    auto& promotedStackedEnterScaleFade = ctx.stats.promotedStackedEnterScaleFade;
    auto& promotedAreaVariance = ctx.stats.promotedAreaVariance;
    auto& promotedLinkedArea = ctx.stats.promotedLinkedArea;
    auto& promotedLinkedTint = ctx.stats.promotedLinkedTint;
    auto& promotedAreaModes = ctx.stats.promotedAreaModes;
    auto& rejectedArea = ctx.stats.rejectedArea;
    auto& rejectedOnlyArea = ctx.stats.rejectedOnlyArea;
    auto& rejectedScaleSettings = ctx.stats.rejectedScaleSettings;
    auto& rejectedScaleGeometry = ctx.stats.rejectedScaleGeometry;
    auto& rejectedEnter = ctx.stats.rejectedEnter;
    auto& rejectedOnlyEnter = ctx.stats.rejectedOnlyEnter;
    auto& randomEnterRejections = ctx.stats.randomEnterRejections;
    auto& promotedEnter = ctx.stats.promotedEnter;
    auto& promotedAlternateAtlas = ctx.stats.promotedAlternateAtlas;
    auto& promotedColorSprites = ctx.stats.promotedColorSprites;
    auto& promotedGlow = ctx.stats.promotedGlow;
    auto& promotedGlowAndDetail = ctx.stats.promotedGlowAndDetail;
    auto& promotedNestedGlow = ctx.stats.promotedNestedGlow;
    auto& promotedEdgeFade = ctx.stats.promotedEdgeFade;
    auto& promotedSpriteTrees = ctx.stats.promotedSpriteTrees;
    auto& promotedCustomGlow = ctx.stats.promotedCustomGlow;
    auto& promotedAdditiveDetails = ctx.stats.promotedAdditiveDetails;
    auto& promotedRotatedChildren = ctx.stats.promotedRotatedChildren;
    auto& promotedNormalDetails = ctx.stats.promotedNormalDetails;
    auto& fixedFramesPromoted = ctx.stats.fixedFramesPromoted;
    auto& fixedFramesReady = ctx.stats.fixedFramesReady;
    auto& fixedFramesAuthored = ctx.stats.fixedFramesAuthored;
    auto& firstTexPremul = ctx.stats.firstTexPremul;
    auto& promotedSolids = ctx.stats.promotedSolids;
    auto& promotedSlopes = ctx.stats.promotedSlopes;
    auto& promotedHazards = ctx.stats.promotedHazards;
    auto& liveGameplayCounts = ctx.stats.liveGameplayCounts;
    auto& liveDecorationCounts = ctx.stats.liveDecorationCounts;
    auto& liveContainerCounts = ctx.stats.liveContainerCounts;
    auto& nativeContainers = ctx.stats.nativeContainers;
    auto& alignedGradientEdges = ctx.pack.alignedGradientEdges;
    const auto averageReplayDensity = [&ctx](size_t replay) { return ctx.averageReplayDensity(replay); };

    const auto liveCount = [&](LiveDecoration category) { return liveDecorationCounts[static_cast<size_t>(category)]; };
    const auto promotedLiveLayouts = liveCount(LiveDecoration::Layout);
    if (allowScale) log::info("GPU scale compatibility: {} supported targets, {} promoted objects",
                             scaleGroups.size(), promotedScale);
    if (!scaleGroups.empty() || !nativeScaleGroups.empty()) {
        log::info("GPU Scale rejections: {} settings, {} geometry", rejectedScaleSettings, rejectedScaleGeometry);
        for (const auto& [reason, count] : liveScaleReasons) {
            if (count) log::info("GPU Scale rejections: {}={}", reason, count);
        }
    }
    if (promotedLinkedArea) log::info("GPU linked Area geometry: {} promoted objects", promotedLinkedArea);
    if (promotedLinkedTint) log::info("GPU linked Area Tint: {} promoted objects", promotedLinkedTint);
    if (!affectedEnterChannels.empty()) {
        log::info("GPU Enter compatibility: {} channels, {} promoted objects, {} rejected ({} solely by Enter)",
                  enterChannels_.size(), promotedEnter, rejectedEnter, rejectedOnlyEnter);
        if (randomEnterRejections) {
            log::info("GPU Enter compatibility: {} rejected objects on channels that use Random Direction",
                      randomEnterRejections);
        }
        if (enterBasicBlackRejections || enterBasicGlowRejections) {
            log::info("GPU Enter layout rejections: Basic additive black={}, Basic glow={}",
                      enterBasicBlackRejections, enterBasicGlowRejections);
        }
    }
    {
        const auto& audit = ctx.stats.stageAudit;
        for (size_t i = 1; i < audit.enter.size(); ++i) {
            if (audit.enter[i]) log::info("GPU Enter stage rejection: {}={}",
                enterRejectionName(static_cast<EnterRejection>(i)), audit.enter[i]);
        }
        constexpr std::array<std::string_view, kNativeEnterReasonCount + 1> nativeReasons{
            "Custom settings", "Basic mode", "shared Custom/Classic side", "Classic override", "other"};
        for (size_t i = 0; i < audit.nativeEnterChannel.size(); ++i) {
            if (audit.nativeEnterChannel[i]) log::info("GPU Enter native channel objects (overlapping): {}={}",
                nativeReasons[i], audit.nativeEnterChannel[i]);
        }
        for (size_t i = 1; i < audit.detailRoute.size(); ++i) {
            if (audit.detailRoute[i]) log::info("GPU detail color route stage: {}={}",
                detailRouteRejectionName(static_cast<DetailRouteRejection>(i)), audit.detailRoute[i]);
        }
    }
    log::info("GPU fixed Enhanced frames: {} promoted objects ({} ready, {} authored)",
              fixedFramesPromoted, fixedFramesReady, fixedFramesAuthored);
    if (!areaGroups.empty() || !nativeAreaGroups.empty()) {
        log::info("GPU Area compatibility: {} supported targets, {} promoted objects ({} with variance), {} rejected ({} solely by Area)",
                  areaGroups.size(), promotedArea, promotedAreaVariance, rejectedArea, rejectedOnlyArea);
        log::info("GPU Area rejection gates (overlapping): triggers={}, Enter={}, shaderTint={}, edgeFade={}, instantMoveScale={}",
                  areaTriggerRejections, areaEnterRejections, areaTintRejections, areaEdgeRejections, areaInstantScaleRejections);
        for (const auto& [reason, count] : liveAreaReasons) {
            if (count) log::info("GPU Area live rejection: {}={}", reason, count);
        }
        log::info("GPU Area promotions by mode: Move={}, Rotate={}, Scale={}, Fade={}, Tint={}",
                  promotedAreaModes[0], promotedAreaModes[1], promotedAreaModes[2], promotedAreaModes[3], promotedAreaModes[4]);
        log::info("GPU Area and Enter detachment candidates: instantMoveArea={}, basicEnterAreaGeometry={}, editedAreaMove={}, stackedEnterScaleFade={}",
                  promotedInstantMoveArea, promotedBasicEnterAreaGeometry, promotedEditedAreaMove, promotedStackedEnterScaleFade);
        if (promotedRoutedTint) log::info("GPU Area routed direct Tint: {} detachment candidates", promotedRoutedTint);
        if (journaledAreaScale) log::info("GPU Area Scale journal: {} promoted objects", journaledAreaScale);
        if (journaledAreaRotate) log::info("GPU Area Rotate journal: {} promoted objects", journaledAreaRotate);
        if (sampledAreaAffines) log::info("GPU Area native affine sampling: {} promoted objects", sampledAreaAffines);
    }
    if (allowColorSprites) log::info("GPU color sprite compatibility: {} promoted objects", promotedColorSprites);
    if (allowColorSprites) log::info("GPU additive details: {} promoted objects", promotedAdditiveDetails);
    log::info("GPU rotated children: {} promoted objects", promotedRotatedChildren);
    if (!nativeMotionGroups.empty()) {
        log::info("GPU group anchor replay: {} linked Advanced Follow, {} Follow Player Y, {} Keyframe, {} Dynamic Rotate",
                  promotedSharedMotion, promotedFollowY, promotedKeyframe, promotedDynamicRotate);
        if (promotedKeyframeEnter)
            log::info("GPU Keyframe + Enter: {} objects", promotedKeyframeEnter);
    }
    for (const auto& [reason, count] : liveLayoutReasons) {
        log::info("GPU live layout: {}={}", reason, count);
    }
    if (promotedCompositeBasicGlow)
        log::info("GPU shared-pose Basic Enter glow: {} promoted objects", promotedCompositeBasicGlow);
    log::info("GPU sprite layouts: {} live promotions, {} live normal details, {} root vertex mods eligible for detachment",
              promotedLiveLayouts, promotedNormalDetails, replayedRootVertexMods);
    if (allowGlow) log::info("GPU glow compatibility: {} promoted objects, {} with color detail", promotedGlow, promotedGlowAndDetail);
    if (allowGlow) log::info("GPU nested glow: {} promoted objects", promotedNestedGlow);
    if (allowSpriteTrees) log::info("GPU sprite trees: {} promoted objects", promotedSpriteTrees);
    if (allowGlow) log::info("GPU custom glow color: {} promoted objects", promotedCustomGlow);
    if (promotedEdgeFade) log::info("GPU ordinary edge fade: {} promoted objects", promotedEdgeFade);
    if (liveEdgeFades) log::info("GPU ordinary edge fade rejection gates (overlapping): blend={}, Enter={}, axes={}, transform={}, glow={}, ignoreFade={}",
                                edgeBlendRejections, edgeEnterRejections, edgeAxisRejections,
                                edgeTransformRejections, edgeGlowRejections, edgeIgnoreRejections);
    if (allowScale) log::info("GPU rotated Scale: {} promoted objects", promotedRotatedScale);
    if (allowScale) log::info("GPU concurrent Scale and Rotate: {} promoted objects", promotedScaleRotate);
    if (allowScale) log::info("GPU Scale geometry: {} asymmetric, {} skewed, {} custom bounds",
                                    promotedAsymmetricScale, promotedSkewScale, promotedCustomScaleBounds);
    if (allowScale) log::info("GPU skew composites: {} promoted objects", promotedSkewComposites);
    if (allowScale) log::info("GPU special bounds: {} off-center, {} oriented",
                                    promotedOffsetBounds, promotedOrientedBounds);
    if (pendingBoundsCount) log::info("GPU bounds waiting for native offset: {} objects", pendingBoundsCount);
    log::info("GPU atlas routing: {} promoted objects with resolved alternate atlases",
                                  promotedAlternateAtlas);
    log::info("GPU live routing: {} objects with unmatched replay batches, {} other sprite objects",
              liveCount(LiveDecoration::AtlasRoute), liveCount(LiveDecoration::Other));
    if (const auto labels = liveCount(LiveDecoration::BitmapText)) {
        log::info("GPU bitmap text: {} objects using GD's live glyph quads", labels);
    }
    const auto initMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - initStart).count();
    if (profileLoad) {
        log::info("Load GPU phases: initMs={:.3f} prescanMs={:.3f} classifyMs={:.3f} packMs={:.3f} "
                  "detachMs={:.3f} shadersMs={:.3f} uploadMs={:.3f} spriteUploadMs={:.3f} frameStoresMs={:.3f}",
                  initMs, prescanMs, classifyMs, packMs, detachMs, shadersMs, uploadMs + spriteUploadMs + frameStoresMs,
                  spriteUploadMs, frameStoresMs);
    }
    log::info(
        "GPU renderer active: promoted={}/{} objects gpuReplay={} liveCpu={} coverage={:.2f}% mode={} shaderLevel={} shaderTypes={} "
        "{} vendor='{}' renderer='{}' "
        "diffKeepsReplayOnCpu={} skipGuards={} fixRenderBugs={} potatoMode={} detachedAtSetup={} sectionOrderKept={} across {} nodeGroups ({} chunks, {} combos, {} extraColorSlots, {} GPU HSV slots, firstTexPremul={}, zeroBaseOp={}, zeroQuad={}) "
        "[rej: prot={}, subSprite={}, flags={}, colorId={}, parent={}, texMismatch={}, dynBlend={}, unsupported={}] initMs={:.3f}",
        classified, count,
        promotedCount_, liveCpuTotal, coverage, mode, shaderLevel_, shaderTypes, density, vendor, renderer,
        keepNativeDecorations_, skipGuards_, fixRenderBugs_, potatoMode_,
        keepNativeDecorations_ ? 0 : promoted.objects.size(), sectionOrderRetained_,
        nodeGroups_.size(), totalChunks_, comboCpu_.size(), flatColorSlots_.size(), denseColorSlots_,
        firstTexPremul, zeroBaseOp, zeroQuad,
        rejProt, rejSubSprite, rejFlags, rejColorId, rejParent, rejTexMismatch, rejDynBlend, rejUnsupported, initMs
    );
    if (!gradientTiles.empty()) {
        log::info("GPU gradient atlas seams: inset {} replay quads, aligned {} edge pairs",
                  gradientTiles.size(), alignedGradientEdges);
    }
    log::info("GPU object promotions: decorations={}, liveLayouts={}, solids={}, slopes={}, hazards={}, animatedHazards={}, "
              "portals={}, pads={}, orbs={}, special={}, modifiers={}, anchors={}, followKeyframe={}, liveAnimatedDecorations={}",
              promotedCount_, promotedLiveLayouts, promotedSolids, promotedSlopes, promotedHazards,
              liveGameplayCounts[0], liveGameplayCounts[1], liveGameplayCounts[2],
              liveGameplayCounts[3], liveGameplayCounts[4], liveGameplayCounts[5],
              liveCount(LiveDecoration::Anchor), liveCount(LiveDecoration::MotionTarget), liveCount(LiveDecoration::Animation));
    log::info("GPU fallback promotions: groupFollowReplay={}, audioScale={}, nativeEffects={} "
              "[area={}, scale={}, enter={}, edgeFade={}]",
              promotedGroupFollow, liveCount(LiveDecoration::AudioScale), liveCount(LiveDecoration::Effect),
              liveAreaEffects, liveScaleEffects, liveEnterEffects, liveEdgeFades);
    log::info("GPU container coverage: ui={}, custom={}, both={}, retained={}",
              liveContainerCounts[0], liveContainerCounts[1], liveContainerCounts[2], nativeContainers);
    log::info("GPU interaction promotions: secretCoins={}, userCoins={}, collectibles={}, breakables={}",
              liveGameplayCounts[static_cast<size_t>(LiveGameplay::SecretCoin)],
              liveGameplayCounts[static_cast<size_t>(LiveGameplay::UserCoin)],
              liveGameplayCounts[static_cast<size_t>(LiveGameplay::Collectible)],
              liveGameplayCounts[static_cast<size_t>(LiveGameplay::Breakable)]);
}

}
#endif
