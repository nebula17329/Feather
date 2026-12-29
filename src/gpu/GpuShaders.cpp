#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "GpuStaticRendererInternal.hpp"
#include <Geode/Geode.hpp>

using namespace geode::prelude;
namespace gdopti::gpu {

#ifdef FEATHER_APPLE_METAL
std::string metal::libraryPath() {
    const auto path = Mod::get()->getResourcesDir() / "feather.metallib";
    return path.string();
}

void metal::reportFailure(const char* stage, const char* message) {
    log::warn("Metal replay {} failed: {}", stage, message ? message : "unknown error");
}

#endif

bool GpuStaticRenderer::submitComputePrograms() {
    quad_ = ComputeBackend::submitProgram("D", "quad_main");
    stitch_ = ComputeBackend::submitProgram("D", "stitch_commands");
    return quad_ && stitch_;
}

}
#else
#include "GpuStaticRendererInternal.hpp"
#include "../FrameExtrapolation.hpp"
#include "../GraphicsSettings.hpp"
#include "../MiniStatsHud.hpp"
#include "LivePixelDiff.hpp"

#include <Geode/Geode.hpp>

#include <algorithm>
#include <array>
#include <string>
#include <utility>

#include "shaders/Layout.glsl.hpp"
#include "shaders/ResetReplay.glsl.hpp"
#include "shaders/ReplayMath.glsl.hpp"
#include "shaders/EffectMath.glsl.hpp"
#include "shaders/GroupJournal.glsl.hpp"
#include "shaders/ComputeResources.glsl.hpp"
#include "shaders/AreaStage.glsl.hpp"
#include "shaders/EnterStage.glsl.hpp"
#include "shaders/CullStage.glsl.hpp"
#include "shaders/QuadStage.glsl.hpp"
#include "shaders/DetailOrder.glsl.hpp"

using namespace geode::prelude;

namespace gdopti::gpu {
namespace {

using namespace shaders;

constexpr char kStitchCommands[] = R"glsl(
#version 430 core
layout(local_size_x = 128) in;
struct DrawCmd { uint count; uint instanceCount; uint firstIndex; int baseVertex; uint baseInstance; };
layout(std430, binding = 0) readonly buffer Commands { DrawCmd commands[]; };
layout(std430, binding = 1) readonly buffer Ranges { uvec4 ranges[]; };
layout(std430, binding = 2) writeonly buffer Stitched { DrawCmd stitched[]; };
layout(std430, binding = 3) writeonly buffer Indices { uvec2 indices[]; };
shared uint prefix[128];
shared uint baseVertices[128];

void main() {
    uint groupIndex = gl_WorkGroupID.x;
    uint lane = gl_LocalInvocationID.x;
    uvec3 range = ranges[groupIndex].xyz; // First chunk, chunk count, destination quad.
    uint quads = 0u;
    if (lane < range.y) {
        DrawCmd command = commands[range.x + lane];
        quads = command.count / 6u;
        baseVertices[lane] = uint(command.baseVertex);
    }
    prefix[lane] = quads;
    barrier();
    for (uint step = 1u; step < range.y; step *= 2u) {
        uint previous = lane >= step ? prefix[lane - step] : 0u;
        barrier();
        prefix[lane] += previous;
        barrier();
    }
    uint total = prefix[range.y - 1u];
    if (lane == 0u) stitched[ranges[groupIndex].w] = DrawCmd(total * 6u, 1u, range.z * 6u, 0, 0u);
    // Every live quad contributes the same six indices. Search the prefix
    // to map each output quad back to its chunk without changing draw order.
    for (uint quad = lane; quad < total; quad += 128u) {
        uint start = 0u, end = range.y;
        while (start < end) {
            uint mid = (start + end) / 2u;
            if (prefix[mid] <= quad) start = mid + 1u;
            else end = mid;
        }
        uint firstQuad = start == 0u ? 0u : prefix[start - 1u];
        uint vertex = baseVertices[start] + (quad - firstQuad) * 4u;
        uint dst = (range.z + quad) * 3u;
        indices[dst + 0u] = vertex + uvec2(0u, 1u);
        indices[dst + 1u] = vertex + uvec2(2u, 3u);
        indices[dst + 2u] = vertex + uvec2(2u, 1u);
    }
}
)glsl";

constexpr char kPatchCombos[] = R"glsl(
#version 430 core
layout(local_size_x = 64) in;
struct ComboPatch { uvec4 state[4]; uint index; };
layout(std430, binding = 0) writeonly buffer Groups { uvec4 groups[]; };
layout(std430, binding = 1) readonly buffer Patches { ComboPatch patches[]; };
uniform uint u_count;

void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= u_count) return;
    uint first = patches[i].index * 4u;
    for (uint j = 0u; j < 4u; ++j) groups[first + j] = patches[i].state[j];
}
)glsl";

constexpr char kResolveDenseColors[] = R"glsl(
#version 430 core
layout(local_size_x = 64) in;
layout(std430, binding = 0) writeonly buffer Colors { vec4 colors[]; };
layout(std430, binding = 1) readonly buffer Adjustments { vec4 adjustments[]; };
struct Update {
    dvec4 hsv; // Cocos' HSVfromRGB of the current source.
    vec4 color;
    uvec4 range; // Adjustment offset, output offset, slot count, first workgroup.
};
layout(std430, binding = 2) readonly buffer Updates { Update updates[]; };
uniform uint u_count;
uniform uint u_firstGroup;

void main() {
    uint group = u_firstGroup + gl_WorkGroupID.x;
    uint first = 0u, end = u_count;
    // The CPU submits contiguous workgroups for each dirty source.
    while (first + 1u < end) {
        uint mid = (first + end) / 2u;
        if (updates[mid].range.w <= group) first = mid;
        else end = mid;
    }
    Update update = updates[first];
    uint i = (group - update.range.w) * 64u + gl_LocalInvocationID.x;
    if (i >= update.range.z) return;
    vec4 adjustment = adjustments[update.range.x + i];
    if (adjustment == vec4(0.0, 1.0, 1.0, 0.0)) {
        colors[update.range.y + i] = update.color;
        return;
    }
    // GameToolbox::transformColor applies the adjustment in double, then
    // Cocos selects a sector before GD truncates the result to RGB bytes.
    precise double hue = update.hsv.x;
    if (adjustment.x != 0.0) {
        hue += double(adjustment.x);
        if (hue < 0.0LF) hue += 360.0LF;
        else if (hue > 360.0LF) hue = double(int(hue) % 360);
    }
    const double minimum = 0.00009999999747378752LF;
    uint flags = uint(adjustment.w);
    precise double s = clamp((flags & 1u) != 0u ? update.hsv.y + double(adjustment.y) :
                            update.hsv.y * double(adjustment.y), minimum, 1.0LF);
    precise double v = clamp((flags & 2u) != 0u ? update.hsv.z + double(adjustment.z) :
                            update.hsv.z * double(adjustment.z), minimum, 1.0LF);
    precise double position = (hue >= 360.0LF ? 0.0LF : hue) * 0.01666666753590107LF;
    int sector = int(position);
    precise double fraction = position - double(sector);
    precise double low = v * (1.0LF - s);
    precise double down = v * (1.0LF - s * fraction);
    precise double up = v * (1.0LF - s * (1.0LF - fraction));
    dvec3 rgb;
    switch (sector) {
        case 0: rgb = dvec3(v, up, low); break;
        case 1: rgb = dvec3(down, v, low); break;
        case 2: rgb = dvec3(low, v, up); break;
        case 3: rgb = dvec3(low, down, v); break;
        case 4: rgb = dvec3(up, low, v); break;
        default: rgb = dvec3(v, low, down); break;
    }
    precise dvec3 scaled = rgb * 255.0LF;
    dvec3 bytes = dvec3(ivec3(scaled) & ivec3(255));
    colors[update.range.y + i] = vec4(vec3(bytes * 0.00392156862745098034LF), update.color.a);
}
)glsl";

constexpr char kPatchSprites[] = R"GLSL(
#version 430
layout(local_size_x = 64) in;
layout(std430, binding = 0) buffer Sprites { uint spriteWords[]; };
layout(std430, binding = 1) readonly buffer Patches { uvec2 patches[]; };
uniform uint u_count;
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= u_count) return;
    uvec2 wordUpdate = patches[i];
    uint address = wordUpdate.x & 0x7fffffffu;
    if ((wordUpdate.x & 0x80000000u) != 0u) spriteWords[address] &= wordUpdate.y;
    else spriteWords[address] = wordUpdate.y;
}
)GLSL";

}

GLuint submitDenseColorProgram() {
    return ComputeBackend::submitProgram(kResolveDenseColors, "dense HSV palette");
}

void prewarmUtilityPrograms() {

    ComputeBackend::submitBlocker();
    ComputeBackend::submitProgram(kSpriteLayout + kResetReplay, "sprite reset and checkpoint");
    ComputeBackend::submitProgram(kResolveDenseColors, "dense HSV palette");
    ComputeBackend::submitProgram(kStitchCommands, "indirect quad index stitching");
    ComputeBackend::submitProgram(kPatchCombos, "combo patches");
    ComputeBackend::submitProgram(kPatchSprites, "sprite word patches");
    ComputeBackend::submitProgram(kDetailOrder, "split detail order");
}

namespace {

std::string buildComputeProgramSource(bool useAreaTier, bool useEnterTier, bool cullDeco, bool skipGuards,
                                      bool overdrawPass, bool boundsAudit, bool keepNativeDecorations,
                                      bool fp32, bool extrap) {
    std::string source = kSpriteLayout;
    source += kShaderFlagsHeader;
    if (cullDeco) source += "#define GDOPTI_POTATO_MODE\n";
    if (!skipGuards) source += "#define GDOPTI_STRICT_PIVOT_AFFINE\n";
    if (overdrawPass) source += "#define GDOPTI_OVERDRAW_PASS\n";
    if (boundsAudit) source += "#define GDOPTI_BOUNDS_AUDIT\n";

    source += "#define GDOPTI_ARRIVAL\n";
    source += "#define GDOPTI_DUAL_BLEND\n";
    source += "#define GDOPTI_SCREEN_FLIP\n";
    source += "#define GDOPTI_UI\n";
    source += "#define GDOPTI_AUDIO_SCALE\n";
    source += "#define GDOPTI_ROTATING_DECORATIONS\n";
    source += "#define GDOPTI_SYNCED_ATLAS\n";
    source += "#define GDOPTI_ORDINARY_EDGE_FADE\n";
    source += "#define GDOPTI_AFFINE_CHILDREN\n";
    source += "#define GDOPTI_SPRITE_TREES\n";
    source += "#define GDOPTI_CUSTOM_GLOW\n";
    source += "#define GDOPTI_SPECIAL_BOUNDS\n";

    if (useAreaTier) {
        source += "#define GDOPTI_AREA\n";
        source += "#define GDOPTI_AREA_POSITION\n";
        source += "#define GDOPTI_ROTATED_SCALE\n";
        source += "#define GDOPTI_AREA_FADE_STATE\n";
        source += "#define GDOPTI_AREA_VARIANCE\n";
    }
    if (useEnterTier) {
        source += "#define GDOPTI_ENTER\n";
        source += "#define GDOPTI_ZERO_LENGTH_ENTER\n";
        source += "#define GDOPTI_RANDOM_ENTER\n";
        if (keepNativeDecorations) source += "#define GDOPTI_RANDOM_ENTER_STOCK_ANGLES\n";
        source += "#define GDOPTI_CLASSIC_ENTER\n";
        source += "#define GDOPTI_ENTER_SIDE_COUNT " + std::to_string(kEnterChannelCount * 2) + "u\n";
        source += "#define GDOPTI_ENTER_ROTATION_STATE\n";
    }

    appendReplayMath(source, fp32);
    appendEffectMath(source, fp32);

    appendComputeResources(source, fp32, extrap);
    appendAreaStage(source, fp32);
    appendEnterStage(source);
    appendCullStage(source, fp32);
    appendQuadMain(source, fp32);
    source += kSampledAffineReplay;
    appendQuadTail(source, fp32, extrap);
    return source;
}

std::string buildJournalProgramSource(bool areaJournal, bool areaPosition, bool precisePivot, bool fp32) {
    std::string replay = kSpriteLayout;
    if (areaPosition) replay += "#define GDOPTI_AREA_POSITION\n";
    replay += kShaderFlagsHeader;
    replay += "#define GDOPTI_ROTATED_SCALE\n";
    if (precisePivot) replay += "#define GDOPTI_PRECISE_PIVOT\n";
    if (areaJournal) {
        replay += "#define GDOPTI_AREA\n#define GDOPTI_AREA_JOURNAL\n#define GDOPTI_AREA_VARIANCE\n";
    }
    appendReplayMath(replay, fp32);
    if (areaJournal) appendEffectMath(replay, fp32);
    appendGroupJournal(replay, fp32);
    return replay;
}

struct StartupPrewarmState {
    bool started = false;
    std::vector<uint32_t> handles;
    std::vector<bool> finished;
};

StartupPrewarmState gStartupPrewarm;

}

void beginStartupShaderPrewarm() {
    if (gStartupPrewarm.started) return;
    gStartupPrewarm.started = true;
    const auto* mod = Mod::get();
    if (!mod || !mod->getSettingValue<bool>("enabled")) return;
    const auto rendererOverride = mod->getLaunchArgument("gpu-renderer").value_or("");
    const bool debugEnabled = mod->getSettingValue<bool>("debug-options");
    const bool cpuOnly = rendererOverride.empty()
        ? (debugEnabled && mod->getSettingValue<std::string>("renderer-mode") == "CPU Only")
        : (rendererOverride == "cpu" || rendererOverride == "off");
    if (cpuOnly) return;
    if (mod->getLaunchFlag("live-diff") || mod->getLaunchFlag("diff-detached") || mod->getLaunchFlag("diff-paired")) return;
    const auto& caps = ComputeBackend::capabilities();
    if (!caps.supported || !ComputeBackend::supportsParallelCompile()) return;

    prewarmUtilityPrograms();
    const auto graphics = gdopti::graphicsSettings();
    const bool overdrawPass = graphics.worldPercent > 25 &&
        GpuOverdrawPass::available(caps.maxStorageBindings, caps.maxComputeStorageBlocks);
    const bool extrap = gdopti::extrap::isEnabled();
    const bool fixRenderBugs = mod->getSettingValue<bool>("fix-gd-render-bugs");
    const bool boundsAudit = mod->getLaunchFlag("snapshot-scale-native-bounds");

    auto submit = [](std::string src, const char* label) {
        if (const uint32_t handle = ComputeBackend::submitProgram(std::move(src), label)) {
            gStartupPrewarm.handles.push_back(handle);
            gStartupPrewarm.finished.push_back(false);
        }
    };

    submit(buildComputeProgramSource(true, true, graphics.cullDeco, graphics.skipGuards,
                                     overdrawPass, boundsAudit, false, graphics.fp32Math, extrap), "compute");
    submit(buildComputeProgramSource(false, true, graphics.cullDeco, graphics.skipGuards,
                                     overdrawPass, boundsAudit, false, graphics.fp32Math, extrap), "compute");
    submit(buildComputeProgramSource(false, false, graphics.cullDeco, graphics.skipGuards,
                                     overdrawPass, boundsAudit, false, graphics.fp32Math, extrap), "compute");
    submit(buildJournalProgramSource(true, true, fixRenderBugs, graphics.fp32Math), "transform replay");
    submit(buildJournalProgramSource(true, false, fixRenderBugs, graphics.fp32Math), "transform replay");
    submit(buildJournalProgramSource(false, false, fixRenderBugs, graphics.fp32Math), "transform replay");
}

bool pollStartupShaderPrewarm(size_t& done, size_t& total) {
    total = gStartupPrewarm.handles.size();
    done = 0;
    for (size_t i = 0; i < total; ++i) {
        if (gStartupPrewarm.finished[i]) {
            ++done;
            continue;
        }
        if (ComputeBackend::programsReady({gStartupPrewarm.handles[i]}, false)) {
            ComputeBackend::finishProgram(gStartupPrewarm.handles[i]);
            gStartupPrewarm.finished[i] = true;
            ++done;
        }
    }
    return done == total;
}

bool GpuStaticRenderer::submitComputePrograms(bool rotatedScale, bool affineChildren, bool customGlow,
                                               bool specialBounds, bool areaVariance, bool screenFlip, bool audioScale,
                                               bool classicScaleHandoff, bool spritePatches, bool fractionalCorners,
                                               bool blackChildOpacity, bool rotatingDetail) {
    (void)rotatedScale;
    (void)affineChildren;
    (void)specialBounds;
    (void)areaVariance;
    hasScreenFlip_ = screenFlip;
    hasAudioScale_ = audioScale;
    hasCustomGlow_ = customGlow;

    const bool fp32 = gdopti::levelGraphics(*layer_).fp32Math;

    const bool hasAreaPosition = std::ranges::any_of(comboCpu_, &GroupComboCpuState::journalsPosition);
    const bool enterRotationState = hasEnter_ &&
        std::ranges::any_of(enterRotationState_, [](uint32_t word) { return word != 0u; });
    const bool linkedVisibility = std::ranges::any_of(comboCpu_, [](const auto& combo) { return combo.linkedVisibility; });
    const bool invalidateAffine = tintPivotScale_ || movingSelfPivot_ || overlappingRotations_ || scaledAnimation_ ||
        hasEnter_ || ordinaryEdgeFade_ || hasRotatingDecorations_ || syncedFramesSsbo_ || hasArrivalSort_;

    computeShaderFlags_ =
        (wideAreaHue_ ? kShaderFlagWideAreaHue : 0u) |
        ((jointAreaAxes_ && hasAreaPosition) ? kShaderFlagJointAreaAxes : 0u) |
        (tintDetailState_ ? kShaderFlagTintDetailState : 0u) |
        (classicScaleHandoff ? kShaderFlagClassicScaleHandoff : 0u) |
        (linkedVisibility ? kShaderFlagLinkedVisibility : 0u) |
        (retainedAreaRects_ ? kShaderFlagRetainedAreaRects : 0u) |
        (movingAreaOrigin_ ? kShaderFlagMovingAreaOrigin : 0u) |
        (areaFadeChannel_ ? kShaderFlagAreaFadeChannel : 0u) |
        (signedCustomBounds_ ? kShaderFlagSignedCustomBounds : 0u) |
        (invalidateAffine ? kShaderFlagInvalidateAffine : 0u) |
        (((areaJournalModes_ & kAreaAxes) != 0u) ? kShaderFlagDeferAreaAxes : 0u) |
        (fractionalCorners ? kShaderFlagFractionalCorners : 0u) |
        (blackChildOpacity ? kShaderFlagBlackChildOpacity : 0u) |
        (rotatingDetail ? kShaderFlagRotatingDetail : 0u) |
        (hasAreaFadeState_ ? kShaderFlagAreaFadeState : 0u) |
        (enterRotationState ? kShaderFlagEnterRotationState : 0u);

    const bool useAreaTier = hasArea_;
    const bool useEnterTier = hasArea_ || hasEnter_;
    const bool boundsAudit = Mod::get()->getLaunchFlag("snapshot-scale-native-bounds");
    featherExtrapCompiled_ = gdopti::extrap::isEnabled() && !isLivePixelDiffActive();

    std::string source = buildComputeProgramSource(
        useAreaTier, useEnterTier, cullDeco_, skipGuards_, overdrawPassWanted_,
        boundsAudit, keepNativeDecorations_, fp32, featherExtrapCompiled_);
    if (Mod::get()->getLaunchFlag("profile-load")) {

        log::info("GPU compute program: sourceBytes={} sourceHash={:016x} tier={}{} shaderFlags={:#x}",
                  source.size(), std::hash<std::string>{}(source),
                  useAreaTier ? "area" : "no-area", useEnterTier ? "+enter" : "", computeShaderFlags_);
    }

    computeProgram_ = ComputeBackend::submitProgram(std::move(source), "compute");
    if (replayTransforms_) {
        resetProgram_ = ComputeBackend::submitProgram(kSpriteLayout + kResetReplay,
                                             "sprite reset and checkpoint");
        const bool precisePivot = fixRenderBugs_ &&
            std::ranges::any_of(comboCpu_, &GroupComboCpuState::precisePivotRotation);
        const uint32_t commonJournalFlags =
            (classicScaleHandoff ? kShaderFlagClassicScaleHandoff : 0u) |
            (tintPivotScale_ ? kShaderFlagSmallAngles : 0u) |
            (scaledAnimation_ ? kShaderFlagScaledAnimation : 0u);
        positionShaderFlags_ = commonJournalFlags |
            (!areaSideRoutes_.empty() ? kShaderFlagSideHistory : 0u) |
            (retainedAreaRects_ ? kShaderFlagRetainedAreaRects : 0u) |
            (jointAreaAxes_ ? kShaderFlagJointAreaAxes : 0u);
        transformShaderFlags_ = commonJournalFlags |
            (movingAreaOrigin_ ? kShaderFlagMovingAreaOrigin : 0u) |
            (movingSelfPivot_ ? kShaderFlagMovingSelfPivot : 0u) |
            (overlappingRotations_ ? kShaderFlagOverlappingRotations : 0u);

        const bool hasAreaJournal = areaJournalModes_ != 0;
        if (hasAreaPosition) {
            positionProgram_.handle = ComputeBackend::submitProgram(
                buildJournalProgramSource(hasAreaJournal, true, precisePivot, fp32), "transform replay");
        }
        transformProgram_.handle = ComputeBackend::submitProgram(
            buildJournalProgramSource(hasAreaJournal, false, precisePivot, fp32), "transform replay");
    }
    if (spritePatches) spritePatchProgram_ = ComputeBackend::submitProgram(kPatchSprites, "sprite word patches");
    stitchProgram_ = ComputeBackend::submitProgram(kStitchCommands, "indirect quad index stitching");
    if (hasArrivalSort_) arrivalProgram_ = ComputeBackend::submitProgram(kDetailOrder, "split detail order");
    comboPatchProgram_ = ComputeBackend::submitProgram(kPatchCombos, "combo patches");

    if (overdrawPassWanted_) ComputeBackend::submitBlocker();
    return computeProgram_ && (!spritePatches || spritePatchProgram_) &&
        (!hasArrivalSort_ || (arrivalProgram_ && stitchProgram_)) &&
        (!replayTransforms_ || (resetProgram_ && transformProgram_.handle && (!hasAreaPosition || positionProgram_.handle)));
}

bool GpuStaticRenderer::areProgramsReady() const {
    return ComputeBackend::programsReady(
        {computeProgram_, resetProgram_, positionProgram_.handle, transformProgram_.handle,
         spritePatchProgram_, stitchProgram_, arrivalProgram_, comboPatchProgram_, denseColorProgram_},
        overdrawPass_.stats().blockerSprites != 0);
}

bool GpuStaticRenderer::finishComputePrograms() {
    computeProgram_ = ComputeBackend::finishProgram(computeProgram_);
    if (!computeProgram_) return false;
    if (replayTransforms_) {
        resetProgram_ = ComputeBackend::finishProgram(resetProgram_);
        if (!resetProgram_) return false;
        uResetModeLoc_ = ComputeBackend::location(resetProgram_, "u_mode");
        uResetCountLoc_ = ComputeBackend::location(resetProgram_, "u_count");
        uResetClocksLoc_ = ComputeBackend::location(resetProgram_, "u_clocks");
        uResetClockBaseLoc_ = ComputeBackend::location(resetProgram_, "u_clockBase");
        uResetRangesLoc_ = ComputeBackend::location(resetProgram_, "u_ranges");
    }

    const auto prevProgram = ComputeBackend::currentProgram();
    ComputeBackend::useProgram(computeProgram_, false);
    if (const auto loc = ComputeBackend::location(computeProgram_, "u_shaderFlags"); loc >= 0) {
        const std::array<uint32_t, 4> flags{computeShaderFlags_, 0u, 0u, 0u};
        ComputeBackend::setProgramUInt4(computeProgram_, loc, flags.data());
    }
    if (const auto loc = ComputeBackend::location(computeProgram_, "u_enterRotationState"); loc >= 0) {

        ComputeBackend::setProgramUInt4(computeProgram_, loc, enterRotationState_.data());
    }

    const auto bindOptionalLoc = [&](const char* name, bool used, auto&& resetFn) {
        const auto loc = ComputeBackend::location(computeProgram_, name);
        if (loc >= 0 && !used) resetFn(loc);
        return used ? loc : -1;
    };

    uChunkOffsetLoc_ = ComputeBackend::location(computeProgram_, "u_chunkOffset");
    uScreenSizeLoc_ = ComputeBackend::location(computeProgram_, "u_screenSize");
    uViewRectLoc_ = ComputeBackend::location(computeProgram_, "u_viewRect");
    if (cullDeco_) {
        uPotatoClipXLoc_ = ComputeBackend::location(computeProgram_, "u_potatoClipX");
        uPotatoClipYLoc_ = ComputeBackend::location(computeProgram_, "u_potatoClipY");
        uPotatoHalfViewportLoc_ = ComputeBackend::location(computeProgram_, "u_potatoHalfViewport");
    }
    uScreenFlipLoc_ = bindOptionalLoc("u_screenFlip", hasScreenFlip_,
        [](GLint loc) { ComputeBackend::setFloat4(loc, 0.0f, 0.0f, 0.0f, 0.0f); });
    uSectionsLoc_ = ComputeBackend::location(computeProgram_, "u_sections");
    uPreviousSectionsLoc_ = ComputeBackend::location(computeProgram_, "u_previousSections");
    uSectionFactorLoc_ = ComputeBackend::location(computeProgram_, "u_sectionFactor");
    uStockViewLoc_ = ComputeBackend::location(computeProgram_, "u_stockView");
    uGlowBackgroundLoc_ = bindOptionalLoc("u_glowBackground", hasCustomGlow_,
        [](GLint loc) { ComputeBackend::setUInt(loc, 0u); });
    uGlowLightBackgroundLoc_ = bindOptionalLoc("u_glowLightBackground", hasCustomGlow_,
        [](GLint loc) { ComputeBackend::setUInt(loc, 0u); });
    uEnterCameraLoc_ = bindOptionalLoc("u_enterCamera", hasEnter_ || ordinaryEdgeFade_,
        [](GLint loc) { ComputeBackend::setFloat4(loc, 0.0f, 0.0f, 0.0f, 0.0f); });
    uClassicEnterMidYLoc_ = bindOptionalLoc("u_classicEnterMidY", hasClassicEnter_,
        [](GLint loc) { ComputeBackend::setFloat(loc, 0.0f); });
    uStockOffsetLoc_ = ComputeBackend::location(computeProgram_, "u_stockOffset");
    uVisibilityOnlyLoc_ = ComputeBackend::location(computeProgram_, "u_visibilityOnly");
    uAreaFadeStateLoc_ = bindOptionalLoc("u_areaFadeState", hasAreaFadeState_,
        [](GLint loc) { ComputeBackend::setUInt2(loc, 0u, 0u); });
    uRotationStepLoc_ = bindOptionalLoc("u_rotationStep", hasRotatingDecorations_,
        [](GLint loc) { ComputeBackend::setFloat2(loc, 0.0f, 0.0f); });
    uExtrapSubTickSecLoc_ = featherExtrapCompiled_ ? ComputeBackend::location(computeProgram_, "u_extrapSubTickSec") : -1;
    uSyncedClockLoc_ = bindOptionalLoc("u_syncedClock", static_cast<bool>(syncedFramesSsbo_),
        [](GLint loc) { ComputeBackend::setFloat2(loc, 0.0f, 0.0f); });
    uSyncedVisitLoc_ = bindOptionalLoc("u_syncedVisit", static_cast<bool>(syncedFramesSsbo_),
        [](GLint loc) { ComputeBackend::setUInt(loc, 0u); });
    uAudioPulseLoc_ = bindOptionalLoc("u_audioPulse", hasAudioScale_,
        [](GLint loc) { ComputeBackend::setFloat2(loc, 0.0f, 0.0f); });
    uOcclusionTableLoc_ = ComputeBackend::location(computeProgram_, "u_occlusionTable");
    uBlockerCapacityLoc_ = ComputeBackend::location(computeProgram_, "u_blockerCapacity");
    uBlockerRectBaseLoc_ = ComputeBackend::location(computeProgram_, "u_blockerRectBase");
    uBlockerMarginsLoc_ = ComputeBackend::location(computeProgram_, "u_blockerMargins");
    uTightQuadOffsetLoc_ = ComputeBackend::location(computeProgram_, "u_tightQuadOffset");
    uQuadOffsetBaseLoc_ = ComputeBackend::location(computeProgram_, "u_quadOffsetBase");
    if (uTightQuadOffsetLoc_ >= 0) ComputeBackend::setUInt(uTightQuadOffsetLoc_, UINT32_MAX);
    if (uQuadOffsetBaseLoc_ >= 0) ComputeBackend::setUInt(uQuadOffsetBaseLoc_, UINT32_MAX);

    if (replayTransforms_) {
        const auto finishTransform = [](TransformProgram& program, uint32_t shaderFlags) {
            program.handle = ComputeBackend::finishProgram(program.handle);
            if (!program.handle) return false;
            program.firstChunk = ComputeBackend::location(program.handle, "u_firstChunk");
            program.sectionFactor = ComputeBackend::location(program.handle, "u_sectionFactor");
            if (const auto loc = ComputeBackend::location(program.handle, "u_shaderFlags"); loc >= 0) {
                const std::array<uint32_t, 4> flags{shaderFlags, 0u, 0u, 0u};
                ComputeBackend::setProgramUInt4(program.handle, loc, flags.data());
            }
            return true;
        };
        if (positionProgram_.handle && !finishTransform(positionProgram_, positionShaderFlags_)) {
            ComputeBackend::useProgram(prevProgram, false);
            return false;
        }
        if (!finishTransform(transformProgram_, transformShaderFlags_)) {
            ComputeBackend::useProgram(prevProgram, false);
            return false;
        }
    }
    ComputeBackend::useProgram(prevProgram, false);

    if (spritePatchProgram_) {
        spritePatchProgram_ = ComputeBackend::finishProgram(spritePatchProgram_);
        if (!spritePatchProgram_) return false;
        uSpritePatchCount_ = ComputeBackend::location(spritePatchProgram_, "u_count");
    }
    stitchProgram_ = ComputeBackend::finishProgram(stitchProgram_);
    if (hasArrivalSort_) {
        arrivalProgram_ = ComputeBackend::finishProgram(arrivalProgram_);
        if (!arrivalProgram_ || !stitchProgram_) return false;
        uArrivalPass_ = ComputeBackend::location(computeProgram_, "u_arrivalPass");
        uArrivalStart_ = ComputeBackend::location(arrivalProgram_, "u_start");
    }
    comboPatchProgram_ = ComputeBackend::finishProgram(comboPatchProgram_);
    if (denseColorProgram_) {
        denseColorProgram_ = ComputeBackend::finishProgram(denseColorProgram_);
        if (!denseColorProgram_) return false;
        uDenseCountLoc_ = ComputeBackend::location(denseColorProgram_, "u_count");
        uDenseFirstGroupLoc_ = ComputeBackend::location(denseColorProgram_, "u_firstGroup");
    }
    if (overdrawPass_.stats().blockerSprites) {
        if (auto program = ComputeBackend::finishBlocker()) overdrawPass_.enable(program);
    }
    if (comboPatchProgram_) uComboPatchCountLoc_ = ComputeBackend::location(comboPatchProgram_, "u_count");
    return true;
}

}
#endif
