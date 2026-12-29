#pragma once

#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_WINDOWS
#include <Geode/cocos/platform/CCGL.h>
#include <array>
#include <cstdint>

namespace gdopti::gpu {
bool installParticleDrawBarriers(bool potato);
void removeParticleDrawBarriers();
void resetParticleStateTracking();
void beginParticleSceneTracking();
GLuint trackedParticleProgram();
GLuint trackedParticleVertexArray();

class ShaderStateQueryScope {
public:
    explicit ShaderStateQueryScope(bool enabled);
    ~ShaderStateQueryScope();

    ShaderStateQueryScope(const ShaderStateQueryScope&) = delete;
    ShaderStateQueryScope& operator=(const ShaderStateQueryScope&) = delete;

private:
    bool previous_;
};

GLuint particleDrawFramebuffer();

uint32_t framebufferDeletionCount();

struct PotatoFramebufferState {
    static constexpr uint8_t kScissor = 1u << 0;
    static constexpr uint8_t kBlend = 1u << 1;
    static constexpr uint8_t kDepth = 1u << 2;
    static constexpr uint8_t kStencil = 1u << 3;
    static constexpr uint8_t kCull = 1u << 4;

    GLuint draw = 0;
    std::array<GLint, 4> viewport{};
    std::array<GLint, 4> scissor{};
    uint8_t capabilities = 0;
};

const PotatoFramebufferState* potatoFramebufferState();
void setPotatoRasterScale(GLuint target, const std::array<GLint, 4>& viewport, GLsizei width, GLsizei height);
void restorePotatoRaster();
void trackedPotatoViewport(GLint x, GLint y, GLsizei width, GLsizei height);
void trackedPotatoScissor(GLint x, GLint y, GLsizei width, GLsizei height);
}

#endif
