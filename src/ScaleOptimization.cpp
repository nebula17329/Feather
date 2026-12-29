#include "ScaleOptimization.hpp"
#include "SectionMath.hpp"
#include "gpu/GpuStaticRenderer.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/GJBaseGameLayer.hpp>
#include <Geode/binding/PlayLayer.hpp>

#include <xmmintrin.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>

using namespace geode::prelude;

namespace {
bool optEnabled = false;
}

#pragma clang fp contract(off)
static bool fastScalePivot(
    GJBaseGameLayer* layer,
    CCArray* objects,
    const float* parentAffine,
    const uint8_t* frame
) {
    if (!optEnabled || !layer || !objects || !objects->data) return false;
    auto* gpu = gdopti::gpu::activeRenderer();
    const bool rendererOwnsLayer = gpu && gpu->ownsLayer(layer);
    if (!rendererOwnsLayer && static_cast<GJBaseGameLayer*>(PlayLayer::get()) != layer) return false;

    const unsigned int count = objects->data->num;
    if (count == 0) return true;

    auto* selfBytes = reinterpret_cast<uint8_t*>(layer);
    auto* childNode = *reinterpret_cast<CCNode* const*>(selfBytes + 0x900);
    if (!childNode || childNode->getSkewX() != 0.0f || childNode->getSkewY() != 0.0f ||
        childNode->getAnchorPointInPoints().x != 0.0f || childNode->getAnchorPointInPoints().y != 0.0f) {
        return false;
    }

    const auto* pivot = reinterpret_cast<const float*>(frame + 0x68);
    const auto* returnOffset = reinterpret_cast<const float*>(frame + 0x78);
    const bool reset = frame[0x40] != 0;
    const uint8_t dynamicFlag = frame[0x42];
    const bool onlyMove = frame[0x43] != 0;
    const float onlyMoveAngle = *reinterpret_cast<const float*>(frame + 0x44);

    const float pa = parentAffine[0];
    const float pb = parentAffine[1];
    const float pc = parentAffine[2];
    const float pd = parentAffine[3];
    const float ptx = parentAffine[4];
    const float pty = parentAffine[5];
    const bool posDiagParent = (pb == 0.0f && pc == 0.0f && pa > 0.0f && pd > 0.0f);

    const double pivotX = static_cast<double>(pivot[0]);
    const double pivotY = static_cast<double>(pivot[1]);
    const float retX = returnOffset[0];
    const float retY = returnOffset[1];

    const int step = *reinterpret_cast<const int*>(selfBytes + 0x3e0);
    const gdopti::SectionFactors factors{layer->m_sectionXFactor, layer->m_sectionYFactor};

    constexpr float deg2rad = 0.01745329238474369f;
    const double rad2degD = std::bit_cast<double>(0x404ca5dc1a63c1f8ull);
    const double negRad2degD = std::bit_cast<double>(0xc04ca5dc1a63c1f8ull);
    const float posYDeg = -static_cast<float>(static_cast<double>(std::atan2f(1.0f, 0.0f)) * rad2degD - 90.0);

    auto** arr = reinterpret_cast<GameObject**>(objects->data->arr);
    for (unsigned int i = 0; i < count; ++i) {
        GameObject* obj = arr[i];
        if (!obj) break;

        if (i + 8 < count && arr[i + 8]) {
            const auto* pf = reinterpret_cast<const char*>(arr[i + 8]);
            _mm_prefetch(pf + 0x2a0, _MM_HINT_T0);
            _mm_prefetch(pf + 0x3b0, _MM_HINT_T0);
            _mm_prefetch(pf + 0x480, _MM_HINT_T0);
            _mm_prefetch(pf + 0x4d0, _MM_HINT_T0);
        }

        auto* p = reinterpret_cast<uint8_t*>(obj);
        *(p + 0x513) = dynamicFlag;

        const double posX = *reinterpret_cast<const double*>(p + 0x3b8);
        const double posY = *reinterpret_cast<const double*>(p + 0x3c0);
        const double baseX = posX - static_cast<double>(*reinterpret_cast<const float*>(p + 0x2a0));
        const double baseY = posY - static_cast<double>(*reinterpret_cast<const float*>(p + 0x2a4));

        if (*(p + 0x512) == 0) {
            if (*reinterpret_cast<const int*>(p + 0x4e4) != step) {
                *reinterpret_cast<float*>(p + 0x3e4) = *reinterpret_cast<const float*>(p + 0x488);
                *reinterpret_cast<float*>(p + 0x3e8) = *reinterpret_cast<const float*>(p + 0x48c);
                *reinterpret_cast<int*>(p + 0x4e4) = step;
                *reinterpret_cast<uint16_t*>(p + 0x368) = 0x0101;
            }
            if (*reinterpret_cast<const int*>(p + 0x4dc) != step) {
                *reinterpret_cast<float*>(p + 0x4d0) = static_cast<float>(posX);
                *reinterpret_cast<float*>(p + 0x4d4) = static_cast<float>(posY);
                *reinterpret_cast<int*>(p + 0x4dc) = step;
                *reinterpret_cast<uint16_t*>(p + 0x368) = 0x0101;
            }
        }

        *(p + 0x350) = 1;
        *(p + 0x352) = 1;

        const float lx = static_cast<float>(baseX - pivotX);
        const float ly = static_cast<float>(baseY - pivotY);
        const float mtx = (lx * pa + ly * pc) + ptx;
        const float mty = (lx * pb + ly * pd) + pty;

        double newPosX = (static_cast<double>(mtx + retX) - baseX) + posX;
        double newPosY = (static_cast<double>(mty + retY) - baseY) + posY;
        if (newPosX > 10000000.0) newPosX = 10000000.0;
        else if (newPosX < -10000000.0) newPosX = -10000000.0;
        if (newPosY > 10000000.0) newPosY = 10000000.0;
        else if (newPosY < -10000000.0) newPosY = -10000000.0;
        *reinterpret_cast<double*>(p + 0x3b8) = newPosX;
        *reinterpret_cast<double*>(p + 0x3c0) = newPosY;

        if (!onlyMove) {
            const float sx = *reinterpret_cast<const float*>(p + 0x488) - *reinterpret_cast<const float*>(p + 0x2c0);
            const float sy = *reinterpret_cast<const float*>(p + 0x48c) - *reinterpret_cast<const float*>(p + 0x2c4);
            const float rxF = (*reinterpret_cast<const float*>(p + 0x3d4) + *reinterpret_cast<const float*>(p + 0x2a8)) -
                *reinterpret_cast<const float*>(p + 0x2ac);
            const float ryF = (*reinterpret_cast<const float*>(p + 0x3d8) + *reinterpret_cast<const float*>(p + 0x2b0)) -
                *reinterpret_cast<const float*>(p + 0x2b4);
            const double rxD = static_cast<double>(rxF);
            const double ryD = static_cast<double>(ryF);

            const bool zeroRot = (rxF == 0.0f && ryF == 0.0f);
            float newSX, newSY, angX, angY;
            bool fastPosDiag = false;
            if (zeroRot && posDiagParent && sx > 0.0f && sy > 0.0f) {
                const float ma = sx * pa;
                const float md = sy * pd;
                if (ma >= 1e-18f && ma <= 1e18f && md >= 1e-18f && md <= 1e18f) {
                    newSX = ma;
                    newSY = md;
                    angX = posYDeg;
                    angY = -0.0f;
                    fastPosDiag = true;
                }
            }
            if (!fastPosDiag) {
                float ca, cb, cc, cd;
                if (zeroRot) {
                    ca = sx;
                    cb = sx * 0.0f;
                    cc = sy * (-0.0f);
                    cd = sy;
                } else if (rxF == ryF) {
                    const float rad = -(rxF * deg2rad);
                    const float c = std::cosf(rad);
                    const float s = std::sinf(rad);
                    ca = sx * c;
                    cb = sx * s;
                    cc = -(sy * s);
                    cd = sy * c;
                } else {
                    const float radX = -(rxF * deg2rad);
                    const float radY = -(ryF * deg2rad);
                    const float cx = std::cosf(radX);
                    const float sxr = std::sinf(radX);
                    const float cy = std::cosf(radY);
                    const float syr = std::sinf(radY);
                    ca = sx * cy;
                    cb = sx * syr;
                    cc = -(sy * sxr);
                    cd = sy * cx;
                }
                const float ma = ca * pa + cb * pc;
                const float mb = ca * pb + cb * pd;
                const float mc = cc * pa + cd * pc;
                const float md = cc * pb + cd * pd;
                newSX = std::sqrtf(mb * mb + ma * ma);
                newSY = std::sqrtf(mc * mc + md * md);
                angY = static_cast<float>(static_cast<double>(std::atan2f(mb, ma)) * negRad2degD);
                angX = -static_cast<float>(static_cast<double>(std::atan2f(md, mc)) * rad2degD - 90.0);
            }

            *reinterpret_cast<float*>(p + 0x2a8) = static_cast<float>(
                (static_cast<double>(angX) - rxD) + static_cast<double>(*reinterpret_cast<const float*>(p + 0x2a8)));
            *reinterpret_cast<float*>(p + 0x2b0) = static_cast<float>(
                (static_cast<double>(angY) - ryD) + static_cast<double>(*reinterpret_cast<const float*>(p + 0x2b0)));

            const auto* vtable = *reinterpret_cast<const uintptr_t* const*>(p);
            reinterpret_cast<void(__fastcall*)(GameObject*, float)>(vtable[0x530 / sizeof(uintptr_t)])(obj, 0.0f);
            if (*reinterpret_cast<const int*>(p + 0x3a0) != 7 && *(p + 0x2e8) == 0) {
                *(p + 0x2e8) = 1;
                reinterpret_cast<void(__fastcall*)(GameObject*)>(vtable[0x588 / sizeof(uintptr_t)])(obj);
                reinterpret_cast<void(__fastcall*)(GameObject*)>(vtable[0x4a0 / sizeof(uintptr_t)])(obj);
            }

            const float curSX = *reinterpret_cast<const float*>(p + 0x488);
            const float dsx = (newSX - curSX) + *reinterpret_cast<const float*>(p + 0x2c0);
            *reinterpret_cast<float*>(p + 0x2b8) += dsx;
            *reinterpret_cast<float*>(p + 0x488) = curSX + dsx;

            const float curSY = *reinterpret_cast<const float*>(p + 0x48c);
            const float dsy = (newSY - curSY) + *reinterpret_cast<const float*>(p + 0x2c4);
            *reinterpret_cast<float*>(p + 0x2bc) += dsy;
            *reinterpret_cast<float*>(p + 0x48c) = curSY + dsy;

            *(p + 0x350) = 1;
            *(p + 0x368) = 1;
            if (reset) {
                reinterpret_cast<void(__fastcall*)(GameObject*, float)>(vtable[0x518 / sizeof(uintptr_t)])(obj, 1.0f);
            }
        } else if (onlyMoveAngle != 0.0f) {
            *reinterpret_cast<float*>(p + 0x2a8) += onlyMoveAngle;
            *reinterpret_cast<float*>(p + 0x2b0) += onlyMoveAngle;
            obj->addRotation(onlyMoveAngle);
            if (*reinterpret_cast<const int*>(p + 0x3a0) != 7 && *(p + 0x2e8) == 0) {
                *(p + 0x2e8) = 1;
                const auto* vtable = *reinterpret_cast<const uintptr_t* const*>(p);
                reinterpret_cast<void(__fastcall*)(GameObject*)>(vtable[0x588 / sizeof(uintptr_t)])(obj);
                reinterpret_cast<void(__fastcall*)(GameObject*)>(vtable[0x4a0 / sizeof(uintptr_t)])(obj);
            }
        }

        if (factors.changed(newPosX, newPosY, obj->m_outerSectionIndex, obj->m_middleSectionIndex)) {
            layer->updateObjectSection(obj);
        }
    }
    return true;
}
#pragma clang fp contract(on)

extern "C" {
void gd_opti_scale_pivot_entry();
void gd_opti_scale_size_entry();
uintptr_t gd_opti_scale_pivot_resume = 0;
uintptr_t gd_opti_scale_pivot_empty = 0;
uintptr_t gd_opti_scale_size_resume = 0;
uintptr_t gd_opti_scale_size_empty = 0;

bool gd_opti_scale_pivot(GJBaseGameLayer* layer, CCArray* group, const float* affine, const uint8_t* frame) {
    const auto* pivot = reinterpret_cast<const float*>(frame + 0x68);
    const auto* returnOffset = reinterpret_cast<const float*>(frame + 0x78);
    if (auto* renderer = gdopti::gpu::activeRenderer()) {
        gdopti::gpu::TransformStep step{};
        step.operation = gdopti::gpu::TransformOperation::ScaleAroundPivot;
        std::copy_n(affine, 4, step.affine);
        std::copy_n(affine + 4, 2, step.translation);
        std::copy_n(pivot, 2, step.pivot);
        std::copy_n(returnOffset, 2, step.returnOffset);

        if (frame[0x43]) {
            step.move[0] = 1.0;
            step.angle = *reinterpret_cast<const float*>(frame + 0x44);
        } else {

            step.angle = frame[0x40] ? 1.0f : 0.0f;
        }
        renderer->onGroupScaled(group, step);
    }
    return fastScalePivot(layer, group, affine, frame);
}

void gd_opti_scale_size(CCArray* group, double xFactor, double yFactor, bool reset) {
    if (auto* renderer = gdopti::gpu::activeRenderer()) {
        gdopti::gpu::TransformStep step{};
        step.operation = gdopti::gpu::TransformOperation::ScaleInPlace;
        step.move[0] = xFactor;
        step.move[1] = yFactor;
        step.angle = reset ? 1.0f : 0.0f;
        renderer->onGroupScaled(group, step);
    }
}
}

namespace {
constexpr uintptr_t pivotOffset = 0x3359a0;
constexpr uintptr_t pivotResume = 0x3359ad;
constexpr uintptr_t pivotEmpty = 0x335f2d;
constexpr uintptr_t sizeOffset = 0x335f41;
constexpr uintptr_t sizeResume = 0x335f53;
constexpr uintptr_t sizeEmpty = 0x336079;
constexpr uintptr_t transformSetup = 0x335585;

uint64_t fingerprint(std::span<const uint8_t> bytes) {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (auto byte : bytes) hash = (hash ^ byte) * 0x100000001b3ull;
    return hash;
}

template<size_t Size>
Patch* installEntry(uintptr_t address, void (*entry)()) {
    std::array<uint8_t, Size> bytes;
    bytes.fill(0x90);
    const auto target = reinterpret_cast<uintptr_t>(entry);
    bytes[0] = 0x48; bytes[1] = 0xb8;
    std::memcpy(bytes.data() + 2, &target, sizeof(target));
    bytes[10] = 0xff; bytes[11] = 0xe0;
    auto result = Mod::get()->patch(reinterpret_cast<void*>(address), std::span<const uint8_t>(bytes));
    if (result.isErr()) {
        log::warn("Could not install Scale replay: {}", result.unwrapErr());
        return nullptr;
    }
    return result.unwrap();
}

void refreshScaleOptimization() {
    const bool enabled = Mod::get()->getSettingValue<bool>("enabled");
    if (enabled) gdopti::enableScaleReplayHooks();
    optEnabled = enabled && gdopti::scaleReplayHooksCompatible();
}
}

bool gdopti::scaleReplayHooksCompatible() {
    static const bool compatible = [] {
        const auto baseAddress = base::get();
        auto matches = [baseAddress](uintptr_t start, uintptr_t end, uint64_t hash) {
            return fingerprint({reinterpret_cast<const uint8_t*>(baseAddress + start), end - start}) == hash;
        };
        if (!matches(transformSetup, pivotOffset, 0xd57e8b0a8b75d4fbull) ||
            !matches(pivotOffset, pivotEmpty, 0x43b370841b128cd7ull) ||
            !matches(sizeOffset, sizeEmpty, 0xb2085d2ecf1015deull)) {
            log::warn("Scale replay requires the stock Geometry Dash 2.2091 Windows transform");
            return false;
        }
        return true;
    }();
    return compatible;
}

bool gdopti::enableScaleReplayHooks() {
    static const bool installed = [] {
        if (!scaleReplayHooksCompatible()) return false;
        const auto baseAddress = base::get();
        gd_opti_scale_pivot_resume = baseAddress + pivotResume;
        gd_opti_scale_pivot_empty = baseAddress + pivotEmpty;
        gd_opti_scale_size_resume = baseAddress + sizeResume;
        gd_opti_scale_size_empty = baseAddress + sizeEmpty;
        auto* pivot = installEntry<pivotResume - pivotOffset>(baseAddress + pivotOffset, gd_opti_scale_pivot_entry);
        if (!pivot) return false;
        if (!installEntry<sizeResume - sizeOffset>(baseAddress + sizeOffset, gd_opti_scale_size_entry)) {
            if (auto rollback = pivot->disable(); rollback.isErr()) {
                log::warn("Could not restore the Scale pivot entry: {}", rollback.unwrapErr());
            }
            return false;
        }
        return true;
    }();
    return installed;
}

$execute {
    listenForSettingChanges<bool>("enabled", [](bool) { Loader::get()->queueInMainThread(refreshScaleOptimization); });
    Loader::get()->queueInMainThread(refreshScaleOptimization);
}
