#include "EditorSpeedup.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/EditorUI.hpp>
#include <Geode/modify/CCSpriteBatchNode.hpp>
#include <Geode/binding/GameToolbox.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>

#include <array>
#include <bit>
#include <cstring>

using namespace geode::prelude;
using feather::editor::matchesNativeCode;

extern "C" {
void gd_opti_editor_visibility_prefetch();
uintptr_t gd_opti_editor_visibility_resume = 0;
void gd_opti_editor_opacity_base();
void gd_opti_editor_opacity_detail();
uintptr_t gd_opti_editor_opacity_native[2]{};
uintptr_t gd_opti_editor_opacity_skip[2]{};
void gd_opti_editor_pulse_base();
uintptr_t gd_opti_editor_pulse_native = 0;
uintptr_t gd_opti_editor_pulse_skip = 0;
void gd_opti_editor_color_sprite();
uintptr_t gd_opti_editor_color_sprite_native = 0;
}

namespace {
thread_local LevelEditorLayer* updatingEditor = nullptr;
thread_local uint64_t visibilityPass = 0;
thread_local bool nativeViewportForComparison = false;
uintptr_t nativeGame = 0;
uintptr_t nativeCocos = 0;
std::vector<Patch*> visibilityPatches;
Hook* batchDrawHook = nullptr;
bool visibilityPatchesActive = false;

void toggleVisibilityPatches(bool enabled) {
    if (visibilityPatchesActive == enabled) return;
    for (auto* patch : visibilityPatches) {
        if (patch->isEnabled() != enabled) (void)patch->toggle(enabled);
    }
    if (batchDrawHook && batchDrawHook->isEnabled() != enabled) {
        if (enabled) (void)batchDrawHook->enable();
        else (void)batchDrawHook->disable();
    }
    visibilityPatchesActive = enabled;
}

bool denseEditor(LevelEditorLayer* editor) {
    if (nativeViewportForComparison || !editor || !feather::editor::enabled(editor) ||
        editor->m_playbackMode != PlaybackMode::Not || !editor->m_objectLayer ||
        editor->m_objectLayer->getScale() > 0.51f) return false;
    const auto* ui = editor->m_editorUI;
    return ui && !ui->m_selectedObject && (!ui->m_selectedObjects || !ui->m_selectedObjects->data->num);
}

uintptr_t cocosBase() {
    static const auto address = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"libcocos2d.dll"));
    return address;
}

auto virtualEntry(const void* object, size_t offset) {
    return (*static_cast<const uintptr_t* const*>(object))[offset / sizeof(uintptr_t)];
}

struct SpriteFields : CCSprite {
    static constexpr auto children = &SpriteFields::m_pChildren;
    static constexpr auto dirty = &SpriteFields::m_bDirty;
    static constexpr auto position = &SpriteFields::m_obPosition;
};

void updateBatchChildren(const CCArray* children, uintptr_t cocos) {
    if (!children) return;
    const auto& data = *children->data;
    for (unsigned i = 0; i < data.num; ++i) {
        auto* node = static_cast<CCNode*>(data.arr[i]);
        if (!node) break;
        if (virtualEntry(node, 0x310) == cocos + 0x907b0 &&
            virtualEntry(node, 0x410) == cocos + 0x4a330 &&
            !(static_cast<CCSprite*>(node)->*SpriteFields::dirty)) {

            const auto* descendants = node->*SpriteFields::children;
            if (descendants && descendants->data->num) updateBatchChildren(descendants, cocos);
        } else {
            node->updateTransform();
        }
    }
}

struct HsvResult {
    std::array<uint32_t, 4> key;
    ccColor3B color;
    uint64_t pass;
};

thread_local std::array<HsvResult, 4096> hsvResults{};

template<class Modify>
void requireStock(Modify& self, std::string_view suffix, uintptr_t begin, uintptr_t end, uint64_t hash) {
    if (matchesNativeCode(begin, end, hash)) return;
    for (auto& [name, hook] : self.m_hooks) {
        if (name.ends_with(suffix)) hook->setAutoEnable(false);
    }
}
}

class $modify(EditorVisibilityLayer, LevelEditorLayer) {
    struct Fields {
        ~Fields() {
            toggleVisibilityPatches(false);
        }
    };

    void updateVisibility(float dt) {
        const bool fast = denseEditor(this);
        if (fast) (void)m_fields.self();
        toggleVisibilityPatches(fast);
        if (!fast) return LevelEditorLayer::updateVisibility(dt);
        struct Scope {
            LevelEditorLayer* previous;
            ~Scope() { updatingEditor = previous; }
        } scope{std::exchange(updatingEditor, this)};
        ++visibilityPass;
        LevelEditorLayer::updateVisibility(dt);
    }
};

namespace {
    ccColor3B transformColor(const ccColor3B& color, ccHSVValue hsv) {
        if (!updatingEditor) return GameToolbox::transformColor(color, hsv);
        const uint32_t rgb = color.r | (color.g << 8) | (color.b << 16);
        const std::array key{std::bit_cast<uint32_t>(hsv.h), std::bit_cast<uint32_t>(hsv.s),
                             std::bit_cast<uint32_t>(hsv.v),
                             rgb | (static_cast<uint32_t>(hsv.absoluteSaturation) << 24) |
                                   (static_cast<uint32_t>(hsv.absoluteBrightness) << 25)};
        uint32_t hash = key[0] ^ std::rotl(key[1], 11) ^ std::rotl(key[2], 21) ^ key[3];
        hash = (hash ^ (hash >> 16)) * 0x7feb352du;
        auto& entry = hsvResults[(hash ^ (hash >> 15)) & (hsvResults.size() - 1)];
        if (entry.pass == visibilityPass && entry.key == key) return entry.color;
        const auto result = GameToolbox::transformColor(color, hsv);
        entry = {.key = key, .color = result, .pass = visibilityPass};
        return result;
    }

    void updateStartPos(GameObject* object) {
        if (virtualEntry(object, 0xc8) == nativeCocos + 0x3550) {
            const auto& position = object->*SpriteFields::position;
            const auto& start = object->m_startPosition;
            if (static_cast<float>(position.x - (object->m_positionX - start.x)) == start.x &&
                static_cast<float>(position.y - (object->m_positionY - start.y)) == start.y) return;
        }
        object->updateStartPos();
    }

bool spriteAlreadyAt(CCSprite* sprite, const CCPoint& position) {
    return virtualEntry(sprite, 0xb8) == nativeCocos + 0x8f850 &&
           (sprite->*SpriteFields::position).x == position.x && (sprite->*SpriteFields::position).y == position.y;
}

void restoreStartPosition(GameObject* object) {
    if (updatingEditor && virtualEntry(object, 0x4b8) == nativeGame + 0x208e40 &&
        virtualEntry(object, 0xb8) == nativeGame + 0x294d10 &&
        !object->m_hasFollower && !object->m_particle) {
        const auto& position = object->m_startPosition;
        const auto& current = object->*SpriteFields::position;
        if (current.x == position.x && current.y == position.y &&
            (!object->m_glowSprite || spriteAlreadyAt(object->m_glowSprite, position)) &&
            (!object->m_colorSprite || object->m_colorSpriteLocked || spriteAlreadyAt(object->m_colorSprite, position))) {
            return;
        }
    }
    const auto start = object->getStartPos();
    object->setPosition(start);
}

struct CallGroup {
    uintptr_t target;
    uintptr_t end;
    uint64_t signature;
    uintptr_t callback;
    std::initializer_list<uintptr_t> sites;
};

const CallGroup calls[]{
    {0x365fb0, 0x366100, 0x4120976b076bf46eull, reinterpret_cast<uintptr_t>(&gd_opti_editor_color_sprite),
     {0x3f6529, 0x3f6a74, 0x3f6ace, 0x3f6b46, 0x3f6cbe, 0x3f6e3d, 0x3f7123}},
    {0x6f4e0, 0x6f780, 0xf6141aa1e230d924ull, reinterpret_cast<uintptr_t>(&transformColor),
     {0x3f65ba, 0x3f6c86, 0x3f6dff, 0x3f70e9}},
    {0x28d7a0, 0x28d876, 0xe2a1addb67351f4cull, reinterpret_cast<uintptr_t>(&updateStartPos),
     {0x3f66de}},
};

std::vector<Patch*> installEditorCalls() {
    const auto gd = base::get(), cocos = cocosBase();
    if (!cocos || !matchesNativeCode(cocos + 0x3550, cocos + 0x3558, 0x9a1c9a3e11bc9c5cull) ||
        !matchesNativeCode(gd + 0x3f6400, gd + 0x3f741e, 0xb34463a679af6955ull)) return {};
    std::vector<Patch*> patches;
    patches.reserve(18);
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const auto granularity = info.dwAllocationGranularity;
    const auto limit = gd + 0x40000000;
    auto next = gd + 0x1000000;
    constexpr size_t thunkSize = 16;
    constexpr size_t codeSize = (std::size(calls) + 1) * thunkSize;
    uint8_t* code = nullptr;
    while (next < limit) {
        MEMORY_BASIC_INFORMATION memory{};
        if (!VirtualQuery(reinterpret_cast<void*>(next), &memory, sizeof(memory))) return {};
        const auto end = reinterpret_cast<uintptr_t>(memory.BaseAddress) + memory.RegionSize;
        const auto aligned = (next + granularity - 1) & ~(static_cast<uintptr_t>(granularity) - 1);
        if (memory.State == MEM_FREE && aligned + codeSize <= end) {
            code = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(aligned), codeSize,
                                                      MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (code) break;
        }
        next = end;
    }
    if (!code) return {};
    const auto writeThunk = [&](size_t i, uintptr_t callback) {
        auto* entry = code + i * thunkSize;
        const std::array<uint8_t, 6> jump{0xff, 0x25, 0, 0, 0, 0};
        std::memcpy(entry, jump.data(), jump.size());
        std::memcpy(entry + jump.size(), &callback, sizeof(uintptr_t));
    };
    for (size_t i = 0; i < std::size(calls); ++i) {
        writeThunk(i, calls[i].callback);
    }
    writeThunk(std::size(calls), reinterpret_cast<uintptr_t>(&restoreStartPosition));
    DWORD protection = 0;
    if (!VirtualProtect(code, codeSize, PAGE_EXECUTE_READ, &protection) ||
        !FlushInstructionCache(GetCurrentProcess(), code, codeSize)) {
        VirtualFree(code, 0, MEM_RELEASE);
        return {};
    }
    nativeGame = gd;
    nativeCocos = cocos;
    gd_opti_editor_color_sprite_native = gd + 0x365fb0;
    for (size_t i = 0; i < std::size(calls); ++i) {
        const auto& group = calls[i];
        if (!matchesNativeCode(gd + group.target, gd + group.end, group.signature)) continue;
        for (const auto site : group.sites) {
            const auto origin = gd + site;
            const auto thunk = reinterpret_cast<uintptr_t>(code + i * thunkSize);
            const auto displacement = static_cast<int32_t>(thunk - (origin + 5));
            std::array<uint8_t, 5> call{0xe8};
            std::memcpy(call.data() + 1, &displacement, sizeof(displacement));
            auto patch = Mod::get()->patch(reinterpret_cast<void*>(origin), call);
            if (patch.isOk()) patches.push_back(patch.unwrap());
        }
    }
    const auto installJump = [&](uintptr_t first, uintptr_t end, void (*callback)()) {
        std::array<uint8_t, 15> jump;
        jump.fill(0x90);
        jump[0] = 0x48;
        jump[1] = 0xb8;
        const auto entry = reinterpret_cast<uintptr_t>(callback);
        std::memcpy(jump.data() + 2, &entry, sizeof(entry));
        jump[10] = 0xff;
        jump[11] = 0xe0;
        auto patch = Mod::get()->patch(reinterpret_cast<void*>(gd + first), std::span(jump).first(end - first));
        if (patch.isOk()) patches.push_back(patch.unwrap());
    };
    gd_opti_editor_visibility_resume = gd + 0x3f66d0;
    installJump(0x3f66c4, 0x3f66d0, &gd_opti_editor_visibility_prefetch);
    if (matchesNativeCode(gd + 0x36b2c0, gd + 0x36b37d, 0xde27f9db327b1e26ull)) {
        constexpr uintptr_t first[]{0x3f6cdb, 0x3f7140};
        constexpr uintptr_t native[]{0x3f6ce7, 0x3f714c};
        constexpr uintptr_t skip[]{0x3f6d3c, 0x3f71a2};
        constexpr void (*entries[])(){&gd_opti_editor_opacity_base, &gd_opti_editor_opacity_detail};
        for (size_t i = 0; i < std::size(first); ++i) {
            gd_opti_editor_opacity_native[i] = gd + native[i];
            gd_opti_editor_opacity_skip[i] = gd + skip[i];
            installJump(first[i], native[i], entries[i]);
        }
    }
    if (matchesNativeCode(gd + 0x36c350, gd + 0x36c4e6, 0x97fad00900a3bdf6ull)) {
        gd_opti_editor_pulse_native = gd + 0x3f6b97;
        gd_opti_editor_pulse_skip = gd + 0x3f6c13;
        installJump(0x3f6b89, 0x3f6b97, &gd_opti_editor_pulse_base);
    }
    if (matchesNativeCode(gd + 0x208e40, gd + 0x208e58, 0xe537ffbce493f458ull) &&
        matchesNativeCode(gd + 0x294d10, gd + 0x294e84, 0x4ccde87bc93d0e39ull) &&
        matchesNativeCode(cocos + 0x8f850, cocos + 0x8f8c2, 0xbb838f53059df929ull)) {
        const auto thunk = reinterpret_cast<uintptr_t>(code + std::size(calls) * thunkSize);
        for (const auto site : {0x3f66e3u, 0x3f72ebu}) {
            const auto origin = gd + site;
            const auto displacement = static_cast<int32_t>(thunk - (origin + 8));
            std::array<uint8_t, 28> patchBytes;
            patchBytes.fill(0x90);

            patchBytes[0] = 0x48;
            patchBytes[1] = 0x8b;
            patchBytes[2] = 0xcf;
            patchBytes[3] = 0xe8;
            std::memcpy(patchBytes.data() + 4, &displacement, sizeof(displacement));
            auto patch = Mod::get()->patch(reinterpret_cast<void*>(origin), patchBytes);
            if (patch.isOk()) patches.push_back(patch.unwrap());
        }
    }
    if (patches.empty()) VirtualFree(code, 0, MEM_RELEASE);
    return patches;
}
}

void feather::editor::configureVisibility(bool enabled) {
    static bool attempted = false;
    if (enabled && !std::exchange(attempted, true)) {
        visibilityPatches = installEditorCalls();
        visibilityPatchesActive = !visibilityPatches.empty();
    }
    toggleVisibilityPatches(false);
    if (enabled && Mod::get()->getLaunchFlag("profile-editor")) {
        log::info("Level editor visibility fast path: nativeCalls={}", visibilityPatches.size());
    }
}

void feather::editor::useNativeViewportForComparison(bool native) {
    nativeViewportForComparison = native;
}

class $modify(EditorViewportBatch, CCSpriteBatchNode) {
    static void onModify(auto& self) {
        const auto cocos = cocosBase();
        if (!cocos) {
            for (auto& [name, hook] : self.m_hooks) hook->setAutoEnable(false);
            return;
        }
        for (auto& [name, hook] : self.m_hooks) {
            if (name.ends_with("::draw")) {
                hook->setAutoEnable(false);
                batchDrawHook = hook.get();
            }
        }
        requireStock(self, "::draw", cocos + 0x915df, cocos + 0x916a7, 0x9760b94ce1a1ffeaull);
        requireStock(self, "::draw", cocos + 0x907b0, cocos + 0x90ea2, 0x47b72f6a96ae4056ull);
        requireStock(self, "::draw", cocos + 0x5840, cocos + 0x589e, 0x46f752cd9e7b5c00ull);
        requireStock(self, "::draw", cocos + 0x4a330, cocos + 0x4a338, 0x63b15745a2378251ull);
        if (!matchesNativeCode(cocos + 0x915df, cocos + 0x916a7, 0x9760b94ce1a1ffeaull) ||
            !matchesNativeCode(cocos + 0x907b0, cocos + 0x90ea2, 0x47b72f6a96ae4056ull) ||
            !matchesNativeCode(cocos + 0x5840, cocos + 0x589e, 0x46f752cd9e7b5c00ull) ||
            !matchesNativeCode(cocos + 0x4a330, cocos + 0x4a338, 0x63b15745a2378251ull)) {
            batchDrawHook = nullptr;
        }
        (void)self.setHookPriority("cocos2d::CCSpriteBatchNode::draw", Priority::Late);
    }

    void draw() {
        auto* editor = LevelEditorLayer::get();
        if (!denseEditor(editor) || !m_pChildren || m_pChildren->data->num < 256) {
            return CCSpriteBatchNode::draw();
        }
        auto* ancestor = getParent();
        while (ancestor && ancestor != editor && ancestor != editor->m_objectLayer) ancestor = ancestor->getParent();
        if (ancestor != editor->m_objectLayer || !m_pobTextureAtlas) return CCSpriteBatchNode::draw();
        if (!m_pobTextureAtlas->getTotalQuads()) return;

        CC_NODE_DRAW_SETUP();
        updateBatchChildren(m_pChildren, cocosBase());
        ccGLBlendFunc(m_blendFunc.src, m_blendFunc.dst);
        m_pobTextureAtlas->drawQuads();
    }
};
