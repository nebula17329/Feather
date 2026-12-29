#pragma once

#include "../gpu/AppleMetal.hpp"
#ifdef GEODE_IS_MACOS
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#define FEATHER_GL_HIGHP "#version 120\n"
#else
#ifdef GEODE_IS_ANDROID
#include "../android/AndroidGles.hpp"
#else
#include <OpenGLES/ES2/gl.h>
#include <OpenGLES/ES2/glext.h>
#endif
#define FEATHER_GL_HIGHP "#version 100\nprecision highp float;\n"
#endif

#include <array>
#include <cmath>
#include <string_view>

namespace gdopti::ios::gles {

inline GLint integer(GLenum name) {
    GLint value = 0;
    glGetIntegerv(name, &value);
    return value;
}

inline bool hasExtension(std::string_view name) {
    auto* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (!extensions) return false;
    std::string_view list(extensions);
    while (!list.empty()) {
        auto end = list.find(' ');
        if (list.substr(0, end) == name) return true;
        if (end == list.npos) break;
        list.remove_prefix(end + 1);
    }
    return false;
}

#ifdef GEODE_IS_MACOS
inline constexpr GLenum vaoBinding = GL_VERTEX_ARRAY_BINDING_APPLE;
inline constexpr auto genVertexArrays = glGenVertexArraysAPPLE;
inline constexpr auto bindVertexArray = glBindVertexArrayAPPLE;
inline constexpr auto deleteVertexArrays = glDeleteVertexArraysAPPLE;
inline bool hasVao() { return hasExtension("GL_APPLE_vertex_array_object"); }
inline bool hasFramebuffer() { return hasExtension("GL_ARB_framebuffer_object"); }
inline bool hasParticleUniforms() { return integer(GL_MAX_VERTEX_UNIFORM_COMPONENTS) >= 256; }
inline constexpr bool wideIndices() { return true; }
inline constexpr GLenum packedDepth = GL_DEPTH24_STENCIL8;
#elif defined(GEODE_IS_ANDROID)
using gdopti::gles::api;
static_assert(GL_VERTEX_ARRAY_BINDING == GL_VERTEX_ARRAY_BINDING_OES);
inline constexpr GLenum vaoBinding = GL_VERTEX_ARRAY_BINDING;
inline bool hasVao() { return api().vao(); }
inline void genVertexArrays(GLsizei n, GLuint* ids) { if (hasVao()) api().genVao(n, ids); }
inline void bindVertexArray(GLuint id) { if (hasVao()) api().bindVao(id); }
inline void deleteVertexArrays(GLsizei n, const GLuint* ids) { if (hasVao()) api().deleteVao(n, ids); }
inline bool hasFramebuffer() { return api().context != EGL_NO_CONTEXT; }
inline bool hasParticleUniforms() { return integer(GL_MAX_VERTEX_UNIFORM_VECTORS) >= 64; }
inline bool wideIndices() { return api().wide; }
inline constexpr GLenum packedDepth = GL_DEPTH24_STENCIL8;
#else
inline constexpr GLenum vaoBinding = GL_VERTEX_ARRAY_BINDING_OES;
inline constexpr auto genVertexArrays = glGenVertexArraysOES;
inline constexpr auto bindVertexArray = glBindVertexArrayOES;
inline constexpr auto deleteVertexArrays = glDeleteVertexArraysOES;
inline bool hasVao() { return hasExtension("GL_OES_vertex_array_object"); }
inline constexpr bool hasFramebuffer() { return true; }
inline bool hasParticleUniforms() { return integer(GL_MAX_VERTEX_UNIFORM_VECTORS) >= 64; }
inline bool wideIndices() { return hasExtension("GL_OES_element_index_uint"); }
inline constexpr GLenum packedDepth = GL_DEPTH24_STENCIL8_OES;
#endif

inline constexpr auto vertexShader = FEATHER_GL_HIGHP R"glsl(attribute vec2 a_pos;
varying vec2 uv;
void main() {
    uv = a_pos * 0.5 + 0.5;
    gl_Position = vec4(a_pos, 0.0, 1.0);
}
)glsl";

struct Triangle {
#ifdef GEODE_IS_ANDROID
    EGLContext owner = EGL_NO_CONTEXT;
    bool stale() const { return owner && owner != eglGetCurrentContext(); }
#endif
    GLuint vao = 0, vbo = 0;

    bool initialize() {
        if (!hasVao() || !hasFramebuffer()) return false;
#ifdef GEODE_IS_ANDROID
        owner = eglGetCurrentContext();
#endif

        (void)glGetError();
        const auto oldVao = integer(vaoBinding);
        const auto oldBuffer = integer(GL_ARRAY_BUFFER_BINDING);
        genVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        if (!vao || !vbo) {
            release();
            return false;
        }
        constexpr GLfloat vertices[]{-1, -1, 3, -1, -1, 3};
        bindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        bindVertexArray(oldVao);
        glBindBuffer(GL_ARRAY_BUFFER, oldBuffer);
        if (glGetError() == GL_NO_ERROR) return true;
        release();
        return false;
    }

    void draw() const {
        bindVertexArray(vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    void release() {
        if (vao) deleteVertexArrays(1, &vao);
        if (vbo) glDeleteBuffers(1, &vbo);
        *this = {};
    }
};

struct Destination {
    GLint draw = 0;
#if defined(GEODE_IS_MACOS) || defined(GEODE_IS_ANDROID)
    GLint read = 0;
#endif
    std::array<GLint, 4> viewport{}, scissor{};

    void capture() {
        draw = integer(GL_FRAMEBUFFER_BINDING);
#ifdef GEODE_IS_MACOS
        read = integer(GL_READ_FRAMEBUFFER_BINDING);
#elif defined(GEODE_IS_ANDROID)
        read = api().major >= 3 ? integer(GL_READ_FRAMEBUFFER_BINDING) : draw;
#endif
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        glGetIntegerv(GL_SCISSOR_BOX, scissor.data());
    }

    void redirect(GLuint fbo, GLsizei width, GLsizei height) const {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glViewport(0, 0, width, height);
        const auto scale = [&](int axis, int coord, int extent) {
            return static_cast<GLint>(std::lround(double(coord - viewport[axis]) * extent / viewport[axis + 2]));
        };
        const int x = scale(0, scissor[0], width);
        const int y = scale(1, scissor[1], height);
        glScissor(x, y, scale(0, scissor[0] + scissor[2], width) - x,
                        scale(1, scissor[1] + scissor[3], height) - y);
    }

    void restoreFramebuffer() const {
        glBindFramebuffer(GL_FRAMEBUFFER, draw);
#if defined(GEODE_IS_MACOS) || defined(GEODE_IS_ANDROID)
        if (read != draw) glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
#endif
    }

    void restore() const {
        restoreFramebuffer();
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
    }
};

inline bool allocateColor(GLuint texture, GLsizei width, GLsizei height, GLint filter) {
    if (!texture) return false;
    (void)glGetError();
    const auto saved = integer(GL_TEXTURE_BINDING_2D);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, saved);
    return glGetError() == GL_NO_ERROR;
}

inline bool attachDepth(GLuint depth, GLsizei width, GLsizei height) {
    const auto saved = integer(GL_RENDERBUFFER_BINDING);
    glBindRenderbuffer(GL_RENDERBUFFER, depth);
    const auto tryFormat = [&](GLenum format) {
        glRenderbufferStorage(GL_RENDERBUFFER, format, width, height);
        if (glGetError() != GL_NO_ERROR) return false;
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                                  format == packedDepth ? depth : 0);
        return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    };
#ifdef GEODE_IS_MACOS

    const bool complete = tryFormat(packedDepth) || tryFormat(GL_DEPTH_COMPONENT24) ||
                          tryFormat(GL_DEPTH_COMPONENT16);
#elif defined(GEODE_IS_ANDROID)
    const bool complete = (api().packedDepth && tryFormat(packedDepth)) ||
                          (api().depth24 && tryFormat(GL_DEPTH_COMPONENT24)) ||
                          tryFormat(GL_DEPTH_COMPONENT16);
#else
    const bool complete =
        (hasExtension("GL_OES_packed_depth_stencil") && tryFormat(GL_DEPTH24_STENCIL8_OES)) ||
        (hasExtension("GL_OES_depth24") && tryFormat(GL_DEPTH_COMPONENT24_OES)) ||
        tryFormat(GL_DEPTH_COMPONENT16);
#endif
    glBindRenderbuffer(GL_RENDERBUFFER, saved);
    return complete;
}

struct CompositeState {
    static constexpr std::array<GLenum, 8> caps{
        GL_BLEND, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_CULL_FACE, GL_DITHER,
        GL_SAMPLE_ALPHA_TO_COVERAGE, GL_SAMPLE_COVERAGE, GL_SCISSOR_TEST
    };
    std::array<GLboolean, caps.size()> enabled{};
    std::array<GLboolean, 4> mask{};
    GLint program = integer(GL_CURRENT_PROGRAM);
    GLint vao = integer(vaoBinding);
    GLint active = integer(GL_ACTIVE_TEXTURE);
    std::array<GLint, 2> bindings{};

    CompositeState(GLuint frame, GLuint previous) {
        for (size_t i = 0; i < caps.size(); ++i) {
            enabled[i] = glIsEnabled(caps[i]);
            if (enabled[i]) glDisable(caps[i]);
        }
        glGetBooleanv(GL_COLOR_WRITEMASK, mask.data());
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        for (GLuint i = 0; i < bindings.size(); ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            bindings[i] = integer(GL_TEXTURE_BINDING_2D);
            glBindTexture(GL_TEXTURE_2D, i ? previous : frame);
        }
    }

    ~CompositeState() {
        bindVertexArray(vao);
        glUseProgram(program);
        for (GLuint i = 0; i < bindings.size(); ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, bindings[i]);
        }
        glActiveTexture(active);
        glColorMask(mask[0], mask[1], mask[2], mask[3]);
        for (size_t i = 0; i < caps.size(); ++i) {
            if (enabled[i]) glEnable(caps[i]);
        }
    }
};

}
