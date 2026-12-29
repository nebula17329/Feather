#include "MovementOptimization.hpp"
#include "SectionMath.hpp"
#include "gpu/GpuStaticRenderer.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>

#include <immintrin.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string_view>

using namespace geode::prelude;

namespace {
constexpr std::string_view setting = "enabled";
constexpr uintptr_t moveObjectsBodyOffset = 0x3368e0;

bool optEnabled = false;
bool verifiedStock = false;

bool checkStockBytes() {
    if (!GetModuleHandleW(L"libcocos2d.dll")) return false;
    const uintptr_t baseAddr = base::get();
    if (!baseAddr) return false;

    static constexpr std::array<uint8_t, 12> expectedMoveObjectsBody = {
        0x0f, 0x29, 0x74, 0x24, 0x30, 0x0f, 0x57, 0xc0, 0x66, 0x0f, 0x2e, 0xd0,
    };
    const auto* moveObjPtr = reinterpret_cast<const uint8_t*>(baseAddr + moveObjectsBodyOffset);
    return std::equal(expectedMoveObjectsBody.begin(), expectedMoveObjectsBody.end(), moveObjPtr);
}

void updateMovementOptimization() {
    const bool enabled = Mod::get()->getSettingValue<bool>(setting);
    if (!enabled) {
        if (optEnabled) log::info("Move objects optimization disabled");
        optEnabled = false;
        return;
    }
    if (!verifiedStock) {
        verifiedStock = checkStockBytes();
        if (!verifiedStock) {
            log::warn("Move objects optimization requires stock Geometry Dash 2.2091 Win64");
            optEnabled = false;
            return;
        }
    }
    if (!optEnabled) log::info("Move objects optimization enabled");
    optEnabled = true;
}
}

bool gdopti::moveJournalActive() {
    return optEnabled;
}

class $modify(FastMoveGameLayer, GJBaseGameLayer) {
    void processPlayerFollowActions(float dt) {
        if (auto* gpu = gdopti::gpu::activeRenderer(); gpu && gpu->ownsLayer(this))
            gpu->journalPlayerFollow(dt);
        GJBaseGameLayer::processPlayerFollowActions(dt);
    }

    void triggerMoveCommand(EffectGameObject* object) {
        GJBaseGameLayer::triggerMoveCommand(object);
        if (object && object->m_duration <= 0.0f) {
            if (auto* gpu = gdopti::gpu::activeRenderer(); gpu && gpu->ownsLayer(this))
                gpu->markGroupPositionAnchorsDirty(object->m_targetGroupID);
        }
    }

    void moveObjects(CCArray* objects, double dx, double dy, bool lockPlayerY) {
        if (!optEnabled || !objects) {
            GJBaseGameLayer::moveObjects(objects, dx, dy, lockPlayerY);
            return;
        }

        auto* gpu = gdopti::gpu::activeRenderer();
        if (gpu && !gpu->ownsLayer(this)) gpu = nullptr;
        if (!gpu && static_cast<GJBaseGameLayer*>(PlayLayer::get()) != this) {
            GJBaseGameLayer::moveObjects(objects, dx, dy, lockPlayerY);
            return;
        }

        dx = gdopti::finiteMovement(dx);
        dy = gdopti::finiteMovement(dy);
        if (gpu) {
            gpu->onGroupMoved(objects, dx, dy);
        }

        auto* data = objects->data;
        if (!data) return;
        const unsigned int count = data->num;
        auto* selfBytes = reinterpret_cast<uint8_t*>(this);
        *reinterpret_cast<int*>(selfBytes + 0x3824) += static_cast<int>(count);
        if (count == 0) return;

        const bool moveX = (dx != 0.0);
        const bool moveY = (dy != 0.0);
        const gdopti::SectionFactors factors{this->m_sectionXFactor, this->m_sectionYFactor};
        auto** arr = reinterpret_cast<GameObject**>(data->arr);

        for (unsigned int i = 0; i < count; ++i) {
            GameObject* obj = arr[i];
            if (!obj) break;

            if (i + 8 < count && arr[i + 8]) {
                const auto* pf = reinterpret_cast<const char*>(arr[i + 8]);
                _mm_prefetch(pf + 0x270, _MM_HINT_T0);
                _mm_prefetch(pf + 0x3b0, _MM_HINT_T0);
                _mm_prefetch(pf + 0x4d0, _MM_HINT_T0);
            }

            auto* p = reinterpret_cast<uint8_t*>(obj);
            double posX = *reinterpret_cast<double*>(p + 0x3b8);
            double posY = *reinterpret_cast<double*>(p + 0x3c0);

            const int step = *reinterpret_cast<const int*>(selfBytes + 0x3e0);
            if (*(p + 0x512) == 0 && *reinterpret_cast<int*>(p + 0x4dc) != step) {
                *reinterpret_cast<float*>(p + 0x4d0) = static_cast<float>(posX);
                *reinterpret_cast<float*>(p + 0x4d4) = static_cast<float>(posY);
                *reinterpret_cast<int*>(p + 0x4dc) = step;
                *reinterpret_cast<uint16_t*>(p + 0x368) = 0x0101;
            }

            if (moveX && *(p + 0x2c8) == 0) {
                posX += dx;
                *reinterpret_cast<double*>(p + 0x3b8) = posX;
            }
            if (moveY) {
                posY += dy;
                *reinterpret_cast<double*>(p + 0x3c0) = posY;
            }
            *reinterpret_cast<uint16_t*>(p + 0x351) = 0x0101;

            if (factors.changed(posX, posY, obj->m_outerSectionIndex, obj->m_middleSectionIndex)) {
                this->updateObjectSection(obj);
            }
        }
    }
};

$execute {
    listenForSettingChanges<bool>(std::string(setting), [](bool) {
        Loader::get()->queueInMainThread(updateMovementOptimization);
    });
    Loader::get()->queueInMainThread(updateMovementOptimization);
}
