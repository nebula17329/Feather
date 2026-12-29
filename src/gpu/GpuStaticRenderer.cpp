#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRendererInternal.hpp"
#include <Geode/Geode.hpp>
using namespace geode::prelude;
namespace gdopti::gpu {

void GpuStaticRenderer::shutdown() {
    if (!layer_) return;
    if (debug_) trace_.line(fmt::format("shutdown: enter detached={} pending={}", int(detached_), int(pendingShutdown_)));
    active_ = false;
    pendingShutdown_ = false;
    mobile::resetFrame();
    restoreObjects();
    ComputeBackend::destroyDraw(buffers_);
    for (auto* b : {&sprites_, &poseMap_, &livePoses_, &effects_, &easing_, &variance_, &blends_, &colors_, &groups_, &scratch_, &scratchIds_, &counter_, &ids_,
                    &buffers_.vertices, &buffers_.commands, &buffers_.stitchedCommands})
        ComputeBackend::destroyBuffer(*b);
    mobile::diagnostics(false);
    auto trace = std::move(trace_);
    const bool debug = debug_;
    *this = GpuStaticRenderer{};
    if (debug) trace.line("shutdown: done detached=0 pending=0");
}

void GpuStaticRenderer::snapshotCheckpoint(PlayLayer* layer, CheckpointObject* cp, bool created) {
    if (active_ && ownsLayer(layer))
        checkpoints_.capture(cp, created, layer->m_dynamicSaveObjects, moving_, combos_, anchors_);
}

void GpuStaticRenderer::reconcileCheckpoints(PlayLayer* layer, bool restored) {
    if (!ownsLayer(layer)) return;

    frame_ = ~0u;
    if (restored) {
        enterEpoch_ += 4;
        for (auto& list : dispatches_) list.clear();
    }
    if (restored && debug_ && std::exchange(firstRestore_, false))
        log::info(FEATHER_REPLAY_NAME " replay reset/checkpoint restored, resampling {} anchors", anchors_.size());
}

}
#else
#include "GpuStaticRendererInternal.hpp"
#include "SpritePacker.hpp"
#include "../SectionMath.hpp"
#include "PotatoShader.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/CheckpointObject.hpp>
#include <Geode/binding/GJEffectManager.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/PlayLayer.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <functional>
#include <span>

using namespace geode::prelude;

namespace gdopti::gpu {
namespace {

GpuStaticRenderer* gActiveRenderer = nullptr;

CCNode* batchChild(CCNode* node, CCSpriteBatchNode* batch) {
    while (node && node->getParent() != batch) {
        node = node->getParent();
    }
    return node;
}

}

GpuStaticRenderer* activeRenderer() {
    return gActiveRenderer;
}

void setActiveRenderer(GpuStaticRenderer* renderer) {
    if (gActiveRenderer && gActiveRenderer != renderer) gActiveRenderer->restoreNativeAtlases();
    gActiveRenderer = renderer;
}

void GpuStaticRenderer::reportStageProfile() {
    if (!profileStages_ || !active_ || std::exchange(stageProfileReported_, true)) return;
    using Microseconds = std::chrono::duration<double, std::micro>;
    const auto& profile = stageProfile_;
    const auto frames = profile.drawFrames;
    const auto perFrame = [frames](double us) { return frames ? us / frames : 0.0; };
    std::string stages;
    auto append = [&](const char* name, GpuStage first, GpuStage second = GpuStage::count) {
        auto sample = profile.samples[static_cast<size_t>(first)];
        if (second != GpuStage::count) {
            const auto& other = profile.samples[static_cast<size_t>(second)];
            sample.elapsed += other.elapsed;
            sample.calls = std::max(sample.calls, other.calls);
        }
        const auto us = Microseconds(sample.elapsed).count();
        fmt::format_to(std::back_inserter(stages), " {}={:.0f}us/{}calls/{:.3f}us-frame",
                       name, us, sample.calls, perFrame(us));
    };
    append("frameSetup", GpuStage::frameSetup);
    append("colors", GpuStage::colors);
    append("combos", GpuStage::comboInputs, GpuStage::comboUpload);
    append("comboInputs", GpuStage::comboInputs);
    append("comboUpload", GpuStage::comboUpload);
    append("prepChunks", GpuStage::prepChunks);
    append("uploads", GpuStage::chunkUploads, GpuStage::inputUploads);
    append("chunkUploads", GpuStage::chunkUploads);
    append("inputUploads", GpuStage::inputUploads);
    append("compute", GpuStage::compute);
    append("drawHook", GpuStage::drawHook);
    append("drawChunks", GpuStage::drawChunks);
    append("visHooks", GpuStage::visHooks);
    append("visCompute", GpuStage::visCompute);
    append("particleSubmit", GpuStage::particleSubmit);
    append("particleFlush", GpuStage::particleFlush);
    append("atlasTransforms", GpuStage::atlasTransforms);
    append("atlasMerge", GpuStage::atlasMerge);
    append("quadCompare", GpuStage::quadCompare);
    append("comboAnchors", GpuStage::comboAnchors);
    append("comboVisibility", GpuStage::comboVisibility);
    append("comboArea", GpuStage::comboArea);
    append("sectionTransforms", GpuStage::sectionTransforms);
    append("vaoQuery", GpuStage::vaoQuery);
    append("programQuery", GpuStage::programQuery);
    append("particleState", GpuStage::particleState);
    append("particleUpload", GpuStage::particleUpload);
    append("particleDraw", GpuStage::particleDraw);
    append("standaloneDraw", GpuStage::standaloneDraw);
    append("nativeAtlasDraw", GpuStage::nativeAtlasDraw);
    append("resetLevel", GpuStage::resetLevel);
    append("particleReset", GpuStage::particleReset);
    append("resetBegin", GpuStage::resetBegin);
    append("resetFinish", GpuStage::resetFinish);
    append("checkpointSave", GpuStage::checkpointSave);
    append("checkpointRestore", GpuStage::checkpointRestore);
    append("checkpointCreate", GpuStage::checkpointCreate);
    append("checkpointLoad", GpuStage::checkpointLoad);
    append("resetSubmit", GpuStage::resetSubmit);
    append("comboCopy", GpuStage::comboCopy);
    append("resetBounds", GpuStage::resetBounds);
    log::info("GPU stages '{}': frames={}, replayCacheHits={} ({:.1f}%), cacheMiss[inv={}, pend={}, state={}, aff={}, cnt={}, ord={}, ovd={}, oth={}], groupsDrawn={}, groupsSkipped={}, directStock={}, "
              "promotedChunksDispatched={}, promotedChunksTotal={}, promotedChunksPerFrame={:.2f}/{:.2f}, drawCallsPerFrame={:.2f}, "
              "colorUploadBytesPerFrame={:.2f}, particleBarrierFlushes={}, particleProgramQueries={}{}",
              layer_->m_level->m_levelName, frames, profile.replayCacheHits,
              frames ? 100.0 * static_cast<double>(profile.replayCacheHits) / static_cast<double>(frames) : 0.0,
              profile.replayCacheMisses[0], profile.replayCacheMisses[1], profile.replayCacheMisses[2],
              profile.replayCacheMisses[3], profile.replayCacheMisses[4], profile.replayCacheMisses[5],
              profile.replayCacheMisses[6], profile.replayCacheMisses[7],
              profile.groupsDrawn, profile.groupsSkipped,
              profile.directStockHits, profile.promotedChunksDispatched, profile.promotedChunksTotal,
              static_cast<double>(profile.promotedChunksDispatched) / frames,
              static_cast<double>(profile.promotedChunksTotal) / frames,
              perFrame(static_cast<double>(profile.groupsDrawn)),
              perFrame(static_cast<double>(profile.colorUploadBytes)), profile.particleBarrierFlushes,
              profile.particleProgramQueries, stages);
    log::info("GPU section tiles at end: {} total, {} permanently unbounded", sectionTiles_.size(),
              std::ranges::count(sectionTiles_, kUnboundedSections, &SectionTile::sections));
    if (profileGpuElapsed_) {
        log::info("GPU elapsed '{}': gpuComputeUs={:.3f}, gpuDrawUs={:.3f}, resolvedFrames={}, "
                  "skippedFrames={}, pendingFrames={}, gpuStitchUs={:.3f}, gpuArrivalUs={:.3f}",
                  layer_->m_level->m_levelName, elapsedQueries_.meanUs(GpuElapsedQueries::Stage::compute),
                  elapsedQueries_.meanUs(GpuElapsedQueries::Stage::draw), elapsedQueries_.resolvedFrames,
                  elapsedQueries_.skippedFrames, elapsedQueries_.pendingFrames(),
                  elapsedQueries_.meanUs(GpuElapsedQueries::Stage::stitch),
                  elapsedQueries_.meanUs(GpuElapsedQueries::Stage::arrival));
        for (const auto& window : elapsedQueries_.windows) {
            log::info("GPU window [{}..{}) s: resolvedFrames={}, gpuComputeUs={:.3f}, "
                      "gpuStitchUs={:.3f}, gpuDrawUs={:.3f}, promotedChunksPerFrame={:.2f}, gpuArrivalUs={:.3f}",
                      window.start, window.end, window.frames,
                      window.meanUs(GpuElapsedQueries::Stage::compute),
                      window.meanUs(GpuElapsedQueries::Stage::stitch),
                      window.meanUs(GpuElapsedQueries::Stage::draw),
                      window.draws ? static_cast<double>(window.chunks) / window.draws : 0.0,
                      window.meanUs(GpuElapsedQueries::Stage::arrival));
        }
    }
}

void GpuStaticRenderer::reportOverdrawPass() {
    if (!overdrawPass_.enabled() || !active_ || std::exchange(overdrawPassReported_, true)) return;
    const auto& stats = overdrawPass_.stats();
    log::info("GPU depth pre-pass run '{}': activeFrames={}, inactiveFrames={}, testedDraws={}, "
              "untestedDraws={}, orderChanges={}, unsafeFrames={}, routingChanges={}, depthPasses={}, "
              "noDepthPasses={}, skippedPasses={}, emptySegments={}, targetChanges={}, targetDepthAttached={}, targetDepthRefused={}, meanCoverage={:.3f}, lowCoverageFrames={}",
              layer_->m_level->m_levelName, stats.activeFrames, stats.inactiveFrames, stats.testedDraws,
              stats.untestedDraws, stats.orderChanges, stats.unsafeFrames, stats.routingChanges, stats.depthPasses,
              stats.noDepthPasses, stats.skippedPasses, stats.emptySegments, stats.targetChanges, stats.targetDepthAttached,
              stats.targetDepthRefused,
              stats.coverageSamples ? stats.coverageSum / static_cast<double>(stats.coverageSamples) : 0.0,
              stats.lowCoverageFrames);
    if (consolidatedAdditive_.enabled()) {
        const auto& addStats = consolidatedAdditive_.stats();
        log::info("GPU half-res additive run '{}': batchesDeferred={}, flushes={}, depthMaskedPasses={}, skippedSmallViewport={}",
                  layer_->m_level->m_levelName, addStats.batchesDeferred, addStats.flushes,
                  addStats.depthMaskedPasses, addStats.skippedSmallViewport);
    }
}

void GpuStaticRenderer::shutdown() {
    reportStageProfile();
    reportOverdrawPass();
    overdrawPassReported_ = false;
    overdrawPass_.reset();
    consolidatedAdditive_.reset();
    overdrawPassWanted_ = false;
    chunkUpload_.clear();
    uOcclusionTableLoc_ = uBlockerCapacityLoc_ = uBlockerRectBaseLoc_ = uBlockerMarginsLoc_ = -1;
    uTightQuadOffsetLoc_ = uQuadOffsetBaseLoc_ = -1;
    if (profileGpuElapsed_) elapsedQueries_.reset();
    profileGpuElapsed_ = false;
    profileStages_ = stageProfileReported_ = false;
    stageProfile_ = {};
    if (gActiveRenderer == this) setActiveRenderer(nullptr);
    active_ = false;
    layer_ = nullptr;
    promotedCount_ = 0;
    classifiedCount_ = 0;
    totalSprites_ = 0;
    totalPromotedQuads_ = 0;
    totalChunks_ = 0;
    nodeGroups_.clear();
    practiceCheckpoints_.clear();
    baselineCheckpoint_.clear();
    baselineCheckpoint_.shrink_to_fit();
    pendingPracticeSpills_ = 0;
    practiceCheckpointUses_ = 0;
    initialSections_ = {};
    variancePatches_.clear();
    checkpointWords_ = areaPositionCount_ = clockCount_ = 0;
    hasDualBlend_ = hasArrivalSort_ = false;
    ComputeBackend::destroyBuffer(arrivalSsbo_);
    arrivalProgram_ = arrivalSlots_ = 0;
    arrivalPass_ = 1;
    detailDepths_.clear();
    detailRanges_.clear();
    resetProgram_ = 0;
    ComputeBackend::destroyBuffer(resetSeedSsbo_);
    ComputeBackend::destroyBuffer(resetClockSsbo_);
    resetPending_ = false;
    cpuSprites_.reset();
    pendingTransforms_.clear();
    transformSteps_.clear();
    replayChunks_.clear();
    replaySpriteRanges_.clear();
    pendingTransformCombos_.clear();
    pendingAreas_.clear();
    activeAreaModes_.clear();
    for (auto& dispatches : areaDispatches_) dispatches.clear();
    changedAreaDispatches_ = 0;
    lastAreaFadeCounter_ = 0;
    linkedAreaCombos_.clear();
    linkedMoveRoutes_.clear();
    linkedVisuals_.clear();
    linkedVisualCombos_.clear();
    for (auto& combos : activeAreaCombos_) combos.clear();
    areaSteps_.clear();
    areaJournalSteps_.clear();
    clearAreaResets();
    areaResetModes_.clear();
    areaTables_.clear();
    areaUsesEasing_ = false;
    areaVarianceLimit_.reset();
    areaTableVersion_ = 0;
    varianceSprites_.clear();
    areaUsesVariance_ = false;
    shaderLevel_ = false;
    replayTransforms_ = false;
    ordinaryEdgeFade_ = false;
    skipGuards_ = fixRenderBugs_ = stripGlow_ = cullDeco_ = false;
    potatoMode_ = false;
    keepNativeDecorations_ = false;
    emitterStacks_.clear();
    fontGuards_.clear();
    suppressAttachmentById_.clear();
    suppressAttachmentOverflow_.clear();
    uAudioPulseLoc_ = -1;
    audioPulse_.reset();
    uRotationStepLoc_ = -1;
    hasRotatingDecorations_ = false;
    rotationStep_.reset();
    uSyncedClockLoc_ = -1;
    uSyncedVisitLoc_ = -1;
    syncedVisit_ = 0;
    syncedClock_.reset();
    lastSaveCkptFrame_ = 0xFFFFFFFFu;
    lastFrameReusedCache_ = false;
    lastSaveCkptRanVisOnly_ = false;
    visSnapshot_ = {};
    externalExtrapolation_ = false;
    visAnchorsCaptured_ = false;
    extrapOffsetCombos_.clear();
    reportFeatherExtrapDiag();
    diagGpuExtrapDraws_ = diagGpuExtrapCombos_ = diagGpuExtrapRotScale_ = 0;
    diagGpuExtrapColors_ = diagGpuExtrapOpacities_ = 0;
    featherExtrapCompiled_ = false;
    uExtrapSubTickSecLoc_ = -1;
    featherExtrapActive_ = false;
    featherExtrapAlpha_ = 0.0;
    featherExtrapSubTickSec_ = 0.0;
    clearFeatherExtrapHistory();
    extrapCurrCenters_.clear();
    extrapMovedCombos_.clear();
    extrapMovedFlags_.clear();
    tickComboDeltas_.clear();
    touchedTickComboDeltas_.clear();
    touchedTickComboFlags_.clear();
    extrapCurrColors_.clear();
    extrapTouchedColorSlots_.clear();
    extrapTouchedColorFlags_.clear();
    extrapOpacityCombos_.clear();
    extrapOpacityCombosBuilt_ = false;
    extrapCurrOpacities_.clear();
    visibilityPending_ = false;
    initialAnimationState_.clear();
    visibilityWarp_ = 1.0f;
    visibilityWarpChanged_ = false;
    spriteObjIds_.clear();
    spriteObjects_.clear();
    detachedSectionObjects_.clear();
    detachedGroupObjects_.clear();
    spriteOrder_.clear();
    potatoNativeDecorations_.clear();
    reportHeldFrames();
    setHeldFrameHook(false);
    setUiPivotHook(false);
    pendingHeldFrames_.clear();
    pendingHeldById_.clear();
    readyHeldFrames_.clear();
    heldFramesToDetach_.clear();
    heldFramePatches_.clear();
    boundsPatches_.clear();
    heldCenterSamples_.clear();
    heldDetachAge_ = 0;
    resolvedHeldFrames_ = resolvedAreaHeldFrames_ = incompatibleHeldFrames_ = 0;
    pendingBounds_.clear();
    boundsReady_ = {};
    boundsDetachedReady_ = {};
    boundsAffectedGroups_ = {};
    promotedRootsById_.clear();
    promotedRootOverflow_.clear();
    promotedChunks_.clear();
    sectionBounds_.clear();
    sectionTiles_.clear();
    activationCombos_.clear();
    affineTilesByCombo_.clear();
    multiTargetGroups_.clear();
    dirtySectionTiles_.clear();
    sectionTileBuckets_.clear();
    sectionTileWords_.clear();
    keptSectionRanges_.clear();
    comboBoundRanges_.clear();
    tileBoundIndices_.clear();
    comboHasMarginBounds_.clear();
    scaleMarginEntries_.clear();
    hasUnboundedTiles_ = false;
    chunkCombos_.clear();
    chunkExtraColors_.clear();
    alwaysActiveExtraColorSlots_.clear();
    retiringColorTiles_.clear();
    comboSeenFrame_.clear();
    selectedCombos_.clear();
    selectedAffineCombos_.clear();
    allAffineCombos_.clear();
    selectedAreaCombos_.clear();
    replayCache_ = {};
    comboSelection_ = 0;
    activeAreaMoveBounds_.clear();
    unboundedAreaMoves_.clear();
    nextUnboundedAreaMoves_.clear();
    areaMoveEasings_.clear();
    areaMoveBoundsDirty_ = false;
    sectionTilesDirty_ = true;
    selectedSectionsValid_ = false;
    hasScreenSprites_ = false;
    buildSectionBounds_ = false;
    chunkSectionsValid_ = false;
    orderedChunks_.clear();
    flatStockOrder_.clear();
    stitchRanges_.clear();
    dirtyStockQuads_.clear();
    stockQuadCount_ = 0;
    liveSpriteRoots_.clear();
    liveSpriteRootsById_.clear();
    sectionOrderResidents_.clear();
    sectionOrderRetained_ = 0;
    sectionOrderParked_.clear();
    emitterTravel_.clear();
    orderFollowers_.clear();
    followersInSections_ = false;
    liveOnlyBatches_ = 0;
    stockQuadCapacity_ = 0;
    orderedChunkCapacity_ = 0;
    extraColorSlots_.clear();
    flatColorSlots_.clear();
    pulseGroupStorage_.clear();
    activeColorChannels_.clear();
    activePulseGroups_.clear();
    colorDependents_.clear();
    pulseColorSlots_.clear();
    pulseColorSlotsByGroup_.clear();
    previousPulseGroups_.clear();
    pendingColorSlots_.clear();
    colorSlotDepth_.clear();
    colorSlotState_.clear();
    slotOnScreenCount_.clear();
    pulseOrderBits_.clear();
    forceQueueColors_ = false;
    slotColors_.clear();
    hsvInputs_.clear();
    colorBuffer_.clear();
    colorBlending_.clear();
    denseColorRanges_.clear();
    denseColorUpdates_.clear();
    denseColorSlots_ = 0;
    denseColorProgram_ = 0;
    ComputeBackend::destroyBuffer(denseColorSsbo_);
    ComputeBackend::destroyBuffer(denseColorUpdateSsbo_);
    comboCpu_.clear();
    replayCenters_.clear();
    comboGpu_.clear();
    representativeCombos_.clear();
    positionAnchorRoutes_.clear();
    pollAlwaysAnchorCount_ = 0;
    positionAnchorByCombo_.clear();
    dirtyPositionAnchors_.clear();
    positionAnchorDirty_.clear();
    pollAllPositionAnchorsNext_ = true;
    absoluteAnchorRoutes_.clear();
    sampleActivationAbsAnchorCount_ = 0;
    pollAlwaysAbsAnchorCount_ = 0;
    absoluteAnchorByCombo_.clear();
    dirtyAbsoluteAnchors_.clear();
    absoluteAnchorDirty_.clear();
    poseAnchorRoutes_.clear();
    comboRepRoutes_.clear();
    groupOpacitySamples_.clear();
    groupOpacityVisit_ = 0;
    pendingComboBoundsFlags_.clear();
    areaCombos_.clear();
    dirtyCombos_.clear();
    comboDirty_.clear();
    comboPatches_.clear();
    groupToCombos_.clear();
    areaGroupToCombos_.clear();
    areaSideRoutes_.clear();
    moveArrayToCombos_.clear();
    ordinaryMotionRoutes_.clear();
    linkedMotionCombos_.clear();
    followYCombos_.clear();
    rotArrayToGroup_.clear();
    scaleArrayToGroup_.clear();
    flatMoveCombos_.clear();
    flatMoveRoutes_.clear();
    flatRotCombos_.clear();
    flatRotRoutes_.clear();
    flatScaleCombos_.clear();
    flatScaleRoutes_.clear();
    pulseColorMemo_.fill({});
    pulseColorVisit_ = 0;
    enterChannels_.clear();
    enterBuffer_.clear();
    enterEasingBuffers_.clear();
    enterEasingIndex_.clear();
    enterPreparedFrame_ = UINT32_MAX;
    initBlending_.clear();
    moveCallCount_ = 0;
    rotCallCount_ = 0;
    scaleCallCount_ = 0;

    for (auto& buffers : frameBuffers_) {
        ComputeBackend::destroyDraw(buffers);
        ComputeBackend::destroyBuffer(buffers.stitchRanges.handle);
        ComputeBackend::destroyBuffer(buffers.orderedChunks.handle);
        ComputeBackend::destroyBuffer(buffers.color.handle);
        ComputeBackend::destroyBuffer(buffers.blend.handle);
        ComputeBackend::destroyBuffer(buffers.area.handle);
        ComputeBackend::destroyBuffer(buffers.areaJournal.handle);
        ComputeBackend::destroyBuffer(buffers.enter.handle);
        buffers = {};
    }
    frameBufferIndex_ = kFrameRingSize - 1;
    frameBufferFrame_ = UINT32_MAX;
    drawRestoreVao_ = 0;
    ComputeBackend::destroyBuffer(quadIndices_);
    ComputeBackend::destroyBuffer(spriteSsbo_);
    ComputeBackend::destroyBuffer(promotedChunkSsbo_);
    ComputeBackend::destroyBuffer(groupSsbo_);
    ComputeBackend::destroyBuffer(comboPatchSsbo_);
    stitchProgram_ = comboPatchProgram_ = spritePatchProgram_ = 0;
    hasArea_ = false;
    hasAreaFadeState_ = false;
    areaFadeStateBase_ = 0;
    uAreaFadeStateLoc_ = -1;
    hasEnter_ = false;
    hasZeroLengthEnter_ = false;
    hasClassicEnter_ = false;
    hasScreenFlip_ = false;
    hasAudioScale_ = false;
    hasCustomGlow_ = false;
    computeShaderFlags_ = transformShaderFlags_ = positionShaderFlags_ = 0;
    enterRotationState_ = {};
    hasRandomEnter_ = false;
    randomEnterAngleSources_.clear();
    ComputeBackend::destroyBuffer(randomEnterRootsSsbo_);
    ComputeBackend::destroyBuffer(spriteTreeSsbo_);
    ComputeBackend::destroyBuffer(syncedFramesSsbo_);
    ComputeBackend::destroyBuffer(animationStateSsbo_);
    computeProgram_ = 0;
    standardBatchProgram_ = nullptr;
    standardBatchMvpLoc_ = -1;
    transformProgram_ = positionProgram_ = {};
    ComputeBackend::destroyBuffer(transformStepSsbo_);
    areaJournalModes_ = 0;
    retainedAreaRects_ = movingAreaOrigin_ = signedCustomBounds_ = jointAreaAxes_ = wideAreaHue_ = false;
    movingSelfPivot_ = overlappingRotations_ = scaledAnimation_ = false;
    tintPivotScale_ = tintDetailState_ = areaFadeChannel_ = false;
    ComputeBackend::destroyBuffer(replayChunkSsbo_);
    ComputeBackend::destroyBuffer(replayIndexSsbo_);
    ComputeBackend::destroyBuffer(scaleOffsetSsbo_);
}

void GpuStaticRenderer::beginReset(PlayLayer* layer) {
    if (!active_ || layer_ != layer) return;
    GpuStageTimer begin(stageProfile(), GpuStage::resetBegin);
    restoreNativeAtlases();

    if (!heldFramePatches_.empty()) flushCheckpointTransforms();
    resetPending_ = true;
    audioPulse_.reset();
    rotationStep_.reset();
    syncedClock_.reset();
    visSnapshot_ = {};
    visAnchorsCaptured_ = false;
    clearExtrapOffsets();
    clearFeatherExtrapHistory();
    visibilityPending_ = false;
    lastComputedFrame_ = 0xFFFFFFFFu;
    replayCache_.valid = false;
    chunkSectionsValid_ = false;
    initializeGroupBuffer_ = true;
    clearAreaResets();
    for (const auto type : kAreaOrder) beginArea(layer_, type);
    lastAreaFadeCounter_ = 0;
    for (size_t i = 0; i < comboCpu_.size(); ++i) {
        auto& c = comboCpu_[i];
        if (trackCpuTransforms_) {
            c.m00 = 1.0; c.m01 = 0.0;
            c.m10 = 0.0; c.m11 = 1.0;
            c.tx = 0.0; c.ty = 0.0;
            c.rotDeg = 0.0;
            c.hasRotated = false;
        }
        replayCenters_[i] = {c.repStartX, c.repStartY};
    }
    for (auto& route : absoluteAnchorRoutes_) {
        const auto& center = replayCenters_[route.comboIndex];
        route.x = center.x;
        route.y = center.y;
    }
    for (auto& route : poseAnchorRoutes_) route.pose.fill(std::numeric_limits<float>::quiet_NaN());
    pollAllPositionAnchorsNext_ = true;
    for (const auto idx : dirtyPositionAnchors_) positionAnchorDirty_[idx] = 0;
    dirtyPositionAnchors_.clear();
    for (const auto idx : dirtyAbsoluteAnchors_) absoluteAnchorDirty_[idx] = 0;
    dirtyAbsoluteAnchors_.clear();
    moveCallCount_ = 0;
    rotCallCount_ = 0;
    scaleCallCount_ = 0;
    if (replayTransforms_) clearTransformJournal();
}

void GpuStaticRenderer::syncVisibilityWarp() {
    visibilityWarp_ = layer_->m_gameState.m_timeWarp;
    visibilityWarpChanged_ = false;
}

void GpuStaticRenderer::finishReset() {
    if (!std::exchange(resetPending_, false)) return;
    replayCache_.valid = false;
    GpuStageTimer finish(stageProfile(), GpuStage::resetFinish);
    syncVisibilityWarp();
    enterPreparedFrame_ = UINT32_MAX;
    refreshVariance();

    dispatchReset(ReplayAction::Restart, {});
    if (replayTransforms_) restoreSectionSnapshot(initialSections_);
    parkSectionOrderObjects();
}

#ifdef GEODE_IS_WINDOWS
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"

static_assert(offsetof(GameObject, m_enabledGroupsCounter) == 0x4c0);
static_assert(offsetof(GameObject, m_isGroupDisabled) == 0x28e);
#pragma clang diagnostic pop
#endif

void GpuStaticRenderer::parkSectionOrderObjects() {

    constexpr int kParkedToggleBias = -(1 << 28);
    for (auto* object : sectionOrderParked_) {
        auto& counter = object->m_enabledGroupsCounter;
        if (counter > kParkedToggleBias / 2) counter += kParkedToggleBias;
        object->m_isGroupDisabled = true;
        if (object->m_isActivated) object->deactivateObject(true);
    }
    if (!orderFollowers_.empty()) updateFollowerSections(true);
}

void GpuStaticRenderer::updateFollowerSections(bool reset) {
    const double x = layer_->m_player1 ? layer_->m_player1->getPositionX() : 0.;
    const bool travelling = std::ranges::any_of(emitterTravel_, [x](const auto& range) {
        return x >= range.first && x < range.second;
    });
    if (!reset && travelling == followersInSections_) return;
    followersInSections_ = travelling;
    for (auto* object : orderFollowers_) {
        if (travelling) {
            if (object->m_outerSectionIndex < 0) layer_->addToSection(object);
        } else if (object->m_outerSectionIndex >= 0) {

            detachPromotedDecoration(layer_, object);
        }
    }
}

void GpuStaticRenderer::refreshVariance() {
    areaTables_.clear();
    areaVarianceLimit_.reset();

    for (const auto& [spriteIndex, object] : varianceSprites_) {
        const auto varianceIndex = static_cast<uint32_t>(
            std::clamp<int>(object->m_varianceIndex, 0, kEffectVarianceCount - kLastEffectVarianceOffset - 1));
        auto& packed = cpuSprites_[spriteIndex].baseColorAndVariance;
        const auto next = (packed & ~kSpriteVarianceMask) | (varianceIndex << kSpriteColorBits);
        if (packed == next) continue;
        packed = next;
        constexpr uint32_t stride = sizeof(GpuSprite) / sizeof(uint32_t);
        constexpr uint32_t field = offsetof(GpuSprite, baseColorAndVariance) / sizeof(uint32_t);
        variancePatches_.push_back({spriteIndex * stride + field, next});
    }
}

std::vector<GpuSprite> GpuStaticRenderer::readSprites() const {
    std::vector<GpuSprite> sprites(totalSprites_);
    const auto previous = ComputeBackend::uploadBinding();
    ComputeBackend::barrier(BarrierKind::Transfer);
    ComputeBackend::bindUpload(spriteSsbo_);
    ComputeBackend::read(sprites.size() * sizeof(GpuSprite), sprites.data());
    ComputeBackend::bindUpload(previous);
    return sprites;
}

GpuStaticRenderer::RendererCheckpoint::~RendererCheckpoint() {
    ComputeBackend::destroyBuffer(snapshot);
    ComputeBackend::destroyFence(readbackFence);

    ComputeBackend::destroyBuffer(readback);
}

void GpuStaticRenderer::savePracticeCheckpoint(PlayLayer* layer, CheckpointObject* checkpoint, bool fromCreate) {
    if (!active_ || layer_ != layer || !checkpoint) return;
    finishReset();
    prunePracticeCheckpoints(layer);
    if (!fromCreate && (!layer->m_checkpointArray || !layer->m_checkpointArray->containsObject(checkpoint))) return;

    GpuStageTimer timer(stageProfile(), GpuStage::checkpointSave);
    auto& saved = practiceCheckpoints_[checkpoint];
    saved.lastUse = ++practiceCheckpointUses_;
    saved.serializedPopulated = false;
    saved.spilledDelta.clear();
    saved.spilledDelta.shrink_to_fit();
    if (saved.readback) {

        ComputeBackend::destroyFence(saved.readbackFence);
        ComputeBackend::destroyBuffer(saved.readback);
        saved.readbackWords = nullptr;
        --pendingPracticeSpills_;
    }
    if (replayTransforms_) {
        lastSaveCkptFrame_ = CCDirector::get()->getTotalFrames();
        lastSaveCkptRanVisOnly_ = static_cast<bool>(rotationStep_ || syncedClock_ || hasArrivalSort_);
        if (lastSaveCkptRanVisOnly_) ensureFrameComputed(true);
        flushCheckpointTransforms();
        const auto words = checkpointWords_ + clockCount_;
        if (words && !saved.snapshot) {

            saved.snapshot = ComputeBackend::createBuffer();
            ComputeBackend::storeCopy(saved.snapshot, words * sizeof(uint32_t), nullptr);
        }
        if (words) dispatchReset(ReplayAction::Save, saved.snapshot);
        saveSectionSnapshot(saved.sections);
        saved.syncedVisit = syncedVisit_;
        spillPracticeCheckpoints();
    }
    GpuStageTimer copy(stageProfile(), GpuStage::comboCopy);

    saved.centers = replayCenters_;

    saved.pendingDeferredMoves.clear();
    if (auto* em = layer->m_effectManager) {

        for (const auto& cmd : em->m_unkVector560) {
            if (cmd.m_deltaX_3 == 0.0 && cmd.m_deltaY_3 == 0.0) continue;
            const int gid = cmd.m_targetGroupID;
            if (gid < 0 || static_cast<size_t>(gid) >= layer->m_optimizedGroups.size()) continue;
            if (auto* arr = layer->m_optimizedGroups[gid]; arr && flatMoveRoutes_.find(arr)) {
                saved.pendingDeferredMoves.push_back({arr,
                        finiteMovement(cmd.m_deltaX_3),
                        finiteMovement(cmd.m_deltaY_3)});
            }
        }
    }
    if (areaPositionCount_) {
        saved.displaced.clear();
        for (auto combo : previousAreaVisits_)
            if (comboCpu_[combo].journalsPosition) saved.displaced.push_back(combo);

        for (const auto combo : areaCombos_) {
            const auto& c = comboCpu_[combo];
            if (c.journalsPosition && !c.savesCenter)
                saved.centers[combo] = {c.repStartX, c.repStartY};
        }
    }
    if (trackCpuTransforms_) {
        saved.transforms.clear();
        saved.transforms.reserve(comboCpu_.size());
        for (const auto& c : comboCpu_)
            saved.transforms.push_back({c.m00, c.m01, c.m10, c.m11, c.tx, c.ty, c.rotDeg, c.hasRotated});
    }
}

void GpuStaticRenderer::onCheckpointStored(PlayLayer* layer, CheckpointObject* checkpoint) {
    if (!active_ || layer_ != layer || !checkpoint) return;
    prunePracticeCheckpoints(layer);

    if (practiceCheckpoints_.contains(checkpoint)) return;
    savePracticeCheckpoint(layer, checkpoint, false);
}

void GpuStaticRenderer::restorePracticeCheckpoint(PlayLayer* layer, CheckpointObject* checkpoint) {
    if (!active_ || layer_ != layer || !checkpoint) return;

    if (!keepNativeDecorations_ && !detachedSectionObjects_.empty()) {
        for (const auto& ref : checkpoint->m_vectorSavedObjectStateRef) {
            if (ref.m_gameObject && ref.m_gameObject->m_outerSectionIndex >= 0 &&
                detachedSectionObjects_.contains(ref.m_gameObject)) {
                detachPromotedDecoration(layer, ref.m_gameObject);
            }
        }
    }
    const auto saved = practiceCheckpoints_.find(checkpoint);
    if (saved == practiceCheckpoints_.end()) {
        restoreExternalCheckpoint(layer, checkpoint);
        return;
    }
    resetPending_ = false;
    replayCache_.valid = false;
    GpuStageTimer timer(stageProfile(), GpuStage::checkpointRestore);
    auto& state = saved->second;
    state.lastUse = ++practiceCheckpointUses_;
    completePracticeSpills();
    const bool inFlight = static_cast<bool>(state.readback);
    if (replayTransforms_ && promotePracticeCheckpoint(state)) {
        const auto words = static_cast<size_t>(checkpointWords_) + clockCount_;
        log::info("GPU practice checkpoint uploaded from RAM: {} bytes ({} delta bytes in RAM){}",
                  words * sizeof(uint32_t), state.spilledDelta.size() * sizeof(uint32_t),
                  inFlight ? " (copied from the pending spill)" : "");
        spillPracticeCheckpoints();
    }
    rotationStep_.reset();
    syncedClock_.reset();
    visSnapshot_ = {};
    visAnchorsCaptured_ = false;
    clearExtrapOffsets();
    clearFeatherExtrapHistory();
    visibilityPending_ = false;

    {
        GpuStageTimer copy(stageProfile(), GpuStage::comboCopy);
        replayCenters_ = state.centers;
        for (size_t i = 0; i < state.transforms.size(); ++i) {
            const auto& t = state.transforms[i];
            auto& c = comboCpu_[i];
            c.m00 = t.m00;
            c.m01 = t.m01;
            c.m10 = t.m10;
            c.m11 = t.m11;
            c.tx = t.tx;
            c.ty = t.ty;
            c.rotDeg = t.rotDeg;
            c.hasRotated = t.hasRotated;
        }
        for (auto& route : absoluteAnchorRoutes_) route.x = route.y = std::numeric_limits<double>::quiet_NaN();
        for (auto& route : poseAnchorRoutes_) route.pose.fill(std::numeric_limits<float>::quiet_NaN());
        pollAllPositionAnchorsNext_ = true;
        for (const auto idx : dirtyPositionAnchors_) positionAnchorDirty_[idx] = 0;
        dirtyPositionAnchors_.clear();
        for (const auto idx : dirtyAbsoluteAnchors_) absoluteAnchorDirty_[idx] = 0;
        dirtyAbsoluteAnchors_.clear();
    }
    clearAreaResets();
    if (replayTransforms_) {
        clearTransformJournal();
        refreshVariance();
        dispatchReset(ReplayAction::Restore, state.snapshot);
        restoreSectionSnapshot(state.sections);

        if (!state.displaced.empty()) {
            for (auto combo : state.displaced) {
                TransformStep finish{};
                finish.operation = TransformOperation::FinishAreaGeometry;

                if (!comboCpu_[combo].savesCenter) finish.affine[1] = 1.0f;
                queueTransformStep(combo, finish);
            }
        }

        for (const auto& pending : state.pendingDeferredMoves) {
            const auto* route = flatMoveRoutes_.find(pending.objects);
            if (!route) continue;
            TransformStep step{};
            step.move[0] = pending.dx;
            step.move[1] = pending.dy;
            auto applyPending = [&](uint32_t start, uint32_t count) {
                const auto* refs = flatMoveCombos_.data() + start;
                for (uint32_t i = 0; i < count; ++i) {
                    const auto ref = refs[i];
                    if (ref.flags & kPackedSkipAnchor) continue;
                    auto& center = replayCenters_[ref.comboIdx];
                    const bool moveX = !(ref.flags & kPackedFixedX);
                    for (uint16_t r = 0; r < ref.repeats; ++r) {
                        queueTransformStep(ref.comboIdx, step);
                        if (moveX) center.x += pending.dx;
                        center.y += pending.dy;
                    }
                    pendingComboBoundsFlags_[ref.comboIdx] |= kJournalMovesBounds;
                    if (trackCpuTransforms_) {
                        auto& combo = comboCpu_[ref.comboIdx];
                        combo.tx += pending.dx * ref.repeats;
                        combo.ty += pending.dy * ref.repeats;
                    }
                }
            };
            if (route->lnkCount) applyPending(route->lnkStart, route->lnkCount);
            if (route->ordCount) applyPending(route->ordStart, route->ordCount);
        }
    }
    enterPreparedFrame_ = UINT32_MAX;
    syncVisibilityWarp();
    lastComputedFrame_ = 0xFFFFFFFFu;
    replayCache_.valid = false;
    chunkSectionsValid_ = false;
    initializeGroupBuffer_ = true;
    parkSectionOrderObjects();
}

void GpuStaticRenderer::encodeSpilledCheckpoint(RendererCheckpoint& checkpoint, const uint32_t* words, size_t count) {
    auto& out = checkpoint.spilledDelta;
    out.clear();
    if (!count || !words) return;
    if (baselineCheckpoint_.size() != count) {
        baselineCheckpoint_.assign(words, words + count);
        size_t rem = count;
        while (rem > 0) {
            const uint32_t chunk = static_cast<uint32_t>(std::min<size_t>(rem, 0x7FFFFFFFu));
            out.push_back(chunk);
            rem -= chunk;
        }
        out.shrink_to_fit();
        return;
    }
    const uint32_t* base = baselineCheckpoint_.data();
    size_t i = 0;
    while (i < count) {
        if (words[i] == base[i]) {
            const size_t start = i;
            while (i < count && words[i] == base[i]) ++i;
            size_t run = i - start;
            while (run > 0) {
                const uint32_t chunk = static_cast<uint32_t>(std::min<size_t>(run, 0x7FFFFFFFu));
                out.push_back(chunk);
                run -= chunk;
            }
        } else {
            const size_t start = i;
            while (i < count && words[i] != base[i]) ++i;
            size_t run = i - start;
            size_t pos = start;
            while (run > 0) {
                const uint32_t chunk = static_cast<uint32_t>(std::min<size_t>(run, 0x7FFFFFFFu));
                out.push_back(0x80000000u | chunk);
                out.insert(out.end(), words + pos, words + pos + chunk);
                pos += chunk;
                run -= chunk;
            }
        }
    }
    out.shrink_to_fit();
}

void GpuStaticRenderer::spillPracticeCheckpoints() {
    size_t hot = 0;
    for (const auto& [checkpoint, state] : practiceCheckpoints_) hot += static_cast<bool>(state.snapshot);
    if (hot <= kHotPracticeCheckpoints) return;
    std::vector<RendererCheckpoint*> resident;
    resident.reserve(hot);
    for (auto& [checkpoint, state] : practiceCheckpoints_) {
        if (state.snapshot) resident.push_back(&state);
    }
    std::ranges::sort(resident, std::ranges::greater{}, &RendererCheckpoint::lastUse);
    const auto words = static_cast<size_t>(checkpointWords_) + clockCount_;
    const auto bytes = words * sizeof(uint32_t);

    ComputeBackend::barrier(BarrierKind::Transfer);

    const bool async = ComputeBackend::capabilities().supportsPersistentMap;
    for (auto* state : std::span(resident).subspan(kHotPracticeCheckpoints)) {
        if (state->spilledDelta.empty() && !state->readback && async) {
            state->readback = ComputeBackend::createBuffer();
            ComputeBackend::storeCopy(state->readback, bytes, nullptr, BufferUsage::PersistentClientRead);
            state->readbackWords = static_cast<const uint32_t*>(ComputeBackend::mapPersistent(state->readback, bytes));
            if (state->readbackWords) {
                ComputeBackend::copy(state->snapshot, state->readback, bytes);
                state->readbackFence = ComputeBackend::fence();
                ++pendingPracticeSpills_;
            } else {
                ComputeBackend::destroyBuffer(state->readback);
            }
        }
        if (state->spilledDelta.empty() && !state->readback) {
            std::vector<uint32_t> scratch(words);
            ComputeBackend::readCopy(state->snapshot, bytes, scratch.data());
            encodeSpilledCheckpoint(*state, scratch.data(), words);
        }

        ComputeBackend::destroyBuffer(state->snapshot);
    }
}

void GpuStaticRenderer::completePracticeSpills() {
    if (!pendingPracticeSpills_) return;
    const auto words = static_cast<size_t>(checkpointWords_) + clockCount_;
    for (auto& [checkpoint, state] : practiceCheckpoints_) {
        if (!state.readback) continue;
        if (state.readbackFence) {
            const auto status = ComputeBackend::wait(state.readbackFence);
            if (status == FenceStatus::Pending) continue;
            ComputeBackend::destroyFence(state.readbackFence);
            if (status != FenceStatus::Failed) {
                encodeSpilledCheckpoint(state, state.readbackWords, words);
                log::debug("GPU practice checkpoint spilled to RAM: {} -> {} delta bytes",
                           words * sizeof(uint32_t), state.spilledDelta.size() * sizeof(uint32_t));
            }
        }
        ComputeBackend::destroyBuffer(state.readback);
        state.readbackWords = nullptr;
        --pendingPracticeSpills_;
    }
}

bool GpuStaticRenderer::promotePracticeCheckpoint(RendererCheckpoint& checkpoint) {
    const auto words = static_cast<size_t>(checkpointWords_) + clockCount_;
    if (checkpoint.snapshot || !words) return false;
    if (checkpoint.readback) {

        const auto bytes = words * sizeof(uint32_t);
        checkpoint.snapshot = ComputeBackend::createBuffer();
        ComputeBackend::storeCopy(checkpoint.snapshot, bytes, nullptr);
        ComputeBackend::copy(checkpoint.readback, checkpoint.snapshot, bytes);
        return true;
    }
    if (checkpoint.spilledDelta.empty() || baselineCheckpoint_.size() != words) return false;
    std::vector<uint32_t> decoded(baselineCheckpoint_.begin(), baselineCheckpoint_.end());
    uint32_t* dst = decoded.data();
    size_t cursor = 0;
    for (size_t k = 0; k < checkpoint.spilledDelta.size();) {
        const uint32_t token = checkpoint.spilledDelta[k++];
        const uint32_t len = token & 0x7FFFFFFFu;
        if ((token & 0x80000000u) == 0u) {
            cursor += len;
        } else {
            if (cursor + len > words || k + len > checkpoint.spilledDelta.size()) return false;
            std::memcpy(dst + cursor, checkpoint.spilledDelta.data() + k, len * sizeof(uint32_t));
            cursor += len;
            k += len;
        }
    }
    if (cursor != words) return false;
    checkpoint.snapshot = ComputeBackend::createBuffer();
    ComputeBackend::storeCopy(checkpoint.snapshot, words * sizeof(uint32_t), decoded.data());
    return true;
}

bool GpuStaticRenderer::readCheckpointWords(RendererCheckpoint& checkpoint, std::vector<uint32_t>& out) {
    const auto words = static_cast<size_t>(checkpointWords_) + clockCount_;
    out.clear();
    if (!words) return true;
    if (checkpoint.snapshot) {
        out.resize(words);
        ComputeBackend::barrier(BarrierKind::Transfer);
        ComputeBackend::readCopy(checkpoint.snapshot, words * sizeof(uint32_t), out.data());
        return true;
    }
    if (checkpoint.readback && checkpoint.readbackWords) {
        if (checkpoint.readbackFence) {
            const auto status = ComputeBackend::wait(checkpoint.readbackFence, 1'000'000'000ULL);
            ComputeBackend::destroyFence(checkpoint.readbackFence);
            if (status == FenceStatus::Failed || status == FenceStatus::Pending) return false;
        }
        out.assign(checkpoint.readbackWords, checkpoint.readbackWords + words);
        encodeSpilledCheckpoint(checkpoint, checkpoint.readbackWords, words);
        ComputeBackend::destroyBuffer(checkpoint.readback);
        checkpoint.readbackWords = nullptr;
        --pendingPracticeSpills_;
        return true;
    }
    if (checkpoint.spilledDelta.empty() || baselineCheckpoint_.size() != words) return false;
    out.assign(baselineCheckpoint_.begin(), baselineCheckpoint_.end());
    uint32_t* dst = out.data();
    size_t cursor = 0;
    for (size_t k = 0; k < checkpoint.spilledDelta.size();) {
        const uint32_t token = checkpoint.spilledDelta[k++];
        const uint32_t len = token & 0x7FFFFFFFu;
        if ((token & 0x80000000u) == 0u) {
            cursor += len;
        } else {
            if (cursor + len > words || k + len > checkpoint.spilledDelta.size()) return false;
            std::memcpy(dst + cursor, checkpoint.spilledDelta.data() + k, len * sizeof(uint32_t));
            cursor += len;
            k += len;
        }
    }
    return cursor == words;
}

void GpuStaticRenderer::populateSerializedCheckpoint(PlayLayer* layer, CheckpointObject* checkpoint) {
    if (!active_ || layer_ != layer || !checkpoint || keepNativeDecorations_ || !replayTransforms_ ||
        detachedGroupObjects_.empty() || layer->m_dynamicSaveObjects.empty() || !resetSeedSsbo_) return;
    const auto found = practiceCheckpoints_.find(checkpoint);
    if (found == practiceCheckpoints_.end() || found->second.serializedPopulated) return;
    auto& state = found->second;
    std::vector<uint32_t> savedWords;
    if (!readCheckpointWords(state, savedWords)) return;

    std::vector<ResetSeed> seeds(totalSprites_);
    const auto prevSsbo = ComputeBackend::uploadBinding();
    ComputeBackend::bindUpload(resetSeedSsbo_);
    ComputeBackend::read(seeds.size() * sizeof(ResetSeed), seeds.data());
    ComputeBackend::bindUpload(prevSsbo);

    // Reconstruct the Area Move position tail index for sprites in journalsPosition combos.
    std::vector<uint32_t> areaPosSlot;
    if (areaPositionCount_) {
        areaPosSlot.assign(totalSprites_, UINT32_MAX);
        std::vector<std::vector<uint32_t>> byCombo(comboCpu_.size());
        for (uint32_t i = 0; i < totalSprites_; ++i) {
            const auto& sp = cpuSprites_[i];
            if (sp.comboIndex && (sp.flags & 16u) != 0u && comboCpu_[sp.comboIndex].journalsPosition) {
                byCombo[sp.comboIndex].push_back(i);
            }
        }
        uint32_t slot = 0;
        for (size_t c = 0; c < byCombo.size(); ++c) {
            if (!comboCpu_[c].journalsPosition) continue;
            for (const uint32_t idx : byCombo[c]) areaPosSlot[idx] = slot++;
        }
    }

    // Map each detached dynamic-save object to its first GPU sprite index.
    std::unordered_map<const GameObject*, uint32_t> objectSprite;
    objectSprite.reserve(detachedGroupObjects_.size());
    for (uint32_t i = 0; i < totalSprites_; ++i) {
        const auto* obj = spriteObjects_[i];
        if (obj && detachedGroupObjects_.contains(obj)) objectSprite.try_emplace(obj, i);
    }

    // Index existing entries so late-detached objects get updated in place rather than duplicated.
    auto& refs = checkpoint->m_vectorSavedObjectStateRef;
    std::unordered_map<const GameObject*, size_t> existingIndex;
    existingIndex.reserve(refs.size());
    for (size_t i = 0; i < refs.size(); ++i) existingIndex.emplace(refs[i].m_gameObject, i);

    const auto unpackDouble = [&](size_t idx) {
        const uint64_t bits = static_cast<uint64_t>(savedWords[idx]) | (static_cast<uint64_t>(savedWords[idx + 1]) << 32u);
        return std::bit_cast<double>(bits);
    };
    const auto unpackFloat = [&](size_t idx) {
        return std::bit_cast<float>(savedWords[idx]);
    };

    size_t added = 0, updated = 0;
    for (auto* obj : layer->m_dynamicSaveObjects) {
        if (!obj || !detachedGroupObjects_.contains(obj)) continue;
        const auto sit = objectSprite.find(obj);
        if (sit == objectSprite.end()) continue;
        const uint32_t si = sit->second;
        const auto& seed = seeds[si];
        const uint32_t p = seed.route & ResetSeed::slotOffsetMask;
        if (p == ResetSeed::noSlot) continue;

        const auto& s = cpuSprites_[si];
        const bool anchored = (seed.route & ResetSeed::absolutePose) != 0u;
        const bool hasCenter = (seed.route & ResetSeed::slotCenter) != 0u;
        const bool hasAngles = (seed.route & ResetSeed::slotAngles) != 0u;
        const bool hasScale = (seed.route & ResetSeed::slotScale) != 0u;
        const bool rotating = s.radius == -9.0f || s.radius == -13.0f;
        const bool synced = s.radius == -10.0f;
        const bool retainsOrigin = s.radius <= kRetainedAreaRect && s.radius > kPendingOffsetBounds;

        double posX = seed.center[0];
        double posY = seed.center[1];
        float rotOffX = (!rotating && !synced && !retainsOrigin) ? seed.rotationOffset[0] : 0.0f;
        float rotOffY = (!rotating && !synced && !retainsOrigin) ? seed.rotationOffset[1] : 0.0f;
        float scaleOffX = 0.0f;
        float scaleOffY = 0.0f;

        size_t cur = p + 2u;
        if (hasCenter) {
            posX = unpackDouble(cur);
            posY = unpackDouble(cur + 2u);
            if (!areaPosSlot.empty() && areaPosSlot[si] != UINT32_MAX) {
                const size_t areaDst = checkpointWords_ - 2u * (areaPositionCount_ - areaPosSlot[si]);
                posX -= static_cast<double>(unpackFloat(areaDst));
                posY -= static_cast<double>(unpackFloat(areaDst + 1u));
            }
            cur += 4u;
        }
        if (hasAngles) {
            if (!rotating && !synced && !retainsOrigin) {
                rotOffX = unpackFloat(cur + 2u);
                rotOffY = unpackFloat(cur + 3u);
            }
            cur += 4u;
        }
        if (hasScale) {
            const float savedScaleX = unpackFloat(cur);
            const float savedScaleY = unpackFloat(cur + 1u);
            const float savedShiftX = unpackFloat(cur + 2u);
            const float savedShiftY = unpackFloat(cur + 3u);
            const uint32_t journal = s.blendAndOpacity & kSpriteJournalAreaRotate;
            if (!anchored && ((s.flags & 1024u) != 0u || journal == kSpriteJournalAreaScale)) {
                scaleOffX = savedShiftX;
                scaleOffY = savedShiftY;
            } else if (anchored) {
                scaleOffX = savedScaleX - seed.scale[0];
                scaleOffY = savedScaleY - seed.scale[1];
            }
            cur += 4u;
        }

        const bool dirty = posX != static_cast<double>(obj->m_startPosition.x) ||
                           posY != static_cast<double>(obj->m_startPosition.y) ||
                           rotOffX != 0.0f || rotOffY != 0.0f ||
                           scaleOffX != 0.0f || scaleOffY != 0.0f;
        if (!dirty) continue;

        SavedObjectStateRef ref{};
        ref.m_gameObject = obj;
        ref.m_positionX = posX;
        ref.m_positionY = posY;
        ref.m_rotationXOffset = rotOffX;
        ref.m_rotationYOffset = rotOffY;
        ref.m_addToCustomScaleX = scaleOffX;
        ref.m_addToCustomScaleY = scaleOffY;
        ref.m_stepStartX = static_cast<float>(posX);
        ref.m_stepStartY = static_cast<float>(posY);
        if (const auto eit = existingIndex.find(obj); eit != existingIndex.end()) {
            refs[eit->second] = ref;
            ++updated;
        } else {
            existingIndex.emplace(obj, refs.size());
            refs.push_back(ref);
            ++added;
        }
    }
    state.serializedPopulated = true;
    if (added || updated) {
        log::info("GPU serialized checkpoint populated: added={}, updated={} detached dynamic objects", added, updated);
    }
}

void GpuStaticRenderer::restoreExternalCheckpoint(PlayLayer* layer, CheckpointObject* checkpoint) {
    resetPending_ = false;
    replayCache_.valid = false;
    GpuStageTimer timer(stageProfile(), GpuStage::checkpointRestore);

    // Query cumulative pure-Move offsets exactly as PlayLayer::processLoadedMoveActions does.
    std::unordered_map<int, std::pair<double, double>> moveOffsets;
    if (layer->m_effectManager) layer->m_effectManager->getLoadedMoveOffset(moveOffsets);

    std::vector<std::array<double, 2>> comboMoves(comboCpu_.size(), {0.0, 0.0});
    for (size_t c = 1; c < comboCpu_.size(); ++c) {
        const auto& combo = comboCpu_[c];
        for (const int16_t gid : combo.groups) {
            if (const auto it = moveOffsets.find(gid); it != moveOffsets.end()) {
                const auto repeats = groupVisitCount(combo, gid);
                comboMoves[c][0] += it->second.first * repeats;
                comboMoves[c][1] += it->second.second * repeats;
            }
        }
    }

    std::unordered_map<const GameObject*, const SavedObjectStateRef*> savedRefs;
    savedRefs.reserve(checkpoint->m_vectorSavedObjectStateRef.size());
    for (const auto& ref : checkpoint->m_vectorSavedObjectStateRef) {
        if (ref.m_gameObject) savedRefs.emplace(ref.m_gameObject, &ref);
    }

    auto& state = practiceCheckpoints_[checkpoint];
    state.lastUse = ++practiceCheckpointUses_;
    state.serializedPopulated = true; // External checkpoints already contain full Stock state.
    state.spilledDelta.clear();
    state.displaced.clear();
    state.pendingDeferredMoves.clear();
    state.syncedVisit = syncedVisit_;

    rotationStep_.reset();
    syncedClock_.reset();
    visSnapshot_ = {};
    visAnchorsCaptured_ = false;
    clearExtrapOffsets();
    clearFeatherExtrapHistory();
    visibilityPending_ = false;
    clearAreaResets();

    // Update CPU combo anchors from Stock's already-restored native representatives.
    {
        GpuStageTimer copy(stageProfile(), GpuStage::comboCopy);
        for (size_t c = 1; c < comboCpu_.size(); ++c) {
            auto& combo = comboCpu_[c];
            if (combo.rep) {
                const bool areaMoved = combo.linkedArea || (combo.areaModes & areaModeBit(GJAreaActionType::Move)) != 0u;
                replayCenters_[c] = {
                    combo.rep->m_positionX - (areaMoved ? combo.rep->m_positionXOffset : 0.0f),
                    combo.rep->m_positionY - (areaMoved ? combo.rep->m_positionYOffset : 0.0f),
                };
                if (trackCpuTransforms_) {
                    combo.m00 = 1.0; combo.m01 = 0.0;
                    combo.m10 = 0.0; combo.m11 = 1.0;
                    combo.tx = replayCenters_[c].x - combo.repStartX;
                    combo.ty = replayCenters_[c].y - combo.repStartY;
                    combo.rotDeg = 0.0;
                    combo.hasRotated = false;
                }
            } else if (trackCpuTransforms_) {
                combo.m00 = 1.0; combo.m01 = 0.0;
                combo.m10 = 0.0; combo.m11 = 1.0;
                combo.tx = comboMoves[c][0];
                combo.ty = comboMoves[c][1];
                combo.rotDeg = 0.0;
                combo.hasRotated = false;
            }
        }
        for (auto& route : absoluteAnchorRoutes_) route.x = route.y = std::numeric_limits<double>::quiet_NaN();
        for (auto& route : poseAnchorRoutes_) route.pose.fill(std::numeric_limits<float>::quiet_NaN());
        pollAllPositionAnchorsNext_ = true;
        for (const auto idx : dirtyPositionAnchors_) positionAnchorDirty_[idx] = 0;
        dirtyPositionAnchors_.clear();
        for (const auto idx : dirtyAbsoluteAnchors_) absoluteAnchorDirty_[idx] = 0;
        dirtyAbsoluteAnchors_.clear();
        state.centers = replayCenters_;
        if (trackCpuTransforms_) {
            state.transforms.clear();
            state.transforms.reserve(comboCpu_.size());
            for (const auto& c : comboCpu_)
                state.transforms.push_back({c.m00, c.m01, c.m10, c.m11, c.tx, c.ty, c.rotDeg, c.hasRotated});
        }
    }

    if (replayTransforms_ && resetSeedSsbo_) {
        clearTransformJournal();
        refreshVariance();

        std::vector<ResetSeed> seeds(totalSprites_);
        const auto prevSsbo = ComputeBackend::uploadBinding();
        ComputeBackend::bindUpload(resetSeedSsbo_);
        ComputeBackend::read(seeds.size() * sizeof(ResetSeed), seeds.data());

        const auto totalWords = static_cast<size_t>(checkpointWords_) + clockCount_;
        std::vector<uint32_t> snapshot(totalWords, 0u);
        if (clockCount_ && resetClockSsbo_) {
            std::vector<std::array<uint32_t, 2>> clocks(clockCount_);
            ComputeBackend::bindUpload(resetClockSsbo_);
            ComputeBackend::read(clocks.size() * sizeof(clocks[0]), clocks.data());
            for (uint32_t k = 0; k < clockCount_; ++k) {
                if ((clocks[k][0] & 0x80000000u) == 0u) snapshot[checkpointWords_ + k] = clocks[k][1];
            }
        }
        ComputeBackend::bindUpload(prevSsbo);

        const auto packDouble = [&](size_t idx, double value) {
            const uint64_t bits = std::bit_cast<uint64_t>(value);
            snapshot[idx] = static_cast<uint32_t>(bits & 0xffffffffu);
            snapshot[idx + 1] = static_cast<uint32_t>(bits >> 32u);
        };
        const auto packFloat = [&](size_t idx, float value) {
            snapshot[idx] = std::bit_cast<uint32_t>(value);
        };

        std::vector<std::array<double, 2>> restoredCenters(totalSprites_);
        std::vector<uint8_t> scaledSprites(totalSprites_, 0u);
        size_t appliedSaved = 0, appliedMove = 0;

        for (uint32_t i = 0; i < totalSprites_; ++i) {
            const auto& seed = seeds[i];
            double cx = seed.center[0];
            double cy = seed.center[1];
            const uint32_t p = seed.route & ResetSeed::slotOffsetMask;
            if (p == ResetSeed::noSlot) {
                restoredCenters[i] = {cx, cy};
                continue;
            }
            const auto& s = cpuSprites_[i];
            const auto* obj = spriteObjects_[i];
            const bool anchored = (seed.route & ResetSeed::absolutePose) != 0u;
            const bool hasCenter = (seed.route & ResetSeed::slotCenter) != 0u;
            const bool hasAngles = (seed.route & ResetSeed::slotAngles) != 0u;
            const bool hasScale = (seed.route & ResetSeed::slotScale) != 0u;
            const bool hasExtra = (seed.route & ResetSeed::slotExtra) != 0u;
            const bool separateY = (s.flags & 8192u) != 0u;
            const bool rotating = s.radius == -9.0f || s.radius == -13.0f;
            const bool synced = s.radius == -10.0f;
            const bool retainsOrigin = s.radius <= kRetainedAreaRect && s.radius > kPendingOffsetBounds;

            float angleX = seed.angles[0];
            float angleY = seed.angles[1];
            float rotOffX = seed.rotationOffset[0];
            float rotOffY = seed.rotationOffset[1];
            float scaleX = seed.scale[0];
            float scaleY = seed.scale[1];
            float shiftX = 0.0f;
            float shiftY = 0.0f;

            if (const auto rit = obj ? savedRefs.find(obj) : savedRefs.end(); rit != savedRefs.end()) {
                const auto& ref = *rit->second;
                cx = ref.m_positionX;
                cy = ref.m_positionY;
                if (!rotating && !synced && !retainsOrigin) {
                    rotOffX = ref.m_rotationXOffset;
                    rotOffY = ref.m_rotationYOffset;
                    if (!anchored && (rotOffX != seed.rotationOffset[0] || rotOffY != seed.rotationOffset[1])) {
                        angleX = seed.baseAngles[0] + rotOffX;
                        if (separateY) angleY = seed.baseAngles[1] + rotOffY;
                    }
                }
                shiftX = ref.m_addToCustomScaleX;
                shiftY = ref.m_addToCustomScaleY;
                if (shiftX != 0.0f || shiftY != 0.0f) {
                    scaleX = seed.scale[0] + shiftX;
                    scaleY = seed.scale[1] + shiftY;
                    scaledSprites[i] = 1u;
                }
                ++appliedSaved;
            } else if (s.comboIndex != 0 && (!obj || !obj->m_hasDynamicallySaved)) {
                const auto [mx, my] = comboMoves[s.comboIndex];
                if (mx != 0.0 || my != 0.0) {
                    if ((s.flags & kSpriteIgnoreMoveX) == 0u) cx += mx;
                    cy += my;
                    ++appliedMove;
                }
            }

            restoredCenters[i] = {cx, cy};
            snapshot[p] = seed.color;
            snapshot[p + 1u] = 0u;
            size_t cur = p + 2u;
            if (hasCenter) {
                packDouble(cur, cx);
                packDouble(cur + 2u, cy);
                cur += 4u;
            }
            if (hasAngles) {
                packFloat(cur, angleX);
                packFloat(cur + 1u, angleY);
                packFloat(cur + 2u, rotOffX);
                packFloat(cur + 3u, rotOffY);
                cur += 4u;
            }
            if (hasScale) {
                packFloat(cur, scaleX);
                packFloat(cur + 1u, scaleY);
                packFloat(cur + 2u, shiftX);
                packFloat(cur + 3u, shiftY);
                cur += 4u;
            }
            if (hasExtra) {
                snapshot[cur] = seed.beforeArea;
                packFloat(cur + 1u, 0.0f);
            }
        }

        if (totalWords) {
            if (!state.snapshot) state.snapshot = ComputeBackend::createBuffer();
            ComputeBackend::storeCopy(state.snapshot, totalWords * sizeof(uint32_t), snapshot.data());
            dispatchReset(ReplayAction::Restore, state.snapshot);
            spillPracticeCheckpoints();
        }
        rebuildSectionBoundsFromCenters(restoredCenters, scaledSprites, state.sections);
        log::info("GPU external checkpoint restored: savedRefSprites={}, movedSprites={}, totalSavedRefs={}",
                  appliedSaved, appliedMove, savedRefs.size());
    }

    enterPreparedFrame_ = UINT32_MAX;
    syncVisibilityWarp();
    lastComputedFrame_ = 0xFFFFFFFFu;
    replayCache_.valid = false;
    chunkSectionsValid_ = false;
    initializeGroupBuffer_ = true;
    parkSectionOrderObjects();
}

void GpuStaticRenderer::prunePracticeCheckpoints(const PlayLayer* layer) {
    if (layer_ != layer || practiceCheckpoints_.empty()) return;
    std::unordered_set<const CheckpointObject*> retained;
    if (auto* checkpoints = layer->m_checkpointArray) {
        for (auto* checkpoint : CCArrayExt<CheckpointObject*>(checkpoints)) retained.insert(checkpoint);
    }
    if (auto* dict = layer->m_checkpointsDict) {
        for (auto [id, checkpoint] : CCDictionaryExt<int, CheckpointObject*>(dict)) {
            if (checkpoint) retained.insert(checkpoint);
        }
    }
    if (layer->m_lastSavedCheckpoint) retained.insert(layer->m_lastSavedCheckpoint);
    if (layer->m_player1 && layer->m_player1->m_pendingCheckpoint) retained.insert(layer->m_player1->m_pendingCheckpoint);
    if (layer->m_player2 && layer->m_player2->m_pendingCheckpoint) retained.insert(layer->m_player2->m_pendingCheckpoint);
    std::erase_if(practiceCheckpoints_, [&](const auto& entry) {
        if (retained.contains(entry.first)) return false;
        pendingPracticeSpills_ -= static_cast<bool>(entry.second.readback);
        return true;
    });
    if (practiceCheckpoints_.empty()) {
        baselineCheckpoint_.clear();
        baselineCheckpoint_.shrink_to_fit();
    }
}

std::unordered_map<uint32_t, BoundsFixtureActivity> GpuStaticRenderer::readBoundsFixtureActivity() const {
    std::unordered_map<uint32_t, BoundsFixtureActivity> result;
    if (!active_ || !spriteSsbo_ || !ComputeBackend::supportsReadback()) return result;
    const auto sprites = readSprites();
    for (size_t i = 0; i < spriteOrder_.size(); ++i) {
        if ((sprites[i].flags & (512u | 1024u)) == (512u | 1024u) &&
            sprites[i].radius < 0.0f && sprites[i].radius > kPendingOffsetBounds) {
            const auto& rect = sprites[i].childTransform;
            result.emplace(static_cast<uint32_t>(spriteOrder_[i]), BoundsFixtureActivity{!std::signbit(rect[2]),
                CCRect{rect[0], rect[1], std::abs(rect[2]), rect[3]}});
        }
    }
    return result;
}

void GpuStaticRenderer::indexPromotedRoots(const std::vector<const CCNode*>& roots, std::span<const setup::HeldInput> held) {
    if (roots.empty() && pendingBounds_.empty() && held.empty()) return;
    auto first = UINT32_MAX;
    uint32_t last = 0;
    for (const auto* root : roots) {
        first = std::min(first, root->m_uID);
        last = std::max(last, root->m_uID);
    }
    for (const auto& pending : pendingBounds_) {
        first = std::min(first, pending.object->m_uID);
        last = std::max(last, pending.object->m_uID);
    }

    for (const auto& input : held) {
        first = std::min(first, input.sprite->m_uID);
        last = std::max(last, input.sprite->m_uID);
    }
    const auto span = size_t{last} - first + 1;
    if (span <= (roots.size() + pendingBounds_.size() + held.size() * 2) * 8 + 4096) {
        firstPromotedRootId_ = first;
        promotedRootsById_.resize(span);
    }
    for (const auto* root : roots) {
        const auto index = root->m_uID - firstPromotedRootId_;
        if (index < promotedRootsById_.size() &&
            (!promotedRootsById_[index] || promotedRootsById_[index] == root)) {
            promotedRootsById_[index] = root;
        } else {
            promotedRootOverflow_.push_back(root);
        }
    }
    std::ranges::sort(promotedRootOverflow_, std::less<>{});
}

void GpuStaticRenderer::addPromotedRoot(const CCNode* root) {
    const auto index = root->m_uID - firstPromotedRootId_;
    if (index < promotedRootsById_.size() &&
        (!promotedRootsById_[index] || promotedRootsById_[index] == root)) {
        promotedRootsById_[index] = root;
    } else {
        const auto entry = std::ranges::lower_bound(promotedRootOverflow_, root, std::less<>{});
        if (entry == promotedRootOverflow_.end() || *entry != root) promotedRootOverflow_.insert(entry, root);
    }
}

bool GpuStaticRenderer::suppressNativeAtlasAttachment(const CCNode* sprite) const {
    if (!active_ || !sprite) return false;
    const auto index = sprite->m_uID - firstPromotedRootId_;
    if (index < suppressAttachmentById_.size() && suppressAttachmentById_[index] &&
        promotedRootsById_[index] == sprite) return true;
    return std::ranges::binary_search(suppressAttachmentOverflow_, sprite, std::less<>{});
}

void GpuStaticRenderer::indexLiveSpriteRoots(std::span<const IndexedLiveSpriteRoot> roots) {
    auto first = UINT32_MAX;
    uint32_t last = 0;
    for (const auto& entry : roots) {
        first = std::min(first, entry.root.id);
        last = std::max(last, entry.root.id);
    }
    const auto span = size_t{last} - first + 1;
    if (span > roots.size() * 8 + 4096) {
        liveSpriteRoots_.reserve(roots.size());
        for (const auto& [node, root] : roots) liveSpriteRoots_.try_emplace(node, root);
        return;
    }

    firstLiveSpriteRootId_ = first;
    liveSpriteRootsById_.resize(span);
    for (const auto& entry : roots) {
        auto& slot = liveSpriteRootsById_[entry.root.id - first];
        if (!slot.node) slot = entry;
        else if (slot.node != entry.node) liveSpriteRoots_.try_emplace(entry.node, entry.root);
    }
}

const GpuStaticRenderer::LiveSpriteRoot* GpuStaticRenderer::findLiveSpriteRoot(const CCNode* node) const {
    const auto index = node->m_uID - firstLiveSpriteRootId_;
    if (index < liveSpriteRootsById_.size()) {
        const auto& slot = liveSpriteRootsById_[index];
        if (slot.node == node) return &slot.root;
        if (!slot.node) return nullptr;
    }
    if (liveSpriteRoots_.empty()) return nullptr;
    const auto match = liveSpriteRoots_.find(node);
    return match != liveSpriteRoots_.end() && match->second.id == node->m_uID ? &match->second : nullptr;
}

bool GpuStaticRenderer::hasStandaloneLiveSpriteAncestor(const CCNode* node) const {
    if (liveSpriteRootsById_.empty() && liveSpriteRoots_.empty()) return false;
    for (; node; node = node->m_pParent) {
        if (const auto* root = findLiveSpriteRoot(node)) return root->standalone;
    }
    return false;
}

void GpuStaticRenderer::dumpDiagnostics() const {
    if (!active_ || !layer_) return;
    const auto liveDraws = std::ranges::count_if(nodeGroups_, [](const auto& group) {
        return !group.spriteCount && group.hasDraws();
    });
    log::info("GPU live animation quads: {} uploaded quads, {} live-only draws ({} live-only batches)",
              stockQuadCount_, liveDraws, liveOnlyBatches_);
    if (Mod::get()->getLaunchFlag("snapshot-animate-state")) {
        std::unordered_set<GameObject*> animatedRoots;
        size_t animatedQuads = 0;
        for (const auto& group : nodeGroups_) {
            if (!group.hasDraws()) continue;
            auto* node = group.targetBatch;
            auto* descendants = node->getDescendants();
            if (!descendants) continue;
            auto* atlas = node->getTextureAtlas();
            if (!atlas) continue;
            const auto* quads = atlas->m_pQuads;
            const auto count = std::min(atlas->getTotalQuads(), descendants->count());
            for (unsigned index = 0; index < count; ++index) {
                const auto& quad = quads[index];
                if (quad.tl.vertices.x == quad.br.vertices.x && quad.tl.vertices.y == quad.br.vertices.y &&
                    quad.tr.vertices.x == quad.bl.vertices.x && quad.tr.vertices.y == quad.bl.vertices.y) continue;
                auto* root = batchChild(static_cast<CCSprite*>(descendants->objectAtIndex(index)), node);
                if (isPromotedRoot(root)) continue;
                auto* obj = typeinfo_cast<GameObject*>(root);
                if (!obj || (obj->m_classType != GameObjectClassType::Animated &&
                    !obj->getHasSyncedAnimation())) continue;
                animatedRoots.insert(obj);
                ++animatedQuads;
            }
        }
        log::info("GPU animated atlas coverage: {} visible roots, {} quads", animatedRoots.size(), animatedQuads);
    }
    auto* em = layer_->m_effectManager;
    size_t toggleMismatch = 0, opMismatch = 0, posMismatch = 0;
    for (size_t g = 1; g < layer_->m_groups.size(); ++g) {
        CCArray* gArr = layer_->m_groups[g];
        if (!gArr || !gArr->data || gArr->data->num == 0 || !gArr->data->arr[0]) continue;
        auto* rep = static_cast<GameObject*>(gArr->data->arr[0]);
        const bool stockDisabled = rep->m_isGroupDisabled;
        const float gpuOp = em ? em->opacityModForGroup(static_cast<int>(g)) : 1.0f;
        if (!stockDisabled && std::fabs(rep->m_opacityMod - gpuOp) > 0.05f) {
            if (opMismatch < 10) {
                log::info(
                    "GPU diag opMismatch: g={} stockOp={:.3f} gpuOp={:.3f} groupCount={}",
                    g, rep->m_opacityMod, gpuOp, rep->m_groupCount
                );
            }
            ++opMismatch;
        }
    }

    for (size_t comboIdx = 1; comboIdx < comboCpu_.size(); ++comboIdx) {
        const auto& c = comboCpu_[comboIdx];
        const bool repDisabled = c.rep && (c.rep->m_isGroupDisabled || c.rep->m_isGroupDisabledTemp);
        const bool gpuDisabled = (comboGpu_[comboIdx].visible == 0u);
        if (repDisabled != gpuDisabled) {
            if (toggleMismatch < 10) {
                log::info(
                    "GPU diag comboToggleMismatch: combo={} repDisabled={} gpuDisabled={}",
                    comboIdx, repDisabled, gpuDisabled
                );
            }
            ++toggleMismatch;
        }
        if (!c.rep) continue;

        auto gst = comboGpu_[comboIdx];
        if (replayTransforms_) updateComboPosition(c, gst);
        const double gx = static_cast<double>(gst.posMat[0]) * c.repStartX + static_cast<double>(gst.posMat[2]) * c.repStartY + static_cast<double>(gst.posOffset[0]);
        const double gy = static_cast<double>(gst.posMat[1]) * c.repStartX + static_cast<double>(gst.posMat[3]) * c.repStartY + static_cast<double>(gst.posOffset[1]);
        const double dx = gx - c.rep->m_positionX;
        const double dy = gy - c.rep->m_positionY;
        if (std::fabs(dx) > 1.0 || std::fabs(dy) > 1.0) {
            if (posMismatch < 10) {
                log::info(
                    "GPU diag posMismatch: combo={} nGrp={} rot={} dx={:.2f} dy={:.2f} vis={} op={:.3f}",
                    comboIdx, c.groups.size(), c.hasRotated, dx, dy, gst.visible, gst.opacity
                );
            }
            ++posMismatch;
        }
    }

    log::info(
        "GPU diag summary: moveCalls={} rotCalls={} scaleCalls={} toggleMismatch={} opMismatch={} posMismatch={}",
        moveCallCount_, rotCallCount_, scaleCallCount_, toggleMismatch, opMismatch, posMismatch
    );

    if (em && initBlending_.size() == kColorChannelCount) {
        size_t blendingChanged = 0;
        for (size_t id = 1; id < kColorChannelCount; ++id) {
            const uint8_t curB = channelBlends(*em, static_cast<int>(id));
            if (curB != initBlending_[id]) {
                if (blendingChanged < 10) {
                    log::info("GPU diag blendingChanged: id={} init={} cur={}", id, initBlending_[id], curB);
                }
                ++blendingChanged;
            }
        }
        log::info("GPU diag blendingChanged={}", blendingChanged);
    }
}

void GpuStaticRenderer::dumpLiveDiffDiagnostics(int attempt, double levelTime, uint32_t diffPixels,
                                                const std::array<float, 4>& worldBox, bool hasWorldBox) const {
    if (!active_ || !layer_ || !totalSprites_) return;

    const auto& gs = layer_->m_gameState;
    const auto sections = visSnapshot_.valid ? visSnapshot_.sections : playLayerSections(*layer_);
    log::info(
        "Live Diff Diag state: attempt={} t={:.6f} totalTime={:.6f} diffPx={} practice={} musicSync={} "
        "cmdIdx={} sections=[{},{},{},{}] cam=({:.2f},{:.2f}) zoom={:.4f} angle={:.2f} "
        "audioPulse={:.4f}({}) extExtrap={} replayCacheValid={} cacheHit={} curFrame={} lastComp={} lastCkpt={} ckptVis={} depthPass={} shaderLevel={} "
        "worldBox=[{:.1f},{:.1f}..{:.1f},{:.1f}]({})",
        attempt, levelTime, gs.m_totalTime, diffPixels,
        layer_->m_isPracticeMode, layer_->m_practiceMusicSync, gs.m_commandIndex,
        sections[0], sections[1], sections[2], sections[3],
        gs.m_cameraPosition.x, gs.m_cameraPosition.y, gs.m_cameraZoom, gs.m_cameraAngle,
        audioPulse_.value_or(0.0f), audioPulse_.has_value(), externalExtrapolation_,
        replayCache_.valid, lastFrameReusedCache_, CCDirector::get()->getTotalFrames(),
        lastComputedFrame_, lastSaveCkptFrame_, lastSaveCkptRanVisOnly_,
        overdrawPass_.enabled(), shaderLevel_,
        worldBox[0], worldBox[1], worldBox[2], worldBox[3], hasWorldBox
    );

    const auto& buffers = frameBuffers_[frameBufferIndex_];
    if (!buffers.vertices || !buffers.commands || orderedChunks_.empty()) return;

    const auto sprites = readSprites();
    std::vector<DrawElementsIndirectCommand> cmds(orderedChunks_.size());
    std::vector<ccV3F_C4B_T2F_Quad> gpuQuads(totalSprites_);
    {
        const auto prevSsbo = ComputeBackend::uploadBinding();
        ComputeBackend::barrier(BarrierKind::Transfer | BarrierKind::Storage);
        ComputeBackend::bindUpload(buffers.commands);
        ComputeBackend::read(cmds.size() * sizeof(DrawElementsIndirectCommand), cmds.data());
        ComputeBackend::bindUpload(buffers.vertices);
        ComputeBackend::read(gpuQuads.size() * sizeof(ccV3F_C4B_T2F_Quad), gpuQuads.data());
        ComputeBackend::bindUpload(prevSsbo);
    }

    auto formatGroups = [](const GameObject* obj) -> std::string {
        if (!obj || !obj->m_groups || obj->m_groupCount == 0) return "[]";
        std::string s = "[";
        const size_t n = std::min<size_t>(obj->m_groupCount, obj->m_groups->size());
        for (size_t i = 0; i < n; ++i) {
            if (i) s += ',';
            s += std::to_string((*obj->m_groups)[i]);
        }
        s += ']';
        return s;
    };

    auto quadBounds = [](const ccV3F_C4B_T2F_Quad& q) {
        const float minX = std::min({q.tl.vertices.x, q.bl.vertices.x, q.tr.vertices.x, q.br.vertices.x});
        const float maxX = std::max({q.tl.vertices.x, q.bl.vertices.x, q.tr.vertices.x, q.br.vertices.x});
        const float minY = std::min({q.tl.vertices.y, q.bl.vertices.y, q.tr.vertices.y, q.br.vertices.y});
        const float maxY = std::max({q.tl.vertices.y, q.bl.vertices.y, q.tr.vertices.y, q.br.vertices.y});
        return std::array<float, 4>{minX, minY, maxX, maxY};
    };

    auto quadDegenerate = [](const ccV3F_C4B_T2F_Quad& q) {
        return q.tl.vertices.x == q.br.vertices.x && q.tl.vertices.y == q.br.vertices.y &&
               q.tr.vertices.x == q.bl.vertices.x && q.tr.vertices.y == q.bl.vertices.y;
    };

    auto packQuadRgba = [](const ccColor4B& c) -> uint32_t {
        return static_cast<uint32_t>(c.r) | (static_cast<uint32_t>(c.g) << 8u) |
               (static_cast<uint32_t>(c.b) << 16u) | (static_cast<uint32_t>(c.a) << 24u);
    };

    auto boxIntersects = [&](const std::array<float, 4>& b, float pad) {
        if (!hasWorldBox) return true;
        return b[2] >= worldBox[0] - pad && b[0] <= worldBox[2] + pad &&
               b[3] >= worldBox[1] - pad && b[1] <= worldBox[3] + pad;
    };

    auto quadDiffScore = [&](const ccV3F_C4B_T2F_Quad& a, const ccV3F_C4B_T2F_Quad& b,
                             float& maxPos, float& maxUv, int& maxCol) {
        const auto* va = reinterpret_cast<const GpuVertex*>(&a);
        const auto* vb = reinterpret_cast<const GpuVertex*>(&b);
        maxPos = 0.0f;
        maxUv = 0.0f;
        maxCol = 0;
        for (int k = 0; k < 4; ++k) {
            maxPos = std::max(maxPos, std::max(std::fabs(va[k].x - vb[k].x), std::fabs(va[k].y - vb[k].y)));
            maxUv = std::max(maxUv, std::max(std::fabs(va[k].u - vb[k].u), std::fabs(va[k].v - vb[k].v)));
            for (int ch = 0; ch < 4; ++ch) {
                const int ca = static_cast<int>((va[k].rgba >> (8 * ch)) & 0xffu);
                const int cb = static_cast<int>((vb[k].rgba >> (8 * ch)) & 0xffu);
                maxCol = std::max(maxCol, std::abs(ca - cb));
            }
        }
    };

    struct StockQuadInfo {
        ccV3F_C4B_T2F_Quad quad;
        std::array<float, 4> bounds;
        CCSprite* sprite = nullptr;
        GameObject* root = nullptr;
        uint32_t atlasIdx = 0;
        bool matched = false;
    };
    struct GpuQuadInfo {
        ccV3F_C4B_T2F_Quad quad;
        std::array<float, 4> bounds;
        uint32_t chunkStart = 0;
        uint32_t chunkEnd = 0;
        uint32_t emittedOffset = 0;
        bool matched = false;
    };

    size_t totalBatchDiffs = 0;
    size_t loggedQuads = 0;
    constexpr size_t kMaxLoggedQuads = 16;

    for (size_t gi = 0; gi < nodeGroups_.size(); ++gi) {
        const auto& group = nodeGroups_[gi];
        if (!group.spriteCount || !group.targetBatch) continue;
        auto* node = group.targetBatch;
        auto* atlas = node->getTextureAtlas();
        auto* descendants = node->getDescendants();

        const bool uiBatch = hasScreenSprites_ && layer_->m_uiTriggerUI && node->getParent() == layer_->m_uiTriggerUI;
        std::vector<StockQuadInfo> stockList;
        if (atlas && descendants && descendants->data) {
            const auto* quads = atlas->m_pQuads;
            const unsigned count = std::min(atlas->getTotalQuads(), descendants->data->num);
            for (unsigned idx = 0; idx < count; ++idx) {
                const auto& q = quads[idx];
                if (quadDegenerate(q)) continue;
                auto* spr = static_cast<CCSprite*>(descendants->data->arr[idx]);
                auto* rootNode = batchChild(spr, node);
                if (!isPromotedRoot(rootNode)) continue;
                const auto b = quadBounds(q);
                if (!uiBatch && !boxIntersects(b, 64.0f)) continue;
                stockList.push_back({q, b, spr, typeinfo_cast<GameObject*>(rootNode), idx, false});
            }
        }

        std::vector<GpuQuadInfo> gpuList;
        const uint32_t chunkBegin = group.firstOrderedChunk;
        const uint32_t chunkEndIdx = std::min<uint32_t>(
            chunkBegin + group.orderedChunkCount, static_cast<uint32_t>(orderedChunks_.size()));
        for (uint32_t ci = chunkBegin; ci < chunkEndIdx; ++ci) {
            const auto chunk = orderedChunks_[ci];
            if (chunk.endOrVertexCount & kStockChunk) continue;
            const uint32_t start = chunk.first & ~kChunkFlagMask;
            const uint32_t end = chunk.endOrVertexCount;
            const uint32_t emitted = cmds[ci].count / 6u;
            const uint32_t baseQuad = static_cast<uint32_t>(cmds[ci].baseVertex) / 4u;
            for (uint32_t q = 0; q < emitted; ++q) {
                const uint32_t qi = baseQuad + q;
                if (qi >= gpuQuads.size()) break;
                const auto& gq = gpuQuads[qi];
                if (quadDegenerate(gq)) continue;
                const auto b = quadBounds(gq);
                if (!uiBatch && !boxIntersects(b, 64.0f)) continue;
                gpuList.push_back({gq, b, start, end, q, false});
            }
        }

        if (stockList.empty() && gpuList.empty()) continue;

        for (auto& sq : stockList) {
            for (auto& gq : gpuList) {
                if (gq.matched) continue;
                float mp = 0.0f, mu = 0.0f;
                int mc = 0;
                quadDiffScore(sq.quad, gq.quad, mp, mu, mc);
                if (mp == 0.0f && mu == 0.0f && mc == 0) {
                    sq.matched = true;
                    gq.matched = true;
                    break;
                }
            }
        }

        for (auto& sq : stockList) {
            if (sq.matched) continue;
            int bestIdx = -1;
            float bestDist = 40.0f;
            float bestPos = 0.0f, bestUv = 0.0f;
            int bestCol = 0;
            for (size_t j = 0; j < gpuList.size(); ++j) {
                if (gpuList[j].matched) continue;
                const float scx = 0.5f * (sq.bounds[0] + sq.bounds[2]);
                const float scy = 0.5f * (sq.bounds[1] + sq.bounds[3]);
                const float gcx = 0.5f * (gpuList[j].bounds[0] + gpuList[j].bounds[2]);
                const float gcy = 0.5f * (gpuList[j].bounds[1] + gpuList[j].bounds[3]);
                const float dist = std::hypot(scx - gcx, scy - gcy);
                if (dist < bestDist) {
                    bestDist = dist;
                    bestIdx = static_cast<int>(j);
                    quadDiffScore(sq.quad, gpuList[j].quad, bestPos, bestUv, bestCol);
                }
            }
            if (bestIdx >= 0) {
                sq.matched = true;
                gpuList[bestIdx].matched = true;
                ++totalBatchDiffs;
                if (loggedQuads < kMaxLoggedQuads) {
                    ++loggedQuads;
                    const auto* obj = sq.root;

                    const auto* drawn = batchChild(sq.sprite, node);
                    uint32_t matchedSpriteIdx = UINT32_MAX;
                    for (uint32_t si = gpuList[bestIdx].chunkStart; si < gpuList[bestIdx].chunkEnd && si < totalSprites_; ++si) {
                        const auto* owner = spriteObjects_[si];
                        if (!owner || (obj ? owner != obj :
                            (owner->m_colorSprite != drawn && owner->m_glowSprite != drawn))) continue;
                        obj = owner;
                        matchedSpriteIdx = si;
                        break;
                    }
                    const auto sRgba = packQuadRgba(sq.quad.bl.colors);
                    const auto gRgba = packQuadRgba(gpuList[bestIdx].quad.bl.colors);
                    if (matchedSpriteIdx < sprites.size()) {
                        const auto& sp = sprites[matchedSpriteIdx];
                        const double dPosX = obj ? (sp.liveCenter[0] - obj->m_positionX) : 0.0;
                        const double dPosY = obj ? (sp.liveCenter[1] - obj->m_positionY) : 0.0;
                        const float dAng = obj ? (sp.liveAngle - obj->m_fRotationX) : 0.0f;
                        const float dScX = obj ? (sp.scale[0] - obj->m_fScaleX) : 0.0f;
                        const float dScY = obj ? (sp.scale[1] - obj->m_fScaleY) : 0.0f;

                        const auto stkTr = drawn ? drawn->m_sTransform : CCAffineTransformMakeIdentity();
                        const float cachedAngleY = (sp.flags & kSpriteIndependentAngles) ? sp.boundsFactorOrAngles[1] : sp.cachedAngle;
                        log::info(
                            "Live Diff Diag MISMATCH batch={} sp={} oid={} uID={} grps={} combo={} rad={:.1f} flags=0x{:x} "
                            "posD={:.5f} uvD={:.5f} colD={} stockRGBA=0x{:08x} gpuRGBA=0x{:08x} "
                            "stockBL=({:.4f},{:.4f}) gpuBL=({:.4f},{:.4f}) dPos=({:.6f},{:.6f}) dAng={:.6f} dSc=({:.6f},{:.6f}) "
                            "cPos=({},{}) stkPos=({},{}) cTr=({},{}) stkTr=({},{}) cAng=({},{}) cSc=({},{}) "
                            "areaOff=({},{}) rot=({},{}) spAng={} scale=({},{}) spScale=({},{}) "
                            "act={} gpuAct={} areaM=0x{:x} areaGeoCnt={} journalScale={}",
                            gi, matchedSpriteIdx, obj ? obj->m_objectID : -1, obj ? obj->m_uID : -1, formatGroups(obj),
                            sp.comboIndex, sp.radius, sp.flags,
                            bestPos, bestUv, bestCol, sRgba, gRgba,
                            sq.quad.bl.vertices.x, sq.quad.bl.vertices.y,
                            gpuList[bestIdx].quad.bl.vertices.x, gpuList[bestIdx].quad.bl.vertices.y,
                            dPosX, dPosY, dAng, dScX, dScY,
                            sp.cachedPosition[0], sp.cachedPosition[1],
                            drawn ? drawn->m_fTransformX : 0.0f, drawn ? drawn->m_fTransformY : 0.0f,
                            sp.cachedTranslation[0], sp.cachedTranslation[1],
                            stkTr.tx, stkTr.ty,
                            sp.cachedAngle, cachedAngleY, sp.cachedScale[0], sp.cachedScale[1],
                            obj ? obj->m_positionXOffset : 0.0f, obj ? obj->m_positionYOffset : 0.0f,
                            obj ? obj->m_fRotationX : 0.0f, obj ? obj->m_fRotationY : 0.0f, sp.liveAngle,
                            obj ? obj->m_fScaleX : 0.0f, obj ? obj->m_fScaleY : 0.0f, sp.scale[0], sp.scale[1],
                            obj ? obj->m_isActivated : false, (sp.baseColorAndVariance & (1u << 29)) != 0u,
                            sp.comboIndex < comboGpu_.size() ? comboGpu_[sp.comboIndex].areaModes : 0u,
                            sp.comboIndex < comboGpu_.size() ? comboGpu_[sp.comboIndex].areaGeometryCount : 0u,
                            (sp.blendAndOpacity & kSpriteJournalAreaRotate) == kSpriteJournalAreaScale
                        );
                    } else {
                        log::info(
                            "Live Diff Diag MISMATCH batch={} oid={} uID={} grps={} posD={:.4f} uvD={:.5f} colD={} "
                            "stockRGBA=0x{:08x} gpuRGBA=0x{:08x} stockBL=({:.2f},{:.2f}) gpuBL=({:.2f},{:.2f})",
                            gi, obj ? obj->m_objectID : -1, obj ? obj->m_uID : -1, formatGroups(obj),
                            bestPos, bestUv, bestCol, sRgba, gRgba,
                            sq.quad.bl.vertices.x, sq.quad.bl.vertices.y,
                            gpuList[bestIdx].quad.bl.vertices.x, gpuList[bestIdx].quad.bl.vertices.y
                        );
                    }
                }
            }
        }

        for (const auto& sq : stockList) {
            if (sq.matched) continue;
            ++totalBatchDiffs;
            if (loggedQuads < kMaxLoggedQuads) {
                ++loggedQuads;
                const auto* obj = sq.root;
                uint32_t spIdx = UINT32_MAX;
                for (uint32_t si = group.spriteOffset; si < group.spriteOffset + group.spriteCount && si < totalSprites_; ++si) {
                    if (spriteObjects_[si] == obj) { spIdx = si; break; }
                }
                const auto sRgba = packQuadRgba(sq.quad.bl.colors);
                if (spIdx < sprites.size()) {
                    const auto& sp = sprites[spIdx];
                    bool inChunk = false;
                    uint32_t chunkEmitted = 0;
                    for (uint32_t ci = chunkBegin; ci < chunkEndIdx; ++ci) {
                        const auto chunk = orderedChunks_[ci];
                        if (chunk.endOrVertexCount & kStockChunk) continue;
                        const uint32_t cStart = chunk.first & ~kChunkFlagMask;
                        if (spIdx >= cStart && spIdx < chunk.endOrVertexCount) {
                            inChunk = true;
                            chunkEmitted = cmds[ci].count / 6u;
                            break;
                        }
                    }
                    int tileIdx = -1;
                    std::array<GLint, 4> tSec{0, 0, 0, 0};
                    bool tWasIn = false;
                    for (size_t ti = 0; ti < sectionTiles_.size(); ++ti) {
                        const auto& t = sectionTiles_[ti];
                        if (spIdx >= t.sprites.start && spIdx < t.sprites.start + t.sprites.count) {
                            tileIdx = static_cast<int>(ti);
                            tSec = t.sections;
                            tWasIn = t.wasInSections;
                            break;
                        }
                    }
                    const auto& cg = sp.comboIndex < comboGpu_.size() ? comboGpu_[sp.comboIndex] : GroupComboGpuState{};
                    std::string fadeStepsStr;
                    if (sp.comboIndex < pendingAreas_.size()) {
                        const auto& fades = pendingAreas_[sp.comboIndex][static_cast<size_t>(GJAreaActionType::Fade)];
                        for (size_t fi = 0; fi < fades.size() && fi < 4; ++fi) {
                            const auto& fs = fades[fi];
                            fadeStepsStr += fmt::format(
                                "{}[ctr=({:.2f},{:.2f}) len={:.1f} dz={:.2f} mod=({:.1f},{:.1f}) dir={:.0f} val=({:.2f},{:.2f}) fl=0x{:x}]",
                                fi ? " " : "", fs.range[0], fs.range[1], fs.range[2], fs.range[3],
                                fs.shape[0], fs.shape[1], fs.shape[3], fs.values[0], fs.values[1], fs.flags);
                        }
                    }
                    log::info(
                        "Live Diff Diag STOCK-ONLY batch={} sp={} oid={} uID={} grps={} combo={} rad={:.1f} flags=0x{:x} "
                        "stockRGBA=0x{:08x} gpuCachedRGBA=0x{:08x} beforeArea=0x{:08x} blendOp=0x{:08x} colorCh=0x{:08x} "
                        "objOp={} opRel={} areaOpVal={:.4f} areaOpIdx={} lastFadeCnt={} "
                        "stockBox=[{:.1f},{:.1f}..{:.1f},{:.1f}] objPos=({:.2f},{:.2f}) spCenter=({:.2f},{:.2f}) "
                        "objScale=({:.3f},{:.3f}) spScale=({:.3f},{:.3f}) spCachedSc=({:.3f},{:.3f}) "
                        "cPos=({:.2f},{:.2f}) cTr=({:.2f},{:.2f}) objRot=({:.2f},{:.2f}) spAng=({:.2f},{:.2f}) "
                        "stockTexSz=({:.2f},{:.2f}) stockUnrot=({:.2f},{:.2f}) "
                        "act={} gpuAct={} inChunk={} chunkEmit={} tile={} tSec=[{},{},{},{}] tWasIn={} "
                        "comboVis={} comboOp={:.3f} areaModes=0x{:x} areaStart={} areaCnt={} areaGeoCnt={} fades={{{}}}",
                        gi, spIdx, obj ? obj->m_objectID : -1, obj ? obj->m_uID : -1, formatGroups(obj),
                        sp.comboIndex, sp.radius, sp.flags,
                        sRgba, sp.cachedColor, sp.beforeAreaColor, sp.blendAndOpacity, sp.colorChannel,
                        obj ? static_cast<int>(const_cast<GameObject*>(obj)->getOpacity()) : -1,
                        obj ? static_cast<int>(obj->m_areaOpacityRelated) : -1,
                        obj ? obj->m_areaOpacityValue : -1.0f,
                        obj ? obj->m_areaOpacityIndex : -1,
                        lastAreaFadeCounter_,
                        sq.bounds[0], sq.bounds[1], sq.bounds[2], sq.bounds[3],
                        obj ? obj->m_positionX : 0.0, obj ? obj->m_positionY : 0.0,
                        sp.liveCenter[0], sp.liveCenter[1],
                        obj ? obj->m_fScaleX : 0.0f, obj ? obj->m_fScaleY : 0.0f,
                        sp.scale[0], sp.scale[1], sp.cachedScale[0], sp.cachedScale[1],
                        sp.cachedPosition[0], sp.cachedPosition[1], sp.cachedTranslation[0], sp.cachedTranslation[1],
                        obj ? obj->m_fRotationX : 0.0f, obj ? obj->m_fRotationY : 0.0f, sp.liveAngle, sp.cachedAngle,
                        sp.stockTextureSize[0], sp.stockTextureSize[1],
                        sp.stockUnrotatedSize[0], sp.stockUnrotatedSize[1],
                        obj ? obj->m_isActivated : false, (sp.baseColorAndVariance & (1u << 29)) != 0u,
                        inChunk, chunkEmitted, tileIdx, tSec[0], tSec[1], tSec[2], tSec[3], tWasIn,
                        cg.visible, cg.opacity, cg.areaModes, cg.areaStart, cg.areaCount, cg.areaGeometryCount,
                        fadeStepsStr
                    );
                } else {
                    log::info(
                        "Live Diff Diag STOCK-ONLY batch={} oid={} uID={} grps={} stockRGBA=0x{:08x} stockBox=[{:.1f},{:.1f}..{:.1f},{:.1f}]",
                        gi, obj ? obj->m_objectID : -1, obj ? obj->m_uID : -1, formatGroups(obj), sRgba,
                        sq.bounds[0], sq.bounds[1], sq.bounds[2], sq.bounds[3]
                    );
                }
            }
        }
        for (const auto& gq : gpuList) {
            if (gq.matched) continue;
            ++totalBatchDiffs;
            if (loggedQuads < kMaxLoggedQuads) {
                ++loggedQuads;
                const auto gRgba = packQuadRgba(gq.quad.bl.colors);

                const float gcx = 0.5f * (gq.bounds[0] + gq.bounds[2]);
                const float gcy = 0.5f * (gq.bounds[1] + gq.bounds[3]);
                uint32_t bestSp = UINT32_MAX;
                float bestD = 1e9f;
                for (uint32_t si = gq.chunkStart; si < gq.chunkEnd && si < sprites.size(); ++si) {
                    const float d = std::hypot(static_cast<float>(sprites[si].liveCenter[0]) - gcx,
                                               static_cast<float>(sprites[si].liveCenter[1]) - gcy);
                    if (d < bestD) { bestD = d; bestSp = si; }
                }
                const auto* obj = bestSp < spriteObjects_.size() ? spriteObjects_[bestSp] : nullptr;
                log::info(
                    "Live Diff Diag GPU-ONLY batch={} nearSp={} dist={:.1f} oid={} uID={} grps={} "
                    "gpuRGBA=0x{:08x} gpuBox=[{:.1f},{:.1f}..{:.1f},{:.1f}] objPos=({:.2f},{:.2f}) act={} hide={} dis={}",
                    gi, bestSp, bestD, obj ? obj->m_objectID : -1, obj ? obj->m_uID : -1, formatGroups(obj),
                    gRgba, gq.bounds[0], gq.bounds[1], gq.bounds[2], gq.bounds[3],
                    obj ? obj->m_positionX : 0.0, obj ? obj->m_positionY : 0.0,
                    obj ? obj->m_isActivated : false, obj ? obj->m_isHide : false,
                    obj ? (obj->m_isGroupDisabled || obj->m_isGroupDisabledTemp) : false
                );
            }
        }
    }

    log::info("Live Diff Diag summary: totalBatchQuadDiffs={} logged={}", totalBatchDiffs, loggedQuads);
    if (totalBatchDiffs == 0 && layer_) {
        size_t particleHits = 0;
        auto scanParticles = [&](CCNode* parent, const char* tag) {
            if (!parent) return;
            for (auto* child : parent->getChildrenExt()) {
                auto* ps = typeinfo_cast<CCParticleSystemQuad*>(child);
                if (!ps || !ps->isVisible() || !ps->m_uParticleCount || !ps->m_pQuads) continue;
                const unsigned n = std::min<unsigned>(ps->m_uParticleIdx, ps->m_uTotalParticles);
                const auto pos = ps->getPosition();
                const bool rel = ps->getPositionType() != kCCPositionTypeFree;
                unsigned overlap = 0;
                for (unsigned k = 0; k < n; ++k) {
                    auto b = quadBounds(ps->m_pQuads[k]);
                    if (rel) { b[0] += pos.x; b[2] += pos.x; b[1] += pos.y; b[3] += pos.y; }
                    if (boxIntersects(b, 8.0f)) ++overlap;
                }
                if (overlap > 0 && particleHits < 8) {
                    ++particleHits;
                    const auto bf = ps->getBlendFunc();
                    log::info(
                        "Live Diff Diag PARTICLE layer={} pos=({:.1f},{:.1f}) type={} count={}/{} overlap={} "
                        "blend=({},{}) op={} batchNode={}",
                        tag, pos.x, pos.y, static_cast<int>(ps->getPositionType()),
                        ps->m_uParticleCount, ps->m_uParticleIdx, overlap,
                        bf.src, bf.dst, ps->getOpacity(), ps->getBatchNode() != nullptr
                    );
                }
            }
        };
        scanParticles(layer_->m_objectLayer, "obj");
        scanParticles(layer_->m_inShaderObjectLayer, "inShader");
        scanParticles(layer_->m_aboveShaderObjectLayer, "aboveShader");
        if (particleHits == 0) {
            log::info("Live Diff Diag: 0 promoted quad diffs and 0 overlapping CCParticleSystemQuads in worldBox");
        }
    }
}

}

void gdopti::gpu::GpuStaticRenderer::reportHeldFrames() const {
    if (resolvedHeldFrames_ || incompatibleHeldFrames_ || !pendingHeldFrames_.empty()) {
        geode::log::info("GPU held-frame handoff: resolved={}, incompatible={}, pending={}, Area={}",
                        resolvedHeldFrames_, incompatibleHeldFrames_, pendingHeldFrames_.size(), resolvedAreaHeldFrames_);
    }
}
#endif
