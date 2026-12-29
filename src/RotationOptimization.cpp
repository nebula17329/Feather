#include "RotationOptimization.hpp"
#include "SectionMath.hpp"
#include "gpu/GpuStaticRenderer.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/PlayLayer.hpp>

#include <emmintrin.h>
#include <immintrin.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

using namespace geode::prelude;

namespace {
constexpr std::string_view setting = "enabled";
constexpr uintptr_t loopOffset = 0x33495c;
constexpr size_t loopSize = 0x209;
constexpr uint64_t stockLoopHash = 0x0fe333a6348ff4a7;
constexpr uintptr_t inPlaceEntryOffset = 0x334b79;
constexpr uintptr_t inPlaceLoopDoneOffset = 0x334c4d;
constexpr size_t inPlaceEntrySize = 0x28;
constexpr uint64_t stockInPlaceHash = 0xc0044125bb2b83b9;
constexpr uintptr_t setRotationOffset = 0x294fc0;

Patch* rotationPatch = nullptr;
Patch* inPlaceRotationPatch = nullptr;
uintptr_t gameObjectSetRotationAddr = 0;
bool cpuRenderFixesActive = false;

uint64_t fingerprint(std::span<const uint8_t> bytes) {
    uint64_t hash = 0xcbf29ce484222325;
    for (uint8_t byte : bytes) {
        hash = (hash ^ byte) * 0x100000001b3;
    }
    return hash;
}

bool stockCocosHelpers() {
    const auto cocos = reinterpret_cast<const uint8_t*>(GetModuleHandleW(L"libcocos2d.dll"));
    if (!cocos) return false;

    const auto game = reinterpret_cast<const uint8_t*>(base::get());
    uintptr_t affineImport = 0;
    uintptr_t pointImport = 0;
    std::memcpy(&affineImport, game + 0x6cf428, sizeof(affineImport));
    std::memcpy(&pointImport, game + 0x6cf738, sizeof(pointImport));

    static constexpr std::array<uint8_t, 11> expectedSetRotation = {
        0x40, 0x53, 0x48, 0x83, 0xec, 0x30, 0xf3, 0x0f, 0x10, 0x41, 0x38,
    };
    const auto* setRotPtr = game + setRotationOffset;

    return affineImport == reinterpret_cast<uintptr_t>(cocos + 0x66e0)
        && pointImport == reinterpret_cast<uintptr_t>(cocos + 0xc6e0)
        && fingerprint({cocos + 0x66e0, 0xae}) == 0xde15d6917e2ffb0c
        && fingerprint({cocos + 0xc6e0, 0x0d}) == 0x875aef7388760e36
        && fingerprint({cocos + 0xc6f0, 0x09}) == 0x81a9cb89eb9a4289
        && std::equal(expectedSetRotation.begin(), expectedSetRotation.end(), setRotPtr);
}

struct SpriteAccess : cocos2d::CCSprite {
    using cocos2d::CCSprite::setDirtyRecursively;
};

void syncVisualRotation(GameObject* obj) {
    auto* p = reinterpret_cast<uint8_t*>(obj);
    const float rot = *reinterpret_cast<const float*>(p + 0x38);

    if (*reinterpret_cast<void* const*>(p + 0x170) != nullptr && *(p + 0x179) == 0) {
        *(p + 0x179) = 1;
        obj->setDirty(true);
        if (*(p + 0x17a) != 0) {
            static_cast<SpriteAccess*>(static_cast<cocos2d::CCSprite*>(obj))->setDirtyRecursively(true);
        }
    }

    if (*(p + 0x268) != 0) {
        if (auto* children = *reinterpret_cast<CCArray* const*>(p + 0x258)) {
            if (auto* data = children->data; data && data->num > 0) {
                auto** arr = reinterpret_cast<CCNode**>(data->arr);
                for (unsigned int i = 0, n = data->num; i < n; ++i) {
                    if (arr[i]) arr[i]->setRotation(rot);
                }
            }
        }
    }

    if (auto* colorSprite = *reinterpret_cast<CCNode* const*>(p + 0x2f0)) {
        colorSprite->setRotation(rot);
    }
    if (*(p + 0x36a) == 0) {
        if (auto* glowSprite = *reinterpret_cast<CCNode* const*>(p + 0x380)) {
            glowSprite->setRotation(rot);
        }
    }
    if (*(p + 0x430) == 0) {
        if (auto* unk308 = *reinterpret_cast<CCNode* const*>(p + 0x308)) {
            unk308->setRotation(rot);
        }
    }
}

}

extern "C" void gd_opti_rotate_group(
    GJBaseGameLayer* layer,
    CCArray* objects,
    const float* affine,
    const float* params,
    uint64_t dynamicFlag
) {
    auto* gpu = gdopti::gpu::activeRenderer();
    const bool rendererOwnsLayer = gpu && gpu->ownsLayer(layer);
    if (rendererOwnsLayer) gpu->onGroupRotated(objects, affine, params);
    if (!objects || !objects->data || objects->data->num == 0) return;

    const unsigned int count = objects->data->num;
    auto** arr = reinterpret_cast<GameObject**>(objects->data->arr);
    const bool isPlayLayer = rendererOwnsLayer || static_cast<GJBaseGameLayer*>(PlayLayer::get()) == layer;

    auto* selfBytes = reinterpret_cast<uint8_t*>(layer);
    const int step = *reinterpret_cast<const int*>(selfBytes + 0x3e0);
    const gdopti::SectionFactors factors{layer->m_sectionXFactor, layer->m_sectionYFactor};

    const float rotDelta = params[0];
    const bool hasRotDelta = (rotDelta != 0.0f);
    const __m128d pivotD = _mm_cvtps_pd(_mm_loadl_pi(_mm_setzero_ps(), reinterpret_cast<const __m64*>(params + 2)));
    const __m128 retOffF = _mm_loadl_pi(_mm_setzero_ps(), reinterpret_cast<const __m64*>(params + 4));
    const __m128d retOffD = _mm_cvtps_pd(retOffF);
    const __m128d ab = _mm_cvtps_pd(_mm_loadl_pi(_mm_setzero_ps(), reinterpret_cast<const __m64*>(affine + 0)));
    const __m128d cd = _mm_cvtps_pd(_mm_loadl_pi(_mm_setzero_ps(), reinterpret_cast<const __m64*>(affine + 2)));
    const __m128d txty = _mm_cvtps_pd(_mm_loadl_pi(_mm_setzero_ps(), reinterpret_cast<const __m64*>(affine + 4)));
    const uint8_t dynByte = static_cast<uint8_t>(dynamicFlag);
    const bool preciseDecoPivot = cpuRenderFixesActive && isPlayLayer && !rendererOwnsLayer;

    for (unsigned int i = 0; i < count; ++i) {
        GameObject* obj = arr[i];
        if (!obj) break;

        if (i + 8 < count && arr[i + 8]) {
            const auto* pf = reinterpret_cast<const char*>(arr[i + 8]);
            _mm_prefetch(pf + 0x270, _MM_HINT_T0);
            _mm_prefetch(pf + 0x3b0, _MM_HINT_T0);
            _mm_prefetch(pf + 0x4d0, _MM_HINT_T0);
            if (hasRotDelta) _mm_prefetch(pf + 0x30, _MM_HINT_T0);
        }

        auto* p = reinterpret_cast<uint8_t*>(obj);
        *(p + 0x513) = dynByte;

        if (*(p + 0x512) == 0 && *reinterpret_cast<int*>(p + 0x4dc) != step) {
            const __m128d curD = _mm_loadu_pd(reinterpret_cast<const double*>(p + 0x3b8));
            const __m128 curF = _mm_cvtpd_ps(curD);
            _mm_storel_pi(reinterpret_cast<__m64*>(p + 0x4d0), curF);
            *reinterpret_cast<int*>(p + 0x4dc) = step;
            *reinterpret_cast<uint16_t*>(p + 0x368) = 0x0101;
        }

        *(p + 0x350) = 1;
        *(p + 0x352) = 1;

        const __m128d posD = _mm_loadu_pd(reinterpret_cast<const double*>(p + 0x3b8));
        const __m128d offD = _mm_cvtps_pd(_mm_loadl_pi(_mm_setzero_ps(), reinterpret_cast<const __m64*>(p + 0x2a0)));
        const __m128d local = _mm_sub_pd(_mm_sub_pd(posD, offD), pivotD);
        __m128d newPosD;
        if (preciseDecoPivot && *reinterpret_cast<const int*>(p + 0x3a0) == 7) {
            const __m128d xx = _mm_unpacklo_pd(local, local);
            const __m128d yy = _mm_unpackhi_pd(local, local);
            const __m128d xb = _mm_shuffle_pd(xx, ab, 2);
            const __m128d ax = _mm_shuffle_pd(ab, xx, 2);
            const __m128d prod1 = _mm_mul_pd(xb, ax);
            const __m128d prod2 = _mm_mul_pd(cd, yy);
            const __m128d t0 = _mm_shuffle_pd(prod2, prod1, 2);
            const __m128d t1 = _mm_shuffle_pd(prod1, prod2, 2);
            const __m128d aff = _mm_add_pd(_mm_add_pd(t0, t1), txty);
            newPosD = _mm_add_pd(_mm_add_pd(retOffD, aff), offD);
        } else {
            const __m128 localF = _mm_cvtpd_ps(local);
            const __m128d xy = _mm_cvtps_pd(localF);
            const __m128d xx = _mm_unpacklo_pd(xy, xy);
            const __m128d yy = _mm_unpackhi_pd(xy, xy);
            const __m128d xb = _mm_shuffle_pd(xx, ab, 2);
            const __m128d ax = _mm_shuffle_pd(ab, xx, 2);
            const __m128d prod1 = _mm_mul_pd(xb, ax);
            const __m128d prod2 = _mm_mul_pd(cd, yy);
            const __m128d t0 = _mm_shuffle_pd(prod2, prod1, 2);
            const __m128d t1 = _mm_shuffle_pd(prod1, prod2, 2);
            const __m128d aff = _mm_add_pd(_mm_add_pd(t0, t1), txty);
            const __m128 affF = _mm_cvtpd_ps(aff);
            const __m128 sumF = _mm_add_ps(retOffF, affF);
            newPosD = _mm_add_pd(_mm_add_pd(_mm_sub_pd(_mm_cvtps_pd(sumF), posD), offD), posD);
        }
        _mm_storeu_pd(reinterpret_cast<double*>(p + 0x3b8), newPosD);

        if (hasRotDelta && *(p + 0x36c) != 0) {
            *reinterpret_cast<float*>(p + 0x2b0) += rotDelta;
            *reinterpret_cast<float*>(p + 0x2a8) += rotDelta;

            const auto* vtable = *reinterpret_cast<const uintptr_t* const*>(p);
            if (isPlayLayer) {
                const float rotX = *reinterpret_cast<const float*>(p + 0x38);
                const float rotY = *reinterpret_cast<const float*>(p + 0x3c);
                if (rotX == rotY && vtable[0x160 / sizeof(uintptr_t)] == gameObjectSetRotationAddr) {
                    const float newRot = rotX + rotDelta;
                    if (newRot != rotX) {
                        *reinterpret_cast<uint16_t*>(p + 0x368) = 0x0101;
                        *(p + 0x350) = 1;
                        *reinterpret_cast<float*>(p + 0x38) = newRot;
                        *reinterpret_cast<float*>(p + 0x3c) = newRot;
                        *(p + 0x11c) = 1;
                        *(p + 0x111) = 1;
                        const bool needsVisualSync =
                            (*reinterpret_cast<void* const*>(p + 0x170) != nullptr && *(p + 0x179) == 0) ||
                            (*(p + 0x268) != 0) ||
                            (*reinterpret_cast<void* const*>(p + 0x2f0) != nullptr) ||
                            (*(p + 0x36a) == 0 && *reinterpret_cast<void* const*>(p + 0x380) != nullptr) ||
                            (*(p + 0x430) == 0 && *reinterpret_cast<void* const*>(p + 0x308) != nullptr);

                        if (needsVisualSync) syncVisualRotation(obj);
                        *(p + 0x390) = (newRot == 90.0f || newRot == -90.0f || newRot == 270.0f || newRot == -270.0f) ? 1 : 0;
                    }
                } else {
                    obj->addRotation(rotDelta);
                }
            } else {
                obj->addRotation(rotDelta);
            }

            if (*reinterpret_cast<const int*>(p + 0x3a0) != 7 && *(p + 0x2e8) == 0) {
                *(p + 0x2e8) = 1;
                reinterpret_cast<void(__fastcall*)(GameObject*)>(vtable[0x588 / sizeof(uintptr_t)])(obj);
                reinterpret_cast<void(__fastcall*)(GameObject*)>(vtable[0x4a0 / sizeof(uintptr_t)])(obj);
            }
        }

        if (!isPlayLayer || factors.changed(obj->m_positionX, obj->m_positionY,
                                             obj->m_outerSectionIndex, obj->m_middleSectionIndex)) {
            layer->updateObjectSection(obj);
        }
    }
}

extern "C" unsigned int gd_opti_rotate_in_place(GJBaseGameLayer* layer, CCArray* objects, float angle) {
    if (angle == 0.0f || !objects || !objects->data) return 0;
    if (auto* gpu = gdopti::gpu::activeRenderer(); gpu && gpu->ownsLayer(layer)) {
        gpu->onGroupRotatedInPlace(objects, angle);
    }
    return objects->data->num;
}

namespace {
std::array<uint8_t, loopSize> buildStubPatch() {
    std::array<uint8_t, loopSize> bytes{};
    bytes.fill(0x90);
    size_t pos = 0;
    auto emit = [&](std::initializer_list<uint8_t> seq) {
        for (uint8_t b : seq) bytes[pos++] = b;
    };

    emit({0x48, 0x83, 0xec, 0x30});
    emit({0x48, 0x89, 0xf9});
    emit({0x4c, 0x89, 0xf2});
    emit({0x4c, 0x8d, 0x45, 0x80});
    emit({0x4c, 0x8d, 0x4c, 0x24, 0x70});
    emit({0x4c, 0x89, 0x64, 0x24, 0x20});
    emit({0x48, 0xb8});
    const uintptr_t target = reinterpret_cast<uintptr_t>(&gd_opti_rotate_group);
    std::memcpy(bytes.data() + pos, &target, sizeof(target));
    pos += sizeof(target);
    emit({0xff, 0xd0});
    emit({0x48, 0x83, 0xc4, 0x30});
    bytes[pos++] = 0xe9;
    const int32_t rel = static_cast<int32_t>(loopSize - (pos + 4));
    std::memcpy(bytes.data() + pos, &rel, sizeof(rel));
    return bytes;
}

std::array<uint8_t, inPlaceEntrySize> buildInPlaceEntry() {
    std::array<uint8_t, inPlaceEntrySize> bytes{};
    bytes.fill(0x90);
    size_t pos = 0;
    auto emit = [&](std::initializer_list<uint8_t> seq) {
        for (uint8_t byte : seq) bytes[pos++] = byte;
    };

    emit({0xf3, 0x0f, 0x10, 0x74, 0x24, 0x40});
    emit({0x48, 0x89, 0xf9});
    emit({0x4c, 0x89, 0xf2});
    emit({0x0f, 0x28, 0xd6});
    emit({0x48, 0xb8});
    const auto target = reinterpret_cast<uintptr_t>(&gd_opti_rotate_in_place);
    std::memcpy(bytes.data() + pos, &target, sizeof(target));
    pos += sizeof(target);
    emit({0xff, 0xd0});
    emit({0x85, 0xc0, 0x0f, 0x84});
    const auto rel = static_cast<int32_t>(inPlaceLoopDoneOffset - (inPlaceEntryOffset + pos + sizeof(int32_t)));
    std::memcpy(bytes.data() + pos, &rel, sizeof(rel));
    pos += sizeof(rel);
    emit({0x49, 0x8b, 0x76, 0x38});
    return bytes;
}

void updateOptimization() {
    auto* mod = Mod::get();
    const bool enabled = mod->getSettingValue<bool>(setting);
    const bool pivotEnabled = rotationPatch && rotationPatch->isEnabled();
    const bool inPlaceEnabled = inPlaceRotationPatch && inPlaceRotationPatch->isEnabled();
    if (enabled == pivotEnabled && enabled == inPlaceEnabled) return;

    auto* location = reinterpret_cast<uint8_t*>(base::get() + loopOffset);
    auto* inPlaceLocation = reinterpret_cast<uint8_t*>(base::get() + inPlaceEntryOffset);
    static const std::array<uint8_t, loopSize> replacement = buildStubPatch();
    static const std::array<uint8_t, inPlaceEntrySize> inPlaceReplacement = buildInPlaceEntry();

    if (enabled) {
        if (fingerprint({location, loopSize}) != stockLoopHash ||
            fingerprint({inPlaceLocation, inPlaceEntrySize}) != stockInPlaceHash || !stockCocosHelpers()) {
            log::warn("The rotation optimizer requires the stock Geometry Dash 2.2091 Windows transform");
            return;
        }
        gameObjectSetRotationAddr = base::get() + setRotationOffset;
        auto claimRotationPatch = [&](Patch*& destination, uint8_t* address, std::span<const uint8_t> bytes) {
            if (destination) return true;
            auto patch = Patch::create(address, bytes);
            patch->setAutoEnable(false);
            auto claim = mod->claimPatch(std::move(patch));
            if (claim.isErr()) {
                log::error("Could not register the rotation optimization: {}", claim.unwrapErr());
                return false;
            }
            destination = claim.unwrap();
            return true;
        };
        if (!claimRotationPatch(rotationPatch, location, replacement) ||
            !claimRotationPatch(inPlaceRotationPatch, inPlaceLocation, inPlaceReplacement)) return;
    } else {
        if (!std::equal(replacement.begin(), replacement.end(), location) ||
            !std::equal(inPlaceReplacement.begin(), inPlaceReplacement.end(), inPlaceLocation)) {
            log::warn("The rotation block changed after it was enabled. Restart the game to restore the stock path.");
            return;
        }
    }

    auto inPlaceResult = inPlaceRotationPatch->toggle(enabled);
    if (inPlaceResult.isErr()) {
        log::error("Could not toggle the angle-only rotation hook: {}", inPlaceResult.unwrapErr());
        return;
    }
    auto result = rotationPatch->toggle(enabled);
    if (result.isErr()) {
        log::error("Could not toggle the rotation optimization: {}", result.unwrapErr());
        if (auto rollback = inPlaceRotationPatch->toggle(!enabled); rollback.isErr()) {
            log::error("Could not restore the angle-only rotation hook: {}", rollback.unwrapErr());
        }
        return;
    }
    log::info("Rotation transform optimization {}", enabled ? "enabled" : "disabled");
}
}

bool gdopti::rotationHooksActive() {
    return rotationPatch && rotationPatch->isEnabled() &&
        inPlaceRotationPatch && inPlaceRotationPatch->isEnabled();
}

void gdopti::setCpuRenderFixes(bool enabled) {
    cpuRenderFixesActive = enabled;
}

$execute {
    listenForSettingChanges<bool>(std::string(setting), [](bool) {
        Loader::get()->queueInMainThread(updateOptimization);
    });
    Loader::get()->queueInMainThread(updateOptimization);
}
