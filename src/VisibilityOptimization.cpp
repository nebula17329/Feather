#include <Geode/Geode.hpp>

#include <array>
#include <cstring>
#include <span>
#include <vector>

using namespace geode::prelude;

extern "C" {
extern const uint8_t gd_opti_rect_test[63];
void gd_opti_active_prefetch();
uintptr_t gd_opti_active_resume = 0;
}

namespace {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(CCSprite, _displayedOpacity) == 0x148 && offsetof(CCSprite, _displayedColor) == 0x14a);
static_assert(offsetof(CCSprite, m_sQuad) == 0x1cc && offsetof(CCSprite, m_bOpacityModifyRGB) == 0x22c);
static_assert(offsetof(GJBaseGameLayer, m_activeObjects) == 0x3380);
static_assert(offsetof(GJBaseGameLayer, m_activeObjectsCount) == 0x3398);
#pragma clang diagnostic pop

void updateColor(CCSprite* sprite) {
    const auto a = sprite->_displayedOpacity;
    const auto rgb = sprite->_displayedColor;
    ccColor4B color{rgb.r, rgb.g, rgb.b, a};
    if (sprite->m_bOpacityModifyRGB && a != 255) {
        color.r = uint8_t(rgb.r * a / 255);
        color.g = uint8_t(rgb.g * a / 255);
        color.b = uint8_t(rgb.b * a / 255);
    }
    auto& quad = sprite->m_sQuad;
    quad.bl.colors = quad.br.colors = quad.tl.colors = quad.tr.colors = color;
    if (!sprite->m_pobBatchNode) return;
    if (sprite->m_uAtlasIndex == UINT_MAX) sprite->setDirty(true);
    else sprite->m_pobTextureAtlas->updateQuad(&quad, sprite->m_uAtlasIndex);
}

bool matches(uintptr_t address, size_t size, uint64_t expected) {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto byte : std::span(reinterpret_cast<const uint8_t*>(address), size))
        hash = (hash ^ byte) * 0x100000001b3ull;
    return hash == expected;
}

std::vector<Patch*> installVisibility() {
    const auto gd = base::get();
    const auto cocos = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"libcocos2d.dll"));
    if (!gd || !cocos) return {};
    std::vector<Patch*> patches;
    const auto install = [&](uintptr_t address, std::span<const uint8_t> bytes) {
        auto result = Mod::get()->patch(reinterpret_cast<void*>(address), bytes);
        if (result.isOk()) patches.push_back(result.unwrap());
        else log::warn("Could not install visibility optimization: {}", result.unwrapErr());
    };
    const auto jump = [&](uintptr_t address, uintptr_t destination) {
        std::array<uint8_t, 14> bytes{0xff, 0x25};
        std::memcpy(bytes.data() + 6, &destination, sizeof(destination));
        install(address, bytes);
    };
    if (matches(gd + 0x33f9d0, 0x256, 0xaae5d7b92c44be6full) &&
        matches(cocos + 0xcbd0, 0x86, 0x31ac047e60112386ull)) {
        install(gd + 0x33fa62, gd_opti_rect_test);
        install(gd + 0x33fb51, gd_opti_rect_test);
    }
    if (matches(gd + 0x50e2e0, 0x20, 0xe1c63a4372bc4e8dull)) {
        gd_opti_active_resume = gd + 0x50e2f2;
        jump(gd + 0x50e2e0, reinterpret_cast<uintptr_t>(&gd_opti_active_prefetch));
    }
    if (matches(cocos + 0x90690, 0xd3, 0xedc7e94f912bb1d2ull))
        jump(cocos + 0x90690, reinterpret_cast<uintptr_t>(&updateColor));
    return patches;
}

void refreshVisibility() {
    const bool enabled = Mod::get()->getSettingValue<bool>("enabled");
    static std::vector<Patch*> patches;
    if (enabled && patches.empty()) patches = installVisibility();
    for (auto* patch : patches) {
        if (patch->isEnabled() == enabled) continue;
        if (auto result = patch->toggle(enabled); result.isErr())
            log::warn("Could not toggle visibility optimization: {}", result.unwrapErr());
    }
}
}

$execute {
    listenForSettingChanges<bool>("enabled", [](bool) { Loader::get()->queueInMainThread(refreshVisibility); });
    Loader::get()->queueInMainThread(refreshVisibility);
}
