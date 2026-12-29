#include "AreaOptimization.hpp"
#include "SectionMath.hpp"
#include "gpu/GpuStaticRenderer.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/ColorActionSprite.hpp>
#include <Geode/binding/EnterEffectInstance.hpp>
#include <Geode/binding/EnterEffectObject.hpp>
#include <Geode/binding/GJEffectManager.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/GameToolbox.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>

#include <xmmintrin.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>

using namespace geode::prelude;

namespace {
constexpr uintptr_t progressOffset = 0x3307e0;
constexpr size_t progressSize = 0xb6;
constexpr uint64_t stockProgressHash = 0x175b7bbb0e7031f9ull;
constexpr uintptr_t transformAreaBodyOffset = 0x332387;
constexpr size_t transformAreaBodySize = 0x633;
constexpr uint64_t stockTransformAreaBodyHash = 0x5ba93be9ba4eceeaull;
constexpr uintptr_t getRealPositionOffset = 0x294cd0;
constexpr size_t getRealPositionSize = 0x33;
constexpr uint64_t stockGetRealPositionHash = 0xb79a3f6665a43574ull;

Patch* progressPatch = nullptr;
bool optEnabled = false;
bool verifiedRotateArea = false;
uintptr_t cocosBase = 0;
bool directEnabled = false;
uintptr_t gameObjectGetRealPosAddr = 0;

uint64_t fnv1a(const uint8_t* data, size_t size) {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto byte : std::span(data, size)) hash = (hash ^ byte) * 0x100000001b3ull;
    return hash;
}

bool stockBody(uintptr_t offset, size_t size, uint64_t expected) {
    return fnv1a(reinterpret_cast<const uint8_t*>(base::get() + offset), size) == expected;
}

bool verifiedGeometry() {
    static const bool verified =
        stockBody(0x330b00, 0x94, 0x7e900f672011e2d2ull) &&
        stockBody(0x3308a0, 0x254, 0x0d03d3ebbd471cfbull) &&
        stockBody(0x330ba0, 0x117, 0xa2c672af34d1ccd5ull) &&
        stockBody(0x333700, 0xe1, 0x8a9099f5abb7f8b9ull);
    return verified;
}

bool verifiedDirectLoops() {
    static const bool verified = verifiedGeometry() &&
        stockBody(0x330cc0, 0x1e1, 0x1668eb5b4cb1102bull) &&
        stockBody(0x330eb0, 0x17b, 0x9541dc4ee2d95307ull) &&
        stockBody(0x331e85, 0x4d8, 0x68cfdf780cbeaddfull) &&
        stockBody(0x3329f0, 0x34e, 0x5f4896018864bde9ull) &&
        stockBody(0x333145, 0x5b7, 0x59d213c7bb7c3b71ull) &&
        stockBody(0x333813, 0xa05, 0x1bacb9f9cae01ce6ull);
    return verified;
}

float areaProgress(float distance, int length, float deadzone) {
    const auto zero = _mm_setzero_ps();
    const auto one = _mm_set_ss(1.0f);
    auto progress = _mm_div_ss(_mm_set_ss(distance), _mm_cvtsi32_ss(zero, length));
    if (deadzone != 0.0f) {
        const auto edge = _mm_set_ss(deadzone);

        progress = _mm_div_ss(_mm_sub_ss(progress, edge), _mm_sub_ss(one, edge));
    }

    return _mm_cvtss_f32(_mm_min_ss(one, _mm_max_ss(zero, progress)));
}

Patch* installProgress() {
    auto* address = reinterpret_cast<uint8_t*>(base::get() + progressOffset);
    if (fnv1a(address, progressSize) != stockProgressHash) {
        log::warn("Area progress optimization requires the stock GD 2.2091 function");
        return nullptr;
    }

    std::array<uint8_t, 12> jump{0x48, 0xb8};
    const auto target = reinterpret_cast<uintptr_t>(&areaProgress);
    std::memcpy(jump.data() + 2, &target, sizeof(target));
    jump[10] = 0xff;
    jump[11] = 0xe0;
    auto result = Mod::get()->patch(address, std::span<const uint8_t>(jump));
    if (result.isErr()) {
        log::warn("Could not install Area progress optimization: {}", result.unwrapErr());
        return nullptr;
    }
    return result.unwrap();
}

void refreshProgress() {
    const bool enabled = Mod::get()->getSettingValue<bool>("enabled");
    if (enabled && !progressPatch) {
        static auto* installed = installProgress();
        progressPatch = installed;
    }
    if (progressPatch && progressPatch->isEnabled() != enabled) {
        if (auto result = progressPatch->toggle(enabled); result.isErr()) {
            log::warn("Could not toggle Area progress optimization: {}", result.unwrapErr());
        }
    }
    if (!enabled) {
        directEnabled = optEnabled = false;
        return;
    }
    cocosBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"libcocos2d.dll"));
    optEnabled = cocosBase && verifiedGeometry() &&
        stockBody(transformAreaBodyOffset, transformAreaBodySize, stockTransformAreaBodyHash) &&
        stockBody(getRealPositionOffset, getRealPositionSize, stockGetRealPositionHash);
    if (optEnabled) gameObjectGetRealPosAddr = base::get() + getRealPositionOffset;
    const auto cocosBody = [](uintptr_t offset, size_t size, uint64_t expected) {
        return fnv1a(reinterpret_cast<const uint8_t*>(cocosBase + offset), size) == expected;
    };
    verifiedRotateArea = optEnabled && stockBody(0x332d6d, 0x3a4, 0xaa0ac4c333f3aac0ull) &&
        cocosBody(0x3880, 0x468, 0x32d4a559d98e71b8ull) &&
        cocosBody(0x4e60, 0x1a, 0x9e334b49abde79b2ull) &&
        cocosBody(0x6190, 0xbc, 0xaf414004514e34f6ull);
    directEnabled = optEnabled && progressPatch && progressPatch->isEnabled() && verifiedDirectLoops();
    if (!directEnabled || !verifiedRotateArea) log::warn("Using native Area fallback for unverified GD code");
}

#pragma clang fp contract(off)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(GJBaseGameLayer, m_areaTransformNode2) == 0x900);
static_assert(offsetof(GJBaseGameLayer, m_objectLayer) == 0x10c8);
static_assert(offsetof(GJBaseGameLayer, m_varianceValues) == 0x11ac);
static_assert(offsetof(GJBaseGameLayer, m_sectionXFactor) == 0x37a0);
static_assert(offsetof(GJBaseGameLayer, m_gameState) + offsetof(GJGameState, m_commandIndex) == 0x3e0);
static_assert(offsetof(GJBaseGameLayer, m_areaObjects) == 0xe48);
static_assert(offsetof(GJBaseGameLayer, m_areaObjectsCount) == 0xf04);
static_assert(offsetof(GJBaseGameLayer, m_areaObjectsIndex) == 0xf18);
static_assert(offsetof(GameObject, m_unk4C8) == 0x4e0);

static_assert(offsetof(GameObject, m_unk508) == 0x520);
static_assert(offsetof(GameObject, m_rotationXOffset) == 0x2a8 && offsetof(GameObject, m_unk2B0) == 0x2b4);
static_assert(offsetof(GameObject, m_startRotationX) == 0x3d4 && offsetof(GameObject, m_scaleX) == 0x488);
static_assert(offsetof(GameObject, m_positionX) == 0x3b8 && offsetof(GameObject, m_varianceIndex) == 0x3f4);
static_assert(offsetof(GameObject, m_canRotateFree) == 0x36c);
static_assert(offsetof(GameObject, m_shouldUseOuterOb) == 0x2e8);
static_assert(offsetof(EnterEffectObject, m_directionType) == 0x7c0);
static_assert(offsetof(EnterEffectObject, m_inbound) == 0x7ec);
static_assert(offsetof(EnterEffectObject, m_dontEditAreaParent) == 0x7f5);
static_assert(offsetof(EnterEffectInstance, m_rotation) == 0x68);
static_assert(offsetof(ColorActionSprite, m_copyColor) == 0x147);
static_assert(offsetof(GameObject, m_unk2BC) == 0x2c0);
static_assert(offsetof(GameObject, m_unk2C0) == 0x2c4);
static_assert(offsetof(EnterEffectObject, m_pulseMainOnly) == 0x671);
static_assert(offsetof(EnterEffectObject, m_pulseDetailOnly) == 0x672);
#pragma clang diagnostic pop

struct SectionGrid {
    GJBaseGameLayer* layer;
    gdopti::SectionFactors factors;
    int step;

    explicit SectionGrid(GJBaseGameLayer* owner)
      : layer(owner), factors{owner->m_sectionXFactor, owner->m_sectionYFactor},
        step(static_cast<int>(owner->m_gameState.m_commandIndex)) {}

    bool reset(GameObject* obj) const {
        if (obj->m_unk4C8 >= step) return false;

        const int slot = layer->m_areaObjectsCount;
        if (slot >= layer->m_areaObjectsIndex) return layer->resetAreaObjectValues(obj, true);
        layer->updateAreaObjectLastValues(obj);
        const bool moved = obj->m_positionXOffset != 0.0f || obj->m_positionYOffset != 0.0f;
        if (obj->m_positionXOffset != 0.0f) {
            obj->m_positionX -= double(obj->m_positionXOffset);
            obj->m_positionXOffset = 0.0f;
        }
        if (obj->m_positionYOffset != 0.0f) {
            obj->m_positionY -= double(obj->m_positionYOffset);
            obj->m_positionYOffset = 0.0f;
        }
        if (moved) obj->m_isUnmodifiedPosDirty = true;
        if (obj->m_unk2BC != 0.0f || obj->m_unk2C0 != 0.0f) {
            obj->m_scaleXOffset -= obj->m_unk2BC;
            obj->m_scaleX -= obj->m_unk2BC;
            obj->m_scaleYOffset -= obj->m_unk2C0;
            obj->m_scaleY -= obj->m_unk2C0;
            obj->m_unk2BC = obj->m_unk2C0 = 0.0f;
        }
        if (obj->m_unk2A8 != 0.0f || obj->m_unk2B0 != 0.0f) {
            obj->m_rotationXOffset -= obj->m_unk2A8;
            obj->m_rotationYOffset -= obj->m_unk2B0;
            obj->m_unk2A8 = obj->m_unk2B0 = 0.0f;
        }
        obj->m_unk4C8 = step;
        layer->m_areaObjects[slot] = obj;
        layer->m_areaObjectsCount = slot + 1;
        return moved;
    }

    void update(GameObject* obj) const {
        if (factors.changed(obj->m_positionX, obj->m_positionY,
                            obj->m_outerSectionIndex, obj->m_middleSectionIndex)) {
            layer->updateObjectSection(obj);
        }
    }
};

struct Position { float x, y; };

Position realPosition(GameObject* obj) {
    const auto* vtable = *reinterpret_cast<const uintptr_t* const*>(obj);
    if (vtable[0x4b8 / sizeof(uintptr_t)] == gameObjectGetRealPosAddr)
        return {float(obj->m_positionX), float(obj->m_positionY)};
    const auto pos = obj->getRealPosition();
    return {pos.x, pos.y};
}

bool applyMove(GameObject* obj, float dx, float dy) {
    if (dx == 0.0f && dy == 0.0f) return false;
    if (dy != 0.0f) {
        obj->m_positionYOffset = dy + obj->m_positionYOffset;
        obj->m_positionY = double(dy) + obj->m_positionY;
    }
    obj->m_isObjectPosDirty = obj->m_isUnmodifiedPosDirty = true;
    obj->m_isObjectRectDirty = obj->m_isOrientedBoxDirty = true;
    if (dx != 0.0f && !obj->m_tempOffsetXRelated) {
        obj->m_positionXOffset = dx + obj->m_positionXOffset;
        obj->m_positionX = double(dx) + obj->m_positionX;
    }
    return true;
}

void applyRotation(GameObject* obj, float x, float y, bool reset, bool direct) {
    auto* offsets = &obj->m_rotationXOffset;
    _mm_storeu_ps(offsets, _mm_add_ps(_mm_loadu_ps(offsets), _mm_setr_ps(x, x, y, y)));
    if (reset) obj->setRRotation(0.0f);
    if (int(obj->m_objectType) == 7) return;
    if (direct) obj->m_isObjectRectDirty = obj->m_isOrientedBoxDirty = true;
    if (!obj->m_shouldUseOuterOb) {
        obj->m_shouldUseOuterOb = true;
        obj->updateOrientedBox();
        obj->getObjectRect();
    }
}

void applyScale(GameObject* obj, float dx, float dy, bool reset) {
    if (dx == 0.0f && dy == 0.0f) return;
    obj->m_isDirty = obj->m_isObjectRectDirty = true;
    obj->m_scaleX += dx;
    obj->m_scaleY += dy;
    obj->m_scaleXOffset = dx + obj->m_scaleXOffset;
    obj->m_scaleYOffset = dy + obj->m_scaleYOffset;
    obj->m_unk2BC = dx + obj->m_unk2BC;
    obj->m_unk2C0 = dy + obj->m_unk2C0;
    if (reset) obj->setRScale(1.0f);
}

bool fastRotateAreaObjects(GJBaseGameLayer* layer, GameObject* origin, CCArray* targets, float angle, bool reset) {
    auto* parent = layer->m_areaTransformNode;
    auto* child = layer->m_areaTransformNode2;
    if (!origin || !parent || !child || child->m_bAdditionalTransformDirty ||
        child->getAnchorPointInPoints().x != 0.0f || child->getAnchorPointInPoints().y != 0.0f) return false;
    const auto* vtable = *reinterpret_cast<const uintptr_t* const*>(child);
    if (vtable[0xb8 / sizeof(uintptr_t)] != cocosBase + 0x4e60 ||
        vtable[0x318 / sizeof(uintptr_t)] != cocosBase + 0x3880) return false;

    if (layer->resetAreaObjectValues(origin, true) &&
        gdopti::SectionFactors{layer->m_sectionXFactor, layer->m_sectionYFactor}.valid(
            origin->m_positionX, origin->m_positionY)) layer->updateObjectSection(origin);
    const auto pivot = origin->getRealPosition();
    parent->setPosition(pivot);
    parent->setScaleX(1.0f);
    parent->setScaleY(1.0f);
    parent->setSkewX(0.0f);
    parent->setSkewY(0.0f);
    parent->setRotation(angle);
    child->retain();
    child->removeFromParentAndCleanup(false);
    parent->addChild(child);
    child->release();
    const auto affine = parent->nodeToWorldTransform();
    child->setScaleX(1.0f);
    child->setScaleY(1.0f);
    child->setSkewX(0.0f);
    child->setSkewY(0.0f);
    child->setRotation(0.0f);

    const SectionGrid grid(layer);
    auto* data = targets ? targets->data : nullptr;
    const unsigned count = data ? data->num : 0;
    auto** entries = data ? data->arr : nullptr;
    for (unsigned i = 0; i < count; ++i) {
        auto* obj = static_cast<GameObject*>(entries[i]);
        if (!obj) break;
        if (i + 8 < count && entries[i + 8]) {
            auto* next = static_cast<GameObject*>(entries[i + 8]);
            __builtin_prefetch(&next->m_positionXOffset);
            __builtin_prefetch(&next->m_positionX);
            __builtin_prefetch(&next->m_unk4C8);
            __builtin_prefetch(&next->m_unk508);
        }
        if (obj->m_unk508) continue;
        const bool restored = grid.reset(obj);
        obj->m_isDirty = true;
        const auto pos = realPosition(obj);
        const float x = pos.x - pivot.x;
        const float y = pos.y - pivot.y;

        auto& local = child->m_sTransform;
        if (child->m_bTransformDirty) {
            child->setPosition({x, y});
            child->nodeToParentTransform();
        } else {
            local.tx = (x - child->m_fTransformX) + local.tx;
            local.ty = (y - child->m_fTransformY) + local.ty;
            child->m_obPosition.x = child->m_fTransformX = x;
            child->m_obPosition.y = child->m_fTransformY = y;
            child->m_bPositionDirty = false;
            child->m_bInverseDirty = true;
        }

        const float dx = ((local.ty * affine.c + local.tx * affine.a) + affine.tx) - pos.x;
        const float dy = ((local.ty * affine.d + local.tx * affine.b) + affine.ty) - pos.y;
        if (applyMove(obj, dx, dy)) grid.update(obj);
        if (angle != 0.0f && obj->m_canRotateFree) applyRotation(obj, angle, angle, reset, false);
        if (restored) grid.update(obj);
    }
    layer->updateDisabledObjectsLastPos(targets);
    return true;
}

bool fastTransformAreaObjects(
    GJBaseGameLayer* layer,
    GameObject* origin,
    CCArray* targets,
    float scaleX,
    float scaleY,
    bool reset
) {
    auto* childNode = layer->m_areaTransformNode2;
    auto* parentNode = layer->m_areaTransformNode;
    if (!origin || !parentNode || !childNode || childNode->getSkewX() != 0.0f || childNode->getSkewY() != 0.0f ||
        childNode->getAnchorPointInPoints().x != 0.0f || childNode->getAnchorPointInPoints().y != 0.0f) {
        return false;
    }

    if (layer->resetAreaObjectValues(origin, true) &&
        gdopti::SectionFactors{layer->m_sectionXFactor, layer->m_sectionYFactor}.valid(
            origin->m_positionX, origin->m_positionY)) layer->updateObjectSection(origin);
    const CCPoint originPos = origin->getRealPosition();

    parentNode->setPosition(originPos);
    parentNode->setScaleX(scaleX);
    parentNode->setScaleY(scaleY);
    parentNode->setSkewX(0.0f);
    parentNode->setSkewY(0.0f);
    parentNode->setRotation(0.0f);
    const CCAffineTransform parent = parentNode->nodeToWorldTransform();

    if (targets && targets->data && targets->data->num > 0) {
        const unsigned int count = targets->data->num;
        auto** arr = reinterpret_cast<GameObject**>(targets->data->arr);

        const SectionGrid grid(layer);

        const float pa = parent.a;
        const float pb = parent.b;
        const float pc = parent.c;
        const float pd = parent.d;
        const float ptx = parent.tx;
        const float pty = parent.ty;
        const bool posDiagParent = (pb == 0.0f && pc == 0.0f && pa > 0.0f && pd > 0.0f);
        constexpr float deg2rad = 0.01745329238474369f;
        const float rad2deg = std::bit_cast<float>(0x42652ee1u);

        bool cached = false;
        __m128i last{};
        float cachedSX{}, cachedSY{}, cachedDX{}, cachedDY{};
        for (unsigned int i = 0; i < count; ++i) {
            GameObject* obj = arr[i];
            if (!obj) break;

            if (i + 8 < count && arr[i + 8]) {
                const auto* pf = reinterpret_cast<const char*>(arr[i + 8]);
                _mm_prefetch(pf + 0x2a0, _MM_HINT_T0);
                _mm_prefetch(pf + 0x3b0, _MM_HINT_T0);
                _mm_prefetch(pf + 0x480, _MM_HINT_T0);
                _mm_prefetch(pf + 0x4e0, _MM_HINT_T0);
            }

            if (obj->m_unk508) continue;
            const bool didReset = grid.reset(obj);
            obj->m_isDirty = true;
            const auto [baseX, baseY] = realPosition(obj);

            const float lx = baseX - originPos.x;
            const float ly = baseY - originPos.y;
            const float sx = obj->m_scaleX;
            const float sy = obj->m_scaleY;
            const float rx = obj->m_startRotationX + obj->m_rotationXOffset;
            const float ry = obj->m_startRotationY + obj->m_rotationYOffset;

            float ma, mb, mc, md, mtx, mty;
            float newSX, newSY, dRotX, dRotY;
            const bool zeroRot = (rx == 0.0f && ry == 0.0f);
            bool fastPosDiag = false;
            if (zeroRot && posDiagParent && sx > 0.0f && sy > 0.0f) {
                ma = sx * pa;
                md = sy * pd;
                if (ma >= 1e-18f && ma <= 1e18f && md >= 1e-18f && md <= 1e18f) {
                    mtx = (lx * pa) + ptx;
                    mty = (ly * pd) + pty;
                    newSX = ma;
                    newSY = md;
                    dRotX = 0.0f;
                    dRotY = 0.0f;
                    fastPosDiag = true;
                }
            }
            if (!fastPosDiag) {
                mtx = (lx * pa + ly * pc) + ptx;
                mty = (lx * pb + ly * pd) + pty;
                const auto key = _mm_castps_si128(_mm_setr_ps(sx, sy, rx, ry));
                if (cached && _mm_movemask_epi8(_mm_cmpeq_epi32(key, last)) == 0xffff) {
                    newSX = cachedSX;
                    newSY = cachedSY;
                    dRotX = cachedDX;
                    dRotY = cachedDY;
                } else {
                    last = key;
                    cached = true;
                    float ca, cb, cc, cd;
                    if (zeroRot) {
                        ca = sx;
                        cb = sx * 0.0f;
                        cc = sy * (-0.0f);
                        cd = sy;
                    } else if (rx == ry) {
                        const float rad = -(rx * deg2rad);
                        const float c = std::cosf(rad);
                        const float s = std::sinf(rad);
                        ca = sx * c;
                        cb = sx * s;
                        cc = -(sy * s);
                        cd = sy * c;
                    } else {
                        const float radX = -(rx * deg2rad);
                        const float radY = -(ry * deg2rad);
                        const float cx = std::cosf(radX);
                        const float sxr = std::sinf(radX);
                        const float cy = std::cosf(radY);
                        const float syr = std::sinf(radY);
                        ca = sx * cy;
                        cb = sx * syr;
                        cc = -(sy * sxr);
                        cd = sy * cx;
                    }
                    ma = ca * pa + cb * pc;
                    mb = ca * pb + cb * pd;
                    mc = cc * pa + cd * pc;
                    md = cc * pb + cd * pd;
                    newSX = std::sqrtf(ma * ma + mb * mb);
                    newSY = std::sqrtf(mc * mc + md * md);
                    dRotX = -(std::atan2f(md, mc) * rad2deg - 90.0f) - rx;
                    dRotY = -(std::atan2f(mb, ma) * rad2deg) - ry;
                    cachedSX = newSX;
                    cachedSY = newSY;
                    cachedDX = dRotX;
                    cachedDY = dRotY;
                }
            }

            const bool moved = applyMove(obj, mtx - baseX, mty - baseY);

            if (dRotX != 0.0f || dRotY != 0.0f) applyRotation(obj, dRotX, dRotY, reset, false);
            applyScale(obj, newSX - obj->m_scaleX, newSY - obj->m_scaleY, reset);

            if (moved || didReset) grid.update(obj);
        }
    }

    layer->updateDisabledObjectsLastPos(targets);
    return true;
}

struct AreaSample {
    float progress;
    bool show;
};

struct Variance {
    GJBaseGameLayer* layer;
    int index;
    float operator[](int offset) const { return layer->m_varianceValues[index + offset]; }
};

float varied(float variance, Variance stream, int offset) {
    return variance == 0.0f ? 0.0f : variance * stream[offset];
}

#pragma clang fp contract(off)
AreaSample sampleArea(const EnterEffectInstance& effect, GameObject* obj, const CCPoint& center,
                      Variance stream) {
    const auto& trigger = *effect.m_gameObject;
    const auto p = realPosition(obj);
    const float offset = varied(effect.m_offsetVariance, stream, 1);
    const int direction = trigger.m_directionType;
    float distance;
    bool show;
    if (direction == 1 || direction == 2) {
        const float value = direction == 1 ? p.x : p.y;
        const float origin = direction == 1 ? center.x : center.y;
        const float delta = (value - origin) + offset;
        distance = delta * (delta < 0 ? effect.m_modFront : effect.m_modBack);
        show = effect.m_reversed ? origin >= value : value >= origin;
    } else {
        const float x = p.x - (offset + center.x);
        const float y = p.y - (varied(effect.m_offsetYVariance, stream, 2) + center.y);
        distance = std::sqrtf(y * y + x * x);

        show = effect.m_reversed ? center.x >= p.x : p.y >= center.x;
    }
    const float length = varied(effect.m_lengthVariance, stream, 0) + effect.m_length;
    const auto progress = areaProgress(distance, _mm_cvttss_si32(_mm_set_ss(length)), effect.m_deadzone);
    return {trigger.m_inbound ? 1.0f - progress : progress, show};
}

float ease(GJBaseGameLayer* layer, EnterEffectInstance& effect, GameObject* obj, AreaSample sample, int index) {
    const auto& trigger = *effect.m_gameObject;

    const int buffer = trigger.m_easingInBuffer;
    if (trigger.m_easeOutEnabled || buffer == -2)
        return layer->getEasedAreaValue(obj, &effect, sample.progress, sample.show, index);
    if (buffer == -1) return sample.progress;
    const int bin = int(sample.progress * 100.0f);
    const auto* table = layer->m_enterEasingValues.data() + buffer + bin;
    const float fraction = sample.progress - float(bin) * 0.01f;
    return ((fraction * (table[1] - table[0])) * 100.0f) + table[0];
}

struct MoveDirection {
    float fade;
    float invFade;
    float lastAngle = 0;
    Position direction{};
    bool cached = false;

    Position resolve(EnterEffectInstance& effect, const CCPoint& center, Variance stream,
                     GameObject* obj, float& distance) {
        const auto& trigger = *effect.m_gameObject;
        if (trigger.m_relative) {
            const auto pos = realPosition(obj);
            const float x = pos.x - center.x;
            const float y = pos.y - center.y;
            const float length = std::sqrtf(x * x + y * y);
            if (length < fade) distance *= length * invFade;
            if (length > 0.0f) return {x / length, y / length};
            return {x, y};
        }
        if (trigger.m_startAngle) return {trigger.m_anglePosition.x, trigger.m_anglePosition.y};
        const float degrees = stream[11] * effect.m_moveAngleVariance + effect.m_moveAngle;
        const float angle = (degrees - 90.0f) * 0.01745329238474369f;
        if (!cached || std::bit_cast<unsigned>(angle) != std::bit_cast<unsigned>(lastAngle)) {
            const auto unit = ccpForAngle(angle);
            direction = {unit.x, unit.y};
            lastAngle = angle;
            cached = true;
        }
        return direction;
    }
};

template<GJAreaActionType type, bool linked = false>
void processGeometry(GJBaseGameLayer* layer, CCArray* group, EnterEffectInstance& effect, const CCPoint& center,
                     gdopti::AreaRange range, int start, bool reset,
                     gdopti::gpu::GpuStaticRenderer* renderer = nullptr) {
    const auto& trigger = *effect.m_gameObject;
    const unsigned count = group->data->num;
    auto** entries = group->data->arr;
    const SectionGrid grid(layer);
    MoveDirection move{};
    float scaleX = 1.0f, scaleY = 1.0f;
    Position origin{};
    if constexpr (type == GJAreaActionType::Move) {
        move.fade = trigger.m_relativeFade < 0.0f ? 0.0f : trigger.m_relativeFade;
        move.invFade = 1.0f / move.fade;
        layer->m_areaMovedCount += count;
    } else if constexpr (type == GJAreaActionType::Rotate) {
        layer->m_areaRotatedCount += count;
    } else {

        auto* node = layer->m_objectLayer;
        scaleX = node->getScaleX();
        scaleY = node->getScaleY();
        const auto& p = node->getPosition();
        origin = {p.x, p.y};
        node->setScale(1.0f);
        node->setPosition(CCPointZero);
        layer->m_areaScaledCount += count;
    }

    int processed = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto* obj = static_cast<GameObject*>(entries[i]);
        if (!obj) break;
        if (i + 24 < count && entries[i + 24]) {
            auto* next = static_cast<GameObject*>(entries[i + 24]);
            __builtin_prefetch(&next->m_isActivated);
            __builtin_prefetch(&next->m_outerSectionIndex);
        }

        const auto outside = [](int value, int low, int high) {
            return unsigned(value) - unsigned(low) > unsigned(high) - unsigned(low);
        };
        if (!obj->m_isActivated && (outside(obj->m_outerSectionIndex, range.left, range.right) ||
                                    outside(obj->m_middleSectionIndex, range.bottom, range.top))) continue;
        if constexpr (type != GJAreaActionType::Scale) ++processed;
        const int index = start + int(i);
        const bool restored = grid.reset(obj);
        const Variance stream{layer, obj->m_varianceIndex};
        const auto sample = sampleArea(effect, obj, center, stream);
        if (sample.progress < 1.0f) {
            const auto weight = [&] { return 1.0f - ease(layer, effect, obj, sample, index); };
            if constexpr (type == GJAreaActionType::Rotate) {
                const float amount = stream[18] * effect.m_rotationVariance + effect.m_rotation;
                if (amount != 0.0f) {
                    const float angle = weight() * amount;
                    if (angle != 0.0f) applyRotation(obj, angle, angle, reset, true);
                }
            } else if constexpr (type == GJAreaActionType::Scale) {
                ++processed;
                const float x = stream[12] * effect.m_scaleXVariance + effect.m_scaleX;
                const float y = stream[13] * effect.m_scaleYVariance + effect.m_scaleY;
                float sx = 1.0f, sy = 1.0f;
                if (x != 0.0f || y != 0.0f) {
                    const float w = weight();
                    sx = (x - 1.0f) * w + 1.0f;
                    sy = (y - 1.0f) * w + 1.0f;
                }
                const float dx = (sx - 1.0f) * obj->m_scaleX;
                const float dy = (sy - 1.0f) * obj->m_scaleY;
                applyScale(obj, dx, dy, reset);
            } else {
                float dx = 0, dy = 0;
                if (trigger.m_xyMode) {
                    const float x = stream[8] * effect.m_moveXVariance + effect.m_moveX;
                    const float y = stream[9] * effect.m_moveYVariance + effect.m_moveY;
                    if (x != 0.0f || y != 0.0f) {
                        const float w = weight();
                        dx = w * x;
                        dy = w * y;
                    }
                } else {
                    float distance = varied(effect.m_moveDistanceVariance, stream, 10) + effect.m_moveDistance;
                    if (distance != 0.0f) {
                        const float w = weight();
                        const auto dir = move.resolve(effect, center, stream, obj, distance);
                        dx = (w * distance) * dir.x;
                        dy = (w * distance) * dir.y;
                    }
                }
                if constexpr (linked) {

                    auto* targets = layer->getTargetGroup(effect.m_targetGroupIndex, obj->m_uniqueID);
                    if (targets) {
                        processed += static_cast<int>(targets->count()) - 1;
                        renderer->onLinkedMove(targets, dx, dy);
                        if (trigger.m_dontEditAreaParent) obj->m_unk508 = true;
                        for (auto* member : CCArrayExt<GameObject*>(targets)) {
                            if (!member) break;
                            if (!member->m_unk508) layer->moveAreaObject(member, dx, dy);
                        }
                        obj->m_unk508 = false;
                    }
                } else if (applyMove(obj, dx, dy)) grid.update(obj);
            }
        } else if constexpr (type == GJAreaActionType::Move) {
            if (trigger.m_easeOutEnabled) effect.m_easeIndices[index] = 0;
        }
        if (restored) grid.update(obj);
    }
    if constexpr (type == GJAreaActionType::Move) layer->m_areaMovedCountTotal += processed;
    else if constexpr (type == GJAreaActionType::Rotate) layer->m_areaRotatedCountTotal += processed;
    else {
        layer->m_areaScaledCountTotal += processed;
        auto* node = layer->m_objectLayer;
        node->setScaleX(scaleX);
        node->setScaleY(scaleY);
        node->setPosition({origin.x, origin.y});
    }
}

template<bool hsv>
void directTint(GJBaseGameLayer* layer, CCArray* group, const EnterEffectInstance& effect,
                const CCPoint& center, ccColor3B target) {
    const bool main = !effect.m_gameObject->m_pulseDetailOnly;
    const bool detail = !effect.m_gameObject->m_pulseMainOnly;
    const unsigned count = group->data->num;
    auto** entries = group->data->arr;
    layer->m_areaColorCount += count;
    int processed = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto* obj = static_cast<GameObject*>(entries[i]);
        if (!obj) break;
        if (i + 8 < count) {
            auto* next = static_cast<GameObject*>(entries[i + 8]);
            __builtin_prefetch(next);
            __builtin_prefetch(&next->m_positionX);
            __builtin_prefetch(&next->_displayedColor);
            __builtin_prefetch(&next->m_sQuad);
        }
        ++processed;
        const float progress = sampleArea(effect, obj, center, {layer, obj->m_varianceIndex}).progress;
        if (!(progress < 1.0f)) continue;

        const auto apply = [&](auto transform) {
            if (main) obj->updateMainColor(transform(obj->getColor()));
            if (detail && obj->m_colorSprite)
                obj->updateSecondaryColor(transform(obj->m_colorSprite->getColor()));
        };
        if constexpr (hsv) {
            const float weight = 1.0f - progress;
            const float remaining = 1.0f - weight;
            auto value = effect.m_hsvValue;
            value.h *= weight;
            value.s *= weight;
            value.v *= weight;
            if (!value.absoluteSaturation) value.s += remaining;
            if (!value.absoluteBrightness) value.v += remaining;
            apply([&](const ccColor3B& color) { return GameToolbox::transformColor(color, value); });
        } else {
            const float blend = effect.m_tint * progress + (1.0f - effect.m_tint);
            apply([&](const ccColor3B& color) {
                if (blend <= 0.0f) return target;
                if (blend >= 1.0f) return color;
                const auto channel = [&](uint8_t a, uint8_t b) {
                    return uint8_t(_mm_cvttss_si32(_mm_set_ss(float(b - a) * blend + float(a))));
                };
                return ccc3(channel(target.r, color.r), channel(target.g, color.g), channel(target.b, color.b));
            });
        }
    }
    layer->m_areaColorCountTotal += processed;
}

bool canProcess(GJBaseGameLayer* layer, const EnterEffectInstance* effect) {
    if (!directEnabled || !effect || !effect->m_gameObject) return false;
    if (auto* renderer = gdopti::gpu::activeRenderer()) return renderer->ownsLayer(layer);
    return layer == PlayLayer::get();
}

}

bool gdopti::fastDirectArea(GJBaseGameLayer* layer, CCArray* group, EnterEffectInstance* effect,
                            const CCPoint& center, GJAreaActionType type, AreaRange range, int start, bool reset) {
    if (!group || !group->data || range.left > range.right || range.bottom > range.top ||
        !canProcess(layer, effect)) return false;
    using enum GJAreaActionType;
    switch (type) {
        case Move: processGeometry<Move>(layer, group, *effect, center, range, start, reset); break;
        case Rotate: processGeometry<Rotate>(layer, group, *effect, center, range, start, reset); break;
        case Scale:
            if (!layer->m_objectLayer) return false;
            processGeometry<Scale>(layer, group, *effect, center, range, start, reset);
            break;
        default: return false;
    }
    return true;
}

bool gdopti::replayLinkedMove(GJBaseGameLayer* layer, CCArray* group, EnterEffectInstance* instance,
                               const CCPoint& center, AreaRange range, int start, bool reset) {
    auto* renderer = gpu::activeRenderer();
    if (!renderer || !group || !group->data || !canProcess(layer, instance) ||
        !renderer->hasLinkedMove(instance->m_targetGroupIndex)) return false;
    processGeometry<GJAreaActionType::Move, true>(layer, group, *instance, center, range, start, reset, renderer);
    return true;
}

bool gdopti::fastActiveTint(GJBaseGameLayer* layer, CCArray* group, EnterEffectInstance* effect,
                            const CCPoint& center) {
    if (!group || !group->data || !canProcess(layer, effect)) return false;
    const int channel = effect->m_gameObject->m_tintChannelID;
    ccColor3B target = ccWHITE;
    if (channel == 1010) target = ccBLACK;
    else if (channel && channel != 1011) {
        if (auto* sprite = layer->m_effectManager->getColorSprite(channel)) target = sprite->m_copyColor;
    }
    if (effect->m_gameObject->m_hsvEnabled) directTint<true>(layer, group, *effect, center, target);
    else directTint<false>(layer, group, *effect, center, target);
    return true;
}
#pragma clang fp contract(on)

bool gdopti::linkedAreaTransformsCompatible() {
    return directEnabled && verifiedRotateArea;
}

class $modify(FastAreaGameLayer, GJBaseGameLayer) {
    void rotateAreaObjects(GameObject* origin, CCArray* targets, float angle, bool reset) {
        auto* gpu = gdopti::gpu::activeRenderer();
        const bool rendererOwnsLayer = gpu && gpu->ownsLayer(this);
        if (!optEnabled || !verifiedRotateArea ||
            (!rendererOwnsLayer && static_cast<GJBaseGameLayer*>(PlayLayer::get()) != this) ||
            !fastRotateAreaObjects(this, origin, targets, angle, reset)) {
            GJBaseGameLayer::rotateAreaObjects(origin, targets, angle, reset);
        }
        if (rendererOwnsLayer) gpu->onLinkedArea(this, targets, GJAreaActionType::Rotate, angle);
    }

    void transformAreaObjects(GameObject* origin, CCArray* targets, float scaleX, float scaleY, bool reset) {
        auto* gpu = gdopti::gpu::activeRenderer();
        const bool rendererOwnsLayer = gpu && gpu->ownsLayer(this);
        if (!optEnabled || (!rendererOwnsLayer && static_cast<GJBaseGameLayer*>(PlayLayer::get()) != this) ||
            !fastTransformAreaObjects(this, origin, targets, scaleX, scaleY, reset)) {
            GJBaseGameLayer::transformAreaObjects(origin, targets, scaleX, scaleY, reset);
        }
        if (rendererOwnsLayer) {
            gpu->onLinkedArea(this, targets, GJAreaActionType::Scale, 0.0f);
        }
    }
};

$execute {
    listenForSettingChanges<bool>("enabled", [](bool) { Loader::get()->queueInMainThread(refreshProgress); });
    Loader::get()->queueInMainThread(refreshProgress);
}
