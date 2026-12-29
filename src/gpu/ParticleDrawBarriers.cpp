#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_WINDOWS
#include "ParticleDrawBarriers.hpp"
#include "ParticleBatch.hpp"
#include "GLFunctions.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>
#include <windows.h>

namespace {

struct DispatchSlot {
    void* address;
    PROC original;
    PROC wrapper;

    bool write(PROC target) const {
        DWORD protection;
        if (!VirtualProtect(address, sizeof(target), PAGE_READWRITE, &protection)) return false;
        std::memcpy(address, &target, sizeof(target));
        DWORD ignored;
        VirtualProtect(address, sizeof(target), protection, &ignored);
        return true;
    }

    PROC current() const {
        PROC target;
        std::memcpy(&target, address, sizeof(target));
        return target;
    }
};

std::array<DispatchSlot, 64> slots;
size_t slotCount = 0;
thread_local GLuint trackedProgram = 0;
thread_local std::optional<GLuint> trackedVao;
bool tracksVertexArrays = false;
thread_local HGLRC shaderStateContext = nullptr;
thread_local std::optional<GLuint> trackedDrawFramebuffer;
std::atomic<uint32_t> framebufferDeletions{0};
thread_local std::optional<std::array<GLfloat, 4>> trackedClearColor;
thread_local bool useTrackedShaderState = false;
thread_local std::optional<gdopti::gpu::PotatoFramebufferState> potatoState;
thread_local GLuint potatoTarget = 0;
thread_local std::array<GLint, 4> potatoSource;
thread_local GLsizei potatoWidth = 0, potatoHeight = 0;

std::array<GLint, 4> scaledRectangle(const std::array<GLint, 4>& rect) {
    if (!potatoTarget || potatoState->draw != potatoTarget) return rect;
    const auto x = [](GLint value) {
        return static_cast<GLint>(std::lround(static_cast<double>(value - potatoSource[0]) * potatoWidth / potatoSource[2]));
    };
    const auto y = [](GLint value) {
        return static_cast<GLint>(std::lround(static_cast<double>(value - potatoSource[1]) * potatoHeight / potatoSource[3]));
    };
    const auto left = x(rect[0]), bottom = y(rect[1]);
    return {left, bottom, x(rect[0] + rect[2]) - left, y(rect[1] + rect[3]) - bottom};
}

uint8_t capabilityBit(GLenum cap) {
    using State = gdopti::gpu::PotatoFramebufferState;
    switch (cap) {
        case GL_SCISSOR_TEST: return State::kScissor;
        case GL_BLEND: return State::kBlend;
        case GL_DEPTH_TEST: return State::kDepth;
        case GL_STENCIL_TEST: return State::kStencil;
        case GL_CULL_FACE: return State::kCull;
        default: return 0;
    }
}

template <bool Cocos, bool Enable>
struct PotatoCapabilityBarrier {
    static inline decltype(&glEnable) original;

    static void APIENTRY call(GLenum cap) {
        if (gdopti::gpu::particleBarrierPending) gdopti::gpu::flushParticlesAtBarrier();
        if (const auto bit = capabilityBit(cap); bit && potatoState) {
            if constexpr (Enable) potatoState->capabilities |= bit;
            else potatoState->capabilities &= static_cast<uint8_t>(~bit);
        }
        original(cap);
    }
};

template <bool Cocos, bool Scissor>
struct RasterRectangle {
    static inline decltype(&glViewport) original;

    static void APIENTRY call(GLint x, GLint y, GLsizei width, GLsizei height) {
        if (gdopti::gpu::particleBarrierPending) gdopti::gpu::flushParticlesAtBarrier();
        const std::array rect{x, y, width, height};
        (Scissor ? potatoState->scissor : potatoState->viewport) = rect;
        const auto scaled = scaledRectangle(rect);
        original(scaled[0], scaled[1], scaled[2], scaled[3]);
    }
};

bool canTrackShaderState() {
    if (!shaderStateContext) return false;
    if (wglGetCurrentContext() == shaderStateContext) return true;
    trackedDrawFramebuffer.reset();
    trackedClearColor.reset();
    return false;
}

template <typename Tag, typename Function>
struct Barrier;

template <typename Tag, typename... Args>
struct Barrier<Tag, void(APIENTRY*)(Args...)> {
    using Function = void(APIENTRY*)(Args...);
    static inline Function original;

    static void APIENTRY call(Args... args) {
        if (gdopti::gpu::particleBarrierPending) gdopti::gpu::flushParticlesAtBarrier();
        original(args...);
    }
};

struct ProgramBarrier {
    static inline decltype(glUseProgram) original;

    static void APIENTRY call(GLuint program) {
        if (gdopti::gpu::particleBarrierPending) gdopti::gpu::flushParticlesAtBarrier();
        original(program);
        trackedProgram = program;
    }
};

struct VertexArrayBinding {
    static inline decltype(glBindVertexArray) original;

    static void APIENTRY call(GLuint vao) {
        original(vao);
        trackedVao = vao;
    }
};

struct VertexArrayDeletion {
    static inline decltype(glDeleteVertexArrays) original;

    static void APIENTRY call(GLsizei count, const GLuint* arrays) {
        original(count, arrays);
        trackedVao.reset();
    }
};

template <bool Extension, bool Potato, class EntryPoint>
struct FramebufferBinding {
    static inline EntryPoint original;

    static void APIENTRY call(GLenum target, GLuint framebuffer) {
        if (gdopti::gpu::particleBarrierPending) gdopti::gpu::flushParticlesAtBarrier();
        original(target, framebuffer);
        if ((target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) && canTrackShaderState()) {
            trackedDrawFramebuffer = framebuffer;
        }
        if constexpr (Potato) {
            if (target != GL_READ_FRAMEBUFFER) {
                const bool wasTarget = potatoTarget && potatoState->draw == potatoTarget;
                potatoState->draw = framebuffer;
                const bool isTarget = potatoTarget && potatoState->draw == potatoTarget;

                if (wasTarget != isTarget) {
                    const auto vp = scaledRectangle(potatoState->viewport);
                    const auto sc = scaledRectangle(potatoState->scissor);
                    if (auto fn = RasterRectangle<true, false>::original) fn(vp[0], vp[1], vp[2], vp[3]);
                    if (auto fn = RasterRectangle<true, true>::original) fn(sc[0], sc[1], sc[2], sc[3]);
                }
            }
        }
    }
};

template <bool Extension, bool Potato, class EntryPoint>
struct FramebufferDeletion {
    static inline EntryPoint original;

    static void APIENTRY call(GLsizei count, const GLuint* framebuffers) {
        if (gdopti::gpu::particleBarrierPending) gdopti::gpu::flushParticlesAtBarrier();
        original(count, framebuffers);
        ++framebufferDeletions;
        if constexpr (Potato) {
            for (GLsizei i = 0; i < count; ++i) {
                if (potatoState->draw == framebuffers[i]) potatoState->draw = 0;
            }
        }
        if (!trackedDrawFramebuffer || !*trackedDrawFramebuffer || !canTrackShaderState()) return;
        for (GLsizei i = 0; i < count; ++i) {
            if (framebuffers[i] == *trackedDrawFramebuffer) {
                trackedDrawFramebuffer = 0;
                break;
            }
        }
    }
};

struct CocosFramebufferQuery {
    static inline decltype(&glGetIntegerv) original;

    static void APIENTRY call(GLenum target, GLint* value) {
        if (target != GL_DRAW_FRAMEBUFFER_BINDING || !useTrackedShaderState || !canTrackShaderState()) {
            original(target, value);
            return;
        }
        if (!trackedDrawFramebuffer) {
            original(target, value);
            trackedDrawFramebuffer = static_cast<GLuint>(*value);
        } else {
            *value = static_cast<GLint>(*trackedDrawFramebuffer);
        }
    }
};

template <bool Cocos>
struct ClearColorCommand {
    static inline decltype(&glClearColor) original;

    static void APIENTRY call(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
        original(r, g, b, a);
        if (!canTrackShaderState()) return;
        const std::array color{r, g, b, a};

        if (std::ranges::all_of(color, [](float component) {
            return component >= 0.0f && component <= 1.0f && !std::signbit(component);
        })) {
            trackedClearColor = color;
        } else {
            trackedClearColor.reset();
        }
    }
};

struct CocosClearColorQuery {
    static inline decltype(&glGetFloatv) original;

    static void APIENTRY call(GLenum target, GLfloat* value) {
        if (target != GL_COLOR_CLEAR_VALUE || !useTrackedShaderState || !canTrackShaderState()) {
            original(target, value);
            return;
        }
        if (!trackedClearColor) {
            original(target, value);
            trackedClearColor = std::array{value[0], value[1], value[2], value[3]};
        } else {
            std::ranges::copy(*trackedClearColor, value);
        }
    }
};

template <typename Hook>
bool addSlot(void* address) {
    if (!address || slotCount == slots.size()) return false;
    DispatchSlot slot{address, nullptr, reinterpret_cast<PROC>(&Hook::call)};
    slot.original = slot.current();
    if (!slot.original) return false;
    Hook::original = reinterpret_cast<decltype(Hook::original)>(slot.original);
    if (!slot.write(slot.wrapper)) return false;
    slots[slotCount++] = slot;
    return true;
}

void* coreImport(HMODULE module, const char* name) {
    if (!module) return nullptr;
    const auto base = reinterpret_cast<std::byte*>(module);
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto pe = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto directory = pe->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress) return nullptr;

    for (auto entry = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
         entry->Name; ++entry) {
        if (_stricmp(reinterpret_cast<const char*>(base + entry->Name), "opengl32.dll") != 0 ||
            !entry->OriginalFirstThunk) continue;
        auto lookup = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + entry->OriginalFirstThunk);
        auto address = reinterpret_cast<IMAGE_THUNK_DATA*>(base + entry->FirstThunk);
        for (; lookup->u1.AddressOfData; ++lookup, ++address) {
            if (IMAGE_SNAP_BY_ORDINAL(lookup->u1.Ordinal)) continue;
            const auto symbol = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + lookup->u1.AddressOfData);
            if (std::strcmp(symbol->Name, name) == 0) return &address->u1.Function;
        }
    }
    return nullptr;
}

template <bool cocos>
bool installCore(HMODULE image, bool potato) {
#define CORE_GL(name, required)                                       \
    do {                                                              \
        struct Tag;                                                   \
        auto* address = coreImport(image, #name);                     \
        if (address ? !addSlot<Barrier<Tag, decltype(&name)>>(address) \
                    : (required)) return false;                       \
    } while (false)

    CORE_GL(glDrawArrays, true);
    CORE_GL(glDrawElements, cocos);
    CORE_GL(glClear, cocos);
    CORE_GL(glReadPixels, cocos);
    if (potato) {
        const auto viewport = coreImport(image, "glViewport");
        const auto scissor = coreImport(image, "glScissor");
        if ((viewport ? !addSlot<RasterRectangle<cocos, false>>(viewport) : cocos) ||
            (scissor ? !addSlot<RasterRectangle<cocos, true>>(scissor) : cocos)) return false;
    } else {
        CORE_GL(glViewport, cocos);
        CORE_GL(glScissor, cocos);
    }
    if (potato) {
        const auto enable = coreImport(image, "glEnable");
        const auto disable = coreImport(image, "glDisable");
        if (!enable || !addSlot<PotatoCapabilityBarrier<cocos, true>>(enable) ||
            !disable || !addSlot<PotatoCapabilityBarrier<cocos, false>>(disable)) return false;
    } else {
        CORE_GL(glEnable, true);
        CORE_GL(glDisable, true);
    }
    CORE_GL(glBlendFunc, cocos);
    CORE_GL(glBindTexture, cocos);
    CORE_GL(glDeleteTextures, cocos);
    CORE_GL(glTexImage2D, cocos);
    CORE_GL(glTexParameteri, cocos);
    CORE_GL(glDepthFunc, cocos);
    CORE_GL(glDepthMask, cocos);
    CORE_GL(glStencilFunc, cocos);
    CORE_GL(glStencilMask, cocos);
    CORE_GL(glStencilOp, cocos);
    CORE_GL(glColorMask, false);
    CORE_GL(glDrawBuffer, false);
    CORE_GL(glDepthRange, false);
    CORE_GL(glCullFace, false);
    CORE_GL(glFrontFace, false);

#undef CORE_GL
    return true;
}

}

bool gdopti::gpu::installParticleDrawBarriers(bool potato) {

    const auto cocos = GetModuleHandleW(L"libcocos2d.dll");
    if (potato) {
        auto& state = potatoState.emplace();
        GLint draw = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
        glGetIntegerv(GL_VIEWPORT, state.viewport.data());
        glGetIntegerv(GL_SCISSOR_BOX, state.scissor.data());
        state.draw = static_cast<GLuint>(draw);
        using State = gdopti::gpu::PotatoFramebufferState;
        uint8_t caps = 0;
        if (glIsEnabled(GL_SCISSOR_TEST)) caps |= State::kScissor;
        if (glIsEnabled(GL_BLEND)) caps |= State::kBlend;
        if (glIsEnabled(GL_DEPTH_TEST)) caps |= State::kDepth;
        if (glIsEnabled(GL_STENCIL_TEST)) caps |= State::kStencil;
        if (glIsEnabled(GL_CULL_FACE)) caps |= State::kCull;
        state.capabilities = caps;
    }
    if (!installCore<true>(cocos, potato) ||
        !installCore<false>(GetModuleHandleW(nullptr), potato)) return false;

#define EXT_GL(name)                                                     \
    do {                                                                 \
        struct Tag;                                                      \
        if (!addSlot<Barrier<Tag, decltype(name)>>(&name)) return false;  \
    } while (false)

    bool tracksExtension = false;
    const auto trackFramebuffers = [&]<bool Potato> {
        if (!addSlot<FramebufferBinding<false, Potato, decltype(glBindFramebuffer)>>(&glBindFramebuffer) ||
            !addSlot<FramebufferDeletion<false, Potato, decltype(glDeleteFramebuffers)>>(&glDeleteFramebuffers)) return false;
        const bool binds = !glBindFramebufferEXT ||
            addSlot<FramebufferBinding<true, Potato, decltype(glBindFramebufferEXT)>>(&glBindFramebufferEXT);
        const bool deletes = !glDeleteFramebuffersEXT ||
            addSlot<FramebufferDeletion<true, Potato, decltype(glDeleteFramebuffersEXT)>>(&glDeleteFramebuffersEXT);
        tracksExtension = binds && deletes;
        return !Potato || tracksExtension;
    };
    if (!(potato ? trackFramebuffers.operator()<true>() : trackFramebuffers.operator()<false>())) return false;

    if (tracksExtension && addSlot<CocosFramebufferQuery>(coreImport(cocos, "glGetIntegerv"))) {
        shaderStateContext = wglGetCurrentContext();
        if (potatoState) trackedDrawFramebuffer = potatoState->draw;
    }
    if (const auto address = coreImport(cocos, "glClearColor"); shaderStateContext && address) {
        const auto gameAddress = coreImport(GetModuleHandleW(nullptr), "glClearColor");
        if (addSlot<ClearColorCommand<true>>(address) &&
            (!gameAddress || addSlot<ClearColorCommand<false>>(gameAddress))) {
            addSlot<CocosClearColorQuery>(coreImport(cocos, "glGetFloatv"));
        }
    }
    EXT_GL(glFramebufferTexture2D);
    EXT_GL(glBlitFramebuffer);
    if (!addSlot<ProgramBarrier>(&glUseProgram)) return false;
    if (!addSlot<VertexArrayBinding>(&glBindVertexArray) ||
        !addSlot<VertexArrayDeletion>(&glDeleteVertexArrays)) return false;
    tracksVertexArrays = true;
    EXT_GL(glBlendColor);
    EXT_GL(glBlendEquation);
    EXT_GL(glBlendEquationSeparate);
    EXT_GL(glBlendFuncSeparate);

#undef EXT_GL
    return true;
}

void gdopti::gpu::removeParticleDrawBarriers() {
    while (slotCount) {
        const auto& slot = slots[--slotCount];
        if (slot.current() == slot.wrapper) slot.write(slot.original);
    }
    resetParticleStateTracking();
    tracksVertexArrays = false;
    shaderStateContext = nullptr;
    trackedDrawFramebuffer.reset();
    trackedClearColor.reset();
    potatoTarget = 0;
    potatoState.reset();
}

const gdopti::gpu::PotatoFramebufferState* gdopti::gpu::potatoFramebufferState() {
    return potatoState ? &*potatoState : nullptr;
}

void gdopti::gpu::setPotatoRasterScale(GLuint target, const std::array<GLint, 4>& viewport, GLsizei width, GLsizei height) {
    potatoTarget = target;
    potatoSource = viewport;
    potatoWidth = width;
    potatoHeight = height;
}

void gdopti::gpu::restorePotatoRaster() { potatoTarget = 0; }

void gdopti::gpu::trackedPotatoViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    if (potatoState) RasterRectangle<true, false>::call(x, y, width, height);
    else glViewport(x, y, width, height);
}

void gdopti::gpu::trackedPotatoScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    if (potatoState) RasterRectangle<true, true>::call(x, y, width, height);
    else glScissor(x, y, width, height);
}

void gdopti::gpu::resetParticleStateTracking() {
    trackedProgram = 0;
    trackedVao.reset();
}

void gdopti::gpu::beginParticleSceneTracking() {

    trackedProgram = 0;
}

GLuint gdopti::gpu::trackedParticleProgram() {
    return trackedProgram;
}

GLuint gdopti::gpu::trackedParticleVertexArray() {
    if (!trackedVao || !tracksVertexArrays) {
        GLint vao = 0;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        trackedVao = static_cast<GLuint>(vao);
    }
    return *trackedVao;
}

gdopti::gpu::ShaderStateQueryScope::ShaderStateQueryScope(bool enabled) :
    previous_(std::exchange(useTrackedShaderState, enabled)) {}

gdopti::gpu::ShaderStateQueryScope::~ShaderStateQueryScope() {
    useTrackedShaderState = previous_;
}

uint32_t gdopti::gpu::framebufferDeletionCount() {

    return shaderStateContext ? framebufferDeletions.load(std::memory_order_relaxed)
                              : framebufferDeletions.fetch_add(1, std::memory_order_relaxed) + 1;
}

GLuint gdopti::gpu::particleDrawFramebuffer() {
    const bool tracking = canTrackShaderState();
    if (trackedDrawFramebuffer && tracking) return *trackedDrawFramebuffer;
    GLint framebuffer = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);

    if (tracking) trackedDrawFramebuffer = static_cast<GLuint>(framebuffer);
    return static_cast<GLuint>(framebuffer);
}

#endif
