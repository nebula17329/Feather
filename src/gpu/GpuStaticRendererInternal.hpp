#pragma once

#include "GpuStaticRenderer.hpp"

#include <Geode/binding/ColorAction.hpp>
#ifdef FEATHER_MOBILE_REPLAY
#include <Geode/binding/ColorActionSprite.hpp>
#endif
#include <Geode/binding/EffectGameObject.hpp>
#include <Geode/binding/EnterEffectObject.hpp>
#include <Geode/binding/GJEffectManager.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/PlayLayer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace gdopti::gpu {

using namespace geode::prelude;

#ifdef GEODE_IS_WINDOWS

inline bool comboEnabled(const GameObject* rep, bool linkedVisibility) {
    return !rep || (!(rep->m_isGroupDisabled || rep->m_isGroupDisabledTemp) &&
        (!linkedVisibility || rep->m_isActivated));
}

inline uint16_t groupVisitCount(const GroupComboCpuState& combo, int group) {
    if (!combo.repeatedGroups || group <= 0) return 1;
    const auto it = std::ranges::lower_bound(combo.groups, group);
    if (it == combo.groups.end() || *it != group) return 1;
    const auto index = it - combo.groups.begin();
    return static_cast<uint16_t>(1u + ((combo.repeatedGroups >> (4 * index)) & 0xfu));
}

constexpr uint32_t kChunkSize = 128;
constexpr uint32_t kSectionTileSize = 64;
constexpr uint32_t kSectionTileWordBits = 64;
constexpr GLint kSectionsPerBucket = 8;
constexpr GLint kMaxTileBuckets = 32;
constexpr uint32_t kColorPageSlots = 32;
constexpr uint32_t kDenseColorGroupSize = 64;
constexpr uint32_t kDenseColorMinSlots = 128;
constexpr uint32_t kComboPatchSize = 64;
constexpr uint32_t kIndexedQuadLimit = 16384;
constexpr uint32_t kStitchChunks = 128;
constexpr std::array<GLint, 4> kUnboundedSections{
    std::numeric_limits<GLint>::lowest(), std::numeric_limits<GLint>::lowest(),
    std::numeric_limits<GLint>::max(), std::numeric_limits<GLint>::max(),
};
constexpr std::array<GLint, 4> kEmptySections{
    std::numeric_limits<GLint>::max(), std::numeric_limits<GLint>::max(),
    std::numeric_limits<GLint>::lowest(), std::numeric_limits<GLint>::lowest(),
};

constexpr uint64_t sectionTileBit(uint32_t tile) {
    return uint64_t{1} << (tile % kSectionTileWordBits);
}

inline std::array<GLint, 2> sectionTileBucketSpan(const std::array<GLint, 4>& sections) {
    if (sections[0] > sections[2]) return {0, -1};
    if (sections == kUnboundedSections) return {-1, -1};
    const auto first = sections[0] / kSectionsPerBucket;
    const auto last = sections[2] / kSectionsPerBucket;

    if (last - first >= kMaxTileBuckets) return {-1, -1};
    return {first, last};
}
constexpr uint8_t kMoveX = 1u;
constexpr uint8_t kFixedX = 2u;
constexpr uint8_t kPivotScale = 4u;
constexpr uint8_t kFixedScale = 8u;
constexpr uint8_t kRefreshMargin = 16u;
constexpr uint8_t kJournalMovesBounds = 1u;
constexpr uint8_t kJournalRefreshesMargin = 2u;

inline bool movesSectionBounds(TransformOperation op) {

    return op == TransformOperation::Move || op == TransformOperation::RotateAroundPivot ||
        op == TransformOperation::ScaleAroundPivot || op == TransformOperation::SampleAnchorPoseAndPosition ||
        op == TransformOperation::SampleAnchorPosition || op == TransformOperation::FollowPlayerY;
}

inline bool overlapSections(const std::array<GLint, 4>& a, const std::array<GLint, 4>& b) {
    return a[2] >= b[0] && a[0] <= b[2] && a[3] >= b[1] && a[1] <= b[3];
}

template <class T>
void includeBounds(std::array<T, 4>& bounds, const std::array<T, 4>& added) {
    for (size_t axis = 0; axis < 2; ++axis) {
        bounds[axis] = std::min(bounds[axis], added[axis]);
        bounds[axis + 2] = std::max(bounds[axis + 2], added[axis + 2]);
    }
}

inline std::array<GLint, 4> sectionSpan(std::array<double, 4> bounds, const std::array<float, 2>& factors) {
    std::array<GLint, 4> sections;
    constexpr double highest = std::numeric_limits<GLint>::max();
    for (size_t i = 0; i < bounds.size(); ++i) {
        const double value = std::max(bounds[i], 0.0) * factors[i % 2];
        if (!(value >= 0.0 && value <= highest)) return kUnboundedSections;
        sections[i] = static_cast<GLint>(value);
    }
    return sections;
}

inline std::array<GLint, 4> playLayerSections(const PlayLayer& layer) {
    return {layer.m_leftSectionIndex, layer.m_bottomSectionIndex, layer.m_rightSectionIndex, layer.m_topSectionIndex};
}

constexpr uint32_t kStockChunk = 1u << 31;

constexpr uint32_t kPremultipliedChunk = 1u << 31;

constexpr uint32_t kOrderedDetailChunk = 1u << 30;
constexpr uint32_t kAdditiveBlackCullChunk = 1u << 29;
constexpr uint32_t kChunkFlagMask = kPremultipliedChunk | kOrderedDetailChunk | kAdditiveBlackCullChunk;

inline uint32_t chunkFlagsForGroup(const NodeBatchGroup& group, bool shaderLevel) {
    const bool cullAdditiveBlack = !shaderLevel && group.blend.dst == GL_ONE &&
        (group.blend.src == GL_SRC_ALPHA || group.blend.src == GL_ONE);
    return (group.premultipliedAlpha ? kPremultipliedChunk : 0u) |
           (cullAdditiveBlack ? kAdditiveBlackCullChunk : 0u);
}
static_assert(kChunkSize == 4 * 32);
constexpr int kPortalBackObjectId = 38;
constexpr int kKeyholeObjectId = 1276;
constexpr int kTeleportExitObjectId = 749;
constexpr int kAlternateTeleportExitObjectId = 2064;
#endif
constexpr int kShadedDetailChannel = 1012;

static_assert(sizeof(ccV3F_C4B_T2F) == sizeof(GpuVertex));
static_assert(offsetof(ccV3F_C4B_T2F, colors) == offsetof(GpuVertex, rgba));
static_assert(offsetof(ccV3F_C4B_T2F, texCoords) == offsetof(GpuVertex, u));
static_assert(sizeof(ccV3F_C4B_T2F_Quad) == 4 * sizeof(GpuVertex));
static_assert(std::is_trivially_copyable_v<ccV3F_C4B_T2F_Quad>);
static_assert(offsetof(ccV3F_C4B_T2F_Quad, tl) == 0);
static_assert(offsetof(ccV3F_C4B_T2F_Quad, bl) == sizeof(GpuVertex));
static_assert(offsetof(ccV3F_C4B_T2F_Quad, tr) == 2 * sizeof(GpuVertex));
static_assert(offsetof(ccV3F_C4B_T2F_Quad, br) == 3 * sizeof(GpuVertex));

constexpr size_t kColorChannelCount = 1104;
constexpr bool channelAlwaysBlends(int id) {

    return id >= 1005 && id <= 1007;
}

#ifdef FEATHER_MOBILE_REPLAY

inline const ColorActionSprite* replayColorSprite(const GJEffectManager* effects, int id) {
    if (!id || !effects || size_t(id) >= effects->m_colorActionSpriteVector.size()) return nullptr;
    return effects->m_colorActionSpriteVector[id];
}

inline bool replayChannelBlends(int id, const ColorActionSprite* sprite) {
    return channelAlwaysBlends(id) || (sprite && sprite->m_colorAction && sprite->m_colorAction->m_blending);
}
#endif

constexpr size_t kEnterChannelCount = 101;
constexpr size_t kEnterChannelWords = (kEnterChannelCount + 31) / 32;
constexpr int kFirstShaderTrigger = 2904;
constexpr int kLastShaderTrigger = 2925;
constexpr size_t kReplayDensityWindowSections = 10;
constexpr int kOpacityGroupCount = 10000;
constexpr uint32_t kAreaBinding = 8;
constexpr int kEffectVarianceCount = 2000;
constexpr int kLastEffectVarianceOffset = 18;
constexpr std::array kAreaOrder{
    GJAreaActionType::Scale, GJAreaActionType::Rotate, GJAreaActionType::Move,
    GJAreaActionType::Fade, GJAreaActionType::Tint,
};
constexpr uint32_t areaModeBit(GJAreaActionType type) {
    return 1u << static_cast<unsigned>(type);
}
constexpr uint32_t kAreaAxes = areaModeBit(GJAreaActionType::Rotate) | areaModeBit(GJAreaActionType::Scale);
constexpr uint32_t kAreaGeometry = areaModeBit(GJAreaActionType::Move) | kAreaAxes;
#ifdef GEODE_IS_WINDOWS
constexpr uint32_t kComboExtrapScalePivot = 1u << 27u;
constexpr uint32_t kComboExtrapTransform = 1u << 28u;
constexpr uint32_t kComboSampledAffine = 1u << 31u;
constexpr uint32_t kComboSampledActivation = 1u << 30u;

constexpr uint32_t kMirrorSpriteFlips = 3u << 27u;
#ifdef GEODE_IS_WINDOWS
constexpr size_t kPlayLayerMirrorResetOffset = 0x331c;
#endif
constexpr uint32_t kSpriteColorBits = 11;
constexpr uint32_t kSpriteColorMask = (1u << kSpriteColorBits) - 1u;
constexpr uint32_t kSpriteVarianceMask = 2047u << kSpriteColorBits;
constexpr uint32_t kSpriteAudioScale = 1u << 22u;
constexpr uint32_t kSpriteCustomAudioScale = 1u << 23u;

constexpr uint32_t kSpriteCachesGlowOpacity = 1u << 24u;
constexpr uint32_t kSpriteClassicEnter = 1u << 25u;
constexpr uint32_t kSpriteLegacyBlackFade = 1u << 26u;
constexpr uint32_t kSpriteTracksBlackOpacity = 1u << 27u;
constexpr uint32_t kSpriteRetainScaleAxes = 1u << 28u;
constexpr uint32_t kPendingHeldFrame = 1u << 25u;
constexpr uint32_t kOwnKeyframeAxes = 1u << 26u;

constexpr uint32_t kLinkedScaleAxes = kOwnKeyframeAxes;
constexpr uint32_t kSpriteWasActive = 1u << 29u;
constexpr uint32_t kSpriteFlipX = 1u << 30u;
constexpr uint32_t kSpriteFlipY = 1u << 31u;
constexpr uint32_t kSpriteAffineReplay = 1u << 6u;
constexpr unsigned kSpriteBlendShift = 20;

static_assert(kColorChannelCount <= 2048);
constexpr uint32_t kSpriteRebuildOnActivation = 1u << 19u;
constexpr uint32_t kSpriteJournalAreaScale = 1u << 18u;
constexpr uint32_t kSpriteEnterResetsAngle = 1u << 31u;

constexpr uint32_t kSpriteJournalAreaRotate = kSpriteJournalAreaScale | kSpriteEnterResetsAngle;
static_assert(kColorChannelCount <= (1u << (31u - kSpriteBlendShift)));
constexpr uint32_t kSpriteIgnoreMoveX = 1u << 5u;
constexpr uint32_t kSpriteReplayScale = 1u << 10u;
constexpr uint32_t kSpriteIndependentAngles = 1u << 13u;

constexpr int kClassicScaleSettled = 1 << 18;
constexpr uint32_t kEnterRightSide = 1u << 12u;
constexpr uint32_t kEnterLeftSide = 1u << 14u;
static_assert(kColorChannelCount <= kSpriteColorMask + 1);
constexpr uint32_t kEnterBinding = 9;
constexpr uint32_t kSpriteTreeBinding = 10;
constexpr uint32_t kSyncedFrameBinding = 11;
constexpr uint32_t kAnimationStateBinding = 12;
constexpr uint32_t kRandomEnterRootsBinding = 13;
constexpr uint32_t kFixedSpriteColor = 1u << 31u;
constexpr uint32_t kBackgroundGlowColor = 1u << 30u;
constexpr uint32_t kLightBackgroundGlowColor = kBackgroundGlowColor | (1u << 29u);

constexpr uint32_t kScreenSpace = 127u << 16u;
static_assert(kEnterChannelCount < 127);
constexpr uint32_t kEnterAffine = 32768u;
constexpr uint32_t kEnterIgnoreFade = 1u << 23u;
constexpr uint32_t kDetailSprite = 1u << 24u;
constexpr uint32_t kCollapseBottomLeft = 1u << 25u;
constexpr uint32_t kCollapseBottomRight = 1u << 26u;
constexpr uint32_t kCollapseTopRight = 1u << 27u;
constexpr uint32_t kCollapseTopLeft = 1u << 28u;
constexpr uint32_t kExactEdgeFade = 1u << 29u;
constexpr uint32_t kRotatedScale = 1u << 30u;
constexpr uint32_t kAffineChild = 1u << 31u;
constexpr int kGlowParentMode = 5;
constexpr int kGlowZOrder = -1000;
constexpr int kCustomEnterEffect = -15;
constexpr int kRandomEnterTrigger = 55;
constexpr size_t kEnterEasingSampleCount = 101;
constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
constexpr float kOffsetBounds = -1.0f;
constexpr float kOffsetAlignedBounds = -2.0f;
constexpr float kOrientedBounds = -3.0f;
constexpr float kPendingOffsetBounds = -4.0f;
constexpr float kPendingOrientedBounds = -5.0f;
constexpr float kPendingOffsetAlignedBounds = -6.0f;
constexpr float kCenteredRotatingBounds = -7.0f;
constexpr float kCenteredRotatingAlignedBounds = -8.0f;
constexpr float kRotatingDecorationChild = -9.0f;
constexpr float kSyncedAtlasSprite = -10.0f;
constexpr float kRotatingChildWithReplayAxes = -11.0f;
constexpr float kSyncedSpriteWithReplayAxes = -12.0f;
constexpr float kRotatingChildWithFixedBounds = -13.0f;
constexpr float kFixedCustomBounds = -14.0f;

constexpr float kRetainedAreaRect = -15.0f;
constexpr float kInitialCustomBounds = -18.0f;

inline bool usesInlineAnimation(float radius) {
    return radius == kRotatingDecorationChild || radius == kRotatingChildWithFixedBounds ||
        radius == kSyncedAtlasSprite;
}

enum class EnterMode { Move, Rotate, Scale, Fade, Tint };

struct alignas(16) SpriteTreeTransform {
    CCAffineTransform affine;
};
static_assert(sizeof(SpriteTreeTransform) == 32);

struct alignas(16) SyncedAtlasFrame {
    std::array<float, 4> rect;
    std::array<float, 8> uv;
};
static_assert(sizeof(SyncedAtlasFrame) == 48);

inline bool channelBlends(GJEffectManager& effects, int id) {

    return channelAlwaysBlends(id) || effects.shouldBlend(id);
}

inline const ColorActionSprite* findColorSprite(const GJEffectManager& effects, int id) {
    const auto index = static_cast<size_t>(std::clamp(id, 0, 1101));
    const auto& sprites = effects.m_colorActionSpriteVector;
    return index < sprites.size() ? sprites[index] : nullptr;
}

inline ccColor3B activeChannelColor(const GJEffectManager& effects, int id) {
    if (id == 1010) return ccBLACK;
    if (id != 0 && id != 1011) {
        if (const auto* sprite = findColorSprite(effects, id)) return sprite->m_color;
    }
    return ccWHITE;
}

inline bool batchCommitsTransform(const CCNode& node) {
    return (node.m_bTransformDirty || node.m_bPositionDirty) && node.m_bVisible;
}

inline CCAffineTransform committedBatchTransform(CCNode& node) {
    return batchCommitsTransform(node) ? node.nodeToParentTransform() : node.m_sTransform;
}

inline uint32_t packColor(const ccColor3B& rgb) {
    return rgb.r | (static_cast<uint32_t>(rgb.g) << 8u) | (static_cast<uint32_t>(rgb.b) << 16u);
}

inline void updateComboPosition(const GroupComboCpuState& src, GroupComboGpuState& dst) {
    const double m00 = src.rep && !src.hasRotated ? 1.0 : src.m00;
    const double m01 = src.rep && !src.hasRotated ? 0.0 : src.m01;
    const double m10 = src.rep && !src.hasRotated ? 0.0 : src.m10;
    const double m11 = src.rep && !src.hasRotated ? 1.0 : src.m11;
    dst.posMat[0] = static_cast<float>(m00);
    dst.posMat[1] = static_cast<float>(m10);
    dst.posMat[2] = static_cast<float>(m01);
    dst.posMat[3] = static_cast<float>(m11);
    dst.posOffset[0] = static_cast<float>(src.rep
        ? src.rep->m_positionX - (m00 * src.repStartX + m01 * src.repStartY) : src.tx);
    dst.posOffset[1] = static_cast<float>(src.rep
        ? src.rep->m_positionY - (m10 * src.repStartX + m11 * src.repStartY) : src.ty);
}

inline int effectTargetIndex(const GJBaseGameLayer* layer, const EffectGameObject& effect, int group) {

    const int options = 100 + 10 * effect.m_ignoreGroupParent + effect.m_ignoreLinkedObjects;
    const auto route = layer->m_targetGroups.find(options * 1'000'000 + group);
    return route == layer->m_targetGroups.end() ? 0 : route->second.first;
}

inline int effectTargetIndex(const GJBaseGameLayer* layer, const EffectGameObject& effect) {
    return effectTargetIndex(layer, effect, effect.m_targetGroupID);
}

inline bool GpuStaticRenderer::isPromotedRoot(const CCNode* root) const {
    if (!root) return false;
    const auto index = root->m_uID - firstPromotedRootId_;
    if (index < promotedRootsById_.size() && promotedRootsById_[index] == root) return true;
    return !promotedRootOverflow_.empty() && std::ranges::binary_search(promotedRootOverflow_, root, std::less<>{});
}

inline uint64_t atlasOrderKey(int zOrder, uint32_t arrival) {
    return (uint64_t{static_cast<uint32_t>(zOrder) ^ 0x80000000u} << 32) | arrival;
}

inline bool steppedAreaGeometry(const EnterEffectObject& effect) {
    return effect.m_objectID >= 3006 && effect.m_objectID <= 3008 && effect.m_length == 0 &&
        effect.m_lengthVariance == 0 && effect.m_easingInType == EasingType::None &&
        (effect.m_directionType != 0 || effect.m_objectID == 3006);
}

inline bool separateAreaEasing(const EnterEffectObject& effect) {
    return effect.m_easeOutEnabled && (effect.m_easingInType != effect.m_easingOutType ||
        effect.m_easingInRate != effect.m_easingOutRate);
}

inline bool supportsArea(const EnterEffectObject& effect) {
    const auto length = std::abs(static_cast<int64_t>(effect.m_length));
    const auto variance = std::abs(static_cast<int64_t>(effect.m_lengthVariance));

    if (length + variance > (1 << 24) || !std::isfinite(effect.m_deadzone) || effect.m_deadzone > 1.0f ||
        effect.m_directionType < 0 || effect.m_directionType > 2 ||
        !std::isfinite(effect.m_modFront) || !std::isfinite(effect.m_modBack)) return false;
    if (effect.m_objectID <= 3008) {
        if (!std::isfinite(effect.m_easingInRate)) return false;

        if (separateAreaEasing(effect) && (effect.m_isMultiTriggered ||
            !std::isfinite(effect.m_easingOutRate))) return false;
    }
    switch (effect.m_objectID) {
        case 3006:
            return true;
        case 3007:
            return std::isfinite(effect.m_areaRotation) && std::isfinite(effect.m_areaRotationVariance);
        case 3008:
            return std::isfinite(effect.m_areaScaleX) && std::isfinite(effect.m_areaScaleY) &&
                std::isfinite(effect.m_areaScaleXVariance) && std::isfinite(effect.m_areaScaleYVariance);
        case 3009:
            return effect.m_specialTarget >= -3 && std::isfinite(effect.m_toOpacity) &&
                std::isfinite(effect.m_fromOpacity);
        case 3010:

            return effect.m_hsvEnabled
                ? std::abs(effect.m_hsvValue.h) <= float(1 << 24) &&
                    std::isfinite(effect.m_hsvValue.s) && std::isfinite(effect.m_hsvValue.v)

                : std::isfinite(effect.m_areaTint);
        default:
            return false;
    }
}

inline void restoreRemovedSlot(GameObject** items, int slot, int size, int GameObject::* index) {
    if (!items || slot < 0 || slot >= size) return;
    auto* moved = items[slot];
    for (int k = slot; k + 1 < size; ++k) {
        items[k] = items[k + 1];
        if (items[k]) items[k]->*index = k;
    }
    items[size - 1] = moved;
    if (moved) moved->*index = size - 1;
}

inline void detachPromotedDecoration(PlayLayer* layer, GameObject* obj) {
    if (obj->m_isActivated) obj->deactivateObject(true);
    const int x = obj->m_outerSectionIndex;
    const int y = obj->m_middleSectionIndex;
    const int mainSlot = obj->m_someOtherIndex;
    const int secondarySlot = obj->m_innerSectionIndex;
    layer->removeObjectFromSection(obj);
    obj->m_outerSectionIndex = -1;
    if (x < 0 || y < 0) return;
    using Cell = std::vector<GameObject*>;
    using Column = std::vector<Cell*>;
    const auto restoreCell = [&](const auto& columns, const std::vector<std::vector<int>*>& sizes, int slot,
                                 int GameObject::* index) {
        if (static_cast<size_t>(x) >= columns.size() || static_cast<size_t>(x) >= sizes.size()) return;
        auto* column = reinterpret_cast<Column*>(columns[x]);
        auto* counts = sizes[x];
        if (!column || !counts || static_cast<size_t>(y) >= column->size() || static_cast<size_t>(y) >= counts->size())
            return;
        if (auto* cell = (*column)[y]) restoreRemovedSlot(cell->data(), slot, (*counts)[y], index);
    };
    restoreCell(layer->m_sections, layer->m_sectionSizes, mainSlot, &GameObject::m_someOtherIndex);
    constexpr int kCollisionBlockObjectId = 1816;
    const bool collisionBlock = obj->m_objectID == kCollisionBlockObjectId;
    if (!collisionBlock && obj->m_objectType == GameObjectType::Decoration) return;
    if (obj->m_hasExtendedCollision) {
        auto& flat = collisionBlock ? layer->m_calcCollisionBlockObjects : layer->m_calcNonEffectObjects;
        const int size = collisionBlock ? layer->m_calcCollisionBlockObjectsSize : layer->m_calcNonEffectObjectsSize;
        if (static_cast<size_t>(size) <= flat.size())
            restoreRemovedSlot(flat.data(), secondarySlot, size, &GameObject::m_innerSectionIndex);
    } else if (collisionBlock) {
        restoreCell(layer->m_collisionBlockSections, layer->m_collisionBlockSectionSizes, secondarySlot,
                    &GameObject::m_innerSectionIndex);
    } else {
        restoreCell(layer->m_nonEffectObjects, layer->m_nonEffectObjectsSizes, secondarySlot,
                    &GameObject::m_innerSectionIndex);
    }
}

inline void removePromotedFromGroup(CCArray* group, const auto& promoted) {
    if (!group || !group->data) return;
    unsigned int write = 0;
    auto** items = reinterpret_cast<GameObject**>(group->data->arr);
    for (unsigned int read = 0; read < group->data->num; ++read) {
        auto* obj = items[read];
        if (obj && promoted.contains(obj)) obj->release();
        else items[write++] = obj;
    }
    group->data->num = write;
}

GLuint submitDenseColorProgram();
#endif

}
