#include "gpu/LivePixelDiff.hpp"

#include <Geode/Geode.hpp>
#include <Geode/loader/GameEvent.hpp>
#include <Geode/modify/CCDrawNode.hpp>

#include <xmmintrin.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <span>

using namespace geode::prelude;

namespace {
constexpr unsigned maxPoints = 64;
using Vertex = ccV2F_C4B_T2F;
static_assert(sizeof(Vertex) == 20);

Hook* drawPolygonHook = nullptr;
uint64_t fastPolygons = 0;
uint64_t externalFastPolygons = 0;
unsigned verifiedPolygons = 0;
unsigned mismatchedPolygons = 0;

bool stockPolygon() {
    const auto module = GetModuleHandleW(L"libcocos2d.dll");
    if (!module) return false;
    const auto matches = [module](const char* name, size_t length, uint64_t expected) {
        const auto* code = reinterpret_cast<const uint8_t*>(GetProcAddress(module, name));
        if (!code) return false;
        uint64_t hash = 0xcbf29ce484222325ull;
        for (const auto byte : std::span(code, length)) hash = (hash ^ byte) * 0x100000001b3ull;
        return hash == expected;
    };
    return matches("?drawPolygon@CCDrawNode@cocos2d@@QEAA_NPEAVCCPoint@2@IAEBU_ccColor4F@2@M1W4BorderAlignment@2@@Z",
                   0xd6e, 0x8726ec4a6ac98c48ull) &&
           matches("?normalize@CCPoint@cocos2d@@QEBA?AV12@XZ", 0x8f, 0x588abe32488514dfull);
}

void refreshHooks() {
    const bool enabled = Mod::get()->getSettingValue<bool>("enabled");
    if (enabled) {
        static const bool compatible = stockPolygon();
        if (!compatible) return;
    }
    if (!drawPolygonHook || drawPolygonHook->isEnabled() == enabled) return;
    auto result = enabled ? drawPolygonHook->enable() : drawPolygonHook->disable();
    if (result.isErr()) log::warn("Could not toggle {}: {}", drawPolygonHook->getDisplayName(), result.unwrapErr());
}

struct Vec2 {
    float x, y;
};

struct Edge {
    Vec2 inner;
    Vec2 outer;
    Vec2 normal;
};

Vec2 edgeNormal(const CCPoint& from, const CCPoint& to) {
    const float x = -(to.y - from.y);
    const float y = to.x - from.x;
    const float length = _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x * x + y * y)));
    if (length == 0.0f) return {1.0f, 0.0f};
    return {x / length, y / length};
}

bool unitColor(const ccColor4F& color) {
    return color.r >= 0.0f && color.r <= 1.0f && color.g >= 0.0f && color.g <= 1.0f &&
        color.b >= 0.0f && color.b <= 1.0f && color.a >= 0.0f && color.a <= 1.0f;
}

ccColor4B packColor(const ccColor4F& color) {
    return {static_cast<GLubyte>(color.r * 255.0f), static_cast<GLubyte>(color.g * 255.0f),
            static_cast<GLubyte>(color.b * 255.0f), static_cast<GLubyte>(color.a * 255.0f)};
}

Vertex vertex(Vec2 position, ccColor4B color, Vec2 uv = {}) {
    return {{position.x, position.y}, color, {uv.x, uv.y}};
}

bool emitPolygon(Vertex* out, const CCPoint* points, unsigned count, float width,
                 const ccColor4F& fill, const ccColor4F& border) {
    #pragma clang fp contract(off)
    std::array<Edge, maxPoints> edges;
    const auto firstNormal = edgeNormal(points[count - 1], points[0]);
    auto previous = firstNormal;
    for (unsigned i = 0; i < count; ++i) {
        const auto& point = points[i];
        const auto next = i + 1 == count ? firstNormal : edgeNormal(point, points[i + 1]);
        const float dot = previous.x * next.x + previous.y * next.y;
        if (!(dot > -1.0f)) return false;

        const auto scale = static_cast<float>(1.0 / (1.0 + static_cast<double>(dot)));
        const Vec2 miter{(previous.x + next.x) * scale, (previous.y + next.y) * scale};
        edges[i] = {{point.x + miter.x * -width, point.y + miter.y * -width},
                    {point.x + miter.x * width, point.y + miter.y * width}, next};
        previous = next;
    }

    const auto fillColor = packColor(fill);
    const auto borderColor = packColor(border);
    const auto fillVertex = [fillColor](const CCPoint& point) { return vertex({point.x, point.y}, fillColor); };
    for (unsigned i = 1; i + 1 < count; ++i) {
        *out++ = fillVertex(points[0]);
        *out++ = fillVertex(points[i]);
        *out++ = fillVertex(points[i + 1]);
    }
    for (unsigned i = 0; i < count; ++i) {
        const auto& a = edges[i];
        const auto& b = edges[i + 1 == count ? 0 : i + 1];
        const Vec2 negativeNormal{-a.normal.x, -a.normal.y};
        const auto innerA = vertex(a.inner, borderColor, negativeNormal);
        const auto outerB = vertex(b.outer, borderColor, a.normal);
        *out++ = innerA;
        *out++ = vertex(b.inner, borderColor, negativeNormal);
        *out++ = outerB;
        *out++ = innerA;
        *out++ = vertex(a.outer, borderColor, a.normal);
        *out++ = outerB;
    }
    return true;
}

Hook* compactHitboxHook = nullptr;
uint64_t compactHitboxDraws = 0;
uint64_t externalCompactDraws = 0;
uint64_t compactHitboxBytes = 0;
uint64_t stockHitboxBytes = 0;

bool compatibleHitboxRender() {
    auto* cocos = GetModuleHandleW(L"libcocos2d.dll");
    if (!cocos) return false;
    const auto* code = reinterpret_cast<const uint8_t*>(GetProcAddress(cocos, "?render@CCDrawNode@cocos2d@@AEAAXXZ"));
    if (!code) return false;
    uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto byte : std::span(code, 0x11c)) hash = (hash ^ byte) * 0x100000001b3ull;
    return hash == 0x7f6c76123b8a6a10ull;
}

}

class $modify(FastHitboxPolygon, CCDrawNode) {
    static void onModify(auto& self) {
        for (auto& [name, hook] : self.m_hooks) {
            hook->setAutoEnable(false);
            drawPolygonHook = hook.get();
        }
    }

    bool drawPolygon(CCPoint* points, unsigned count, const ccColor4F& fill, float width,
                     const ccColor4F& border, BorderAlignment alignment) {
        if (!points || count < 3 || count > maxPoints || alignment != BorderAlignment::Outside ||
            !(width > 0.0f && std::isfinite(width) && border.a > 0.0f) || !unitColor(fill) || !unitColor(border) ||
            m_nBufferCount < 0 || !m_pBuffer) {
            return CCDrawNode::drawPolygon(points, count, fill, width, border, alignment);
        }
        const unsigned vertices = 9 * count - 6;
        const auto start = static_cast<unsigned>(m_nBufferCount);
        if (start + vertices > m_uBufferCapacity) {
            return CCDrawNode::drawPolygon(points, count, fill, width, border, alignment);
        }
        if (gdopti::gpu::isLivePixelDiffActive()) {

            std::array<Vertex, 9 * maxPoints - 6> candidate;
            const bool emitted = emitPolygon(candidate.data(), points, count, width, fill, border);
            const bool result = CCDrawNode::drawPolygon(points, count, fill, width, border, alignment);
            if (emitted) {
                ++verifiedPolygons;
                const auto bytes = vertices * sizeof(Vertex);
                if (!result || m_nBufferCount != start + vertices ||
                    std::memcmp(candidate.data(), m_pBuffer + start, bytes) != 0) {
                    if (++mismatchedPolygons == 1) {
                        if (result && m_nBufferCount == start + vertices) {
                            const auto* native = reinterpret_cast<const uint8_t*>(m_pBuffer + start);
                            const auto* fast = reinterpret_cast<const uint8_t*>(candidate.data());
                            const auto offset = std::mismatch(fast, fast + bytes, native).first - fast;
                            log::warn("Hitbox polygon differs from Cocos ({} points, vertex {}, byte {}, stock {}, Feather {})",
                                      count, offset / sizeof(Vertex), offset % sizeof(Vertex), native[offset], fast[offset]);
                        } else {
                            log::warn("Hitbox polygon has a different vertex count from Cocos ({} points)", count);
                        }
                    }
                } else {
                    std::memcpy(m_pBuffer + start, candidate.data(), bytes);
                }
            }
            return result;
        }
        if (!emitPolygon(m_pBuffer + start, points, count, width, fill, border)) {
            return CCDrawNode::drawPolygon(points, count, fill, width, border, alignment);
        }
        ++fastPolygons;
        if (auto* layer = PlayLayer::get(); !layer || this != layer->m_debugDrawNode) {
            ++externalFastPolygons;
        }
        m_nBufferCount += vertices;
        m_bDirty = true;
        return true;
    }
};

class $modify(CompactGameplayHitboxDraw, CCDrawNode) {
    static void onModify(auto& self) {
        for (auto& [name, hook] : self.m_hooks) {
            hook->setAutoEnable(false);
            hook->setPriority(Priority::Late);
            compactHitboxHook = hook.get();
        }
    }

    void draw() {
        const bool diff = gdopti::gpu::isLivePixelDiffActive();
        if (!m_pBuffer || m_nBufferCount <= 0 || gdopti::gpu::isLivePixelDiffStockPass()) {
            return CCDrawNode::draw();
        }
        const auto* layer = PlayLayer::get();
        const bool isPrimaryDebug = layer && this == layer->m_debugDrawNode;
        const auto used = static_cast<unsigned>(m_nBufferCount);
        if ((!m_bDirty && !(diff && isPrimaryDebug)) || used > m_uBufferCapacity) {
            return CCDrawNode::draw();
        }

        const auto capacity = std::exchange(m_uBufferCapacity, used);
        m_bDirty = true;
        CCDrawNode::draw();
        if (m_uBufferCapacity == used) m_uBufferCapacity = capacity;
        ++compactHitboxDraws;
        if (!isPrimaryDebug) ++externalCompactDraws;
        compactHitboxBytes += used * sizeof(Vertex);
        stockHitboxBytes += capacity * sizeof(Vertex);
    }
};

void refreshHitboxHooks() {
    refreshHooks();
    static const bool compatible = compatibleHitboxRender();
    const bool enabled = compatible && Mod::get()->getSettingValue<bool>("enabled");
    if (!compactHitboxHook || compactHitboxHook->isEnabled() == enabled) return;
    auto result = enabled ? compactHitboxHook->enable() : compactHitboxHook->disable();
    if (result.isErr()) log::warn("Could not toggle {}: {}", compactHitboxHook->getDisplayName(), result.unwrapErr());
}

$execute {
    listenForSettingChanges<bool>("enabled", [](bool) { Loader::get()->queueInMainThread(refreshHitboxHooks); });
    Loader::get()->queueInMainThread(refreshHitboxHooks);
    GameEvent(GameEventType::Exiting).listen([] {
        if (compactHitboxDraws) log::info("Compact GPU hitbox stream: draws={}, nonVanillaNodes={}, uploadedBytes={}, capacityBytes={}",
                                          compactHitboxDraws, externalCompactDraws, compactHitboxBytes, stockHitboxBytes);
        if (verifiedPolygons) log::info("Hitbox polygon parity: checked={}, differing={}", verifiedPolygons, mismatchedPolygons);
        if (fastPolygons) log::info("Fast CCDrawNode polygons: total={}, nonVanillaNodes={}", fastPolygons, externalFastPolygons);
    }).leak();
}
