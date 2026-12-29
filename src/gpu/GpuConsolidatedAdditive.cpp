#include "GpuConsolidatedAdditive.hpp"
#ifndef FEATHER_MOBILE_REPLAY

#include "GpuStaticRenderer.hpp"
#include "OverdrawHeatmap.hpp"

#include <Geode/Geode.hpp>

#include <algorithm>
#include <cmath>
#include <utility>

using namespace geode::prelude;

namespace gdopti::gpu {

bool GpuConsolidatedAdditive::canDefer(const NodeBatchGroup& group, const GLint viewport[4]) const {
    if (!enabled_ || isOverdrawHeatmapActive()) return false;
    if (group.nativeOnly || !group.spriteCount || !group.hasDraws()) return false;
    if (group.blend.dst != GL_ONE) return false;
    if (viewport[2] <= 1 || viewport[3] <= 1) return false;

    if (auto* view = CCEGLView::get()) {
        const auto frame = view->getFrameSize();
        if (frame.width > 0.0f && static_cast<float>(viewport[2]) <= frame.width * 0.60f) {
            ++stats_.skippedSmallViewport;
            return false;
        }
    }
    return true;
}

bool GpuConsolidatedAdditive::initCompositeProgram() {
    if (program_) return true;
    constexpr const char* vertexSrc = R"GLSL(#version 130
out vec2 uv;
void main() {
    uv = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
)GLSL";
    constexpr const char* fragmentSrc = R"GLSL(#version 130
uniform sampler2D u_tex;
in vec2 uv;
out vec4 color;
void main() {
    // RGB was already pre-weighted by GL_SRC_ALPHA (or GL_ONE) during accumulation.
    // Composite with GL_ONE, GL_ONE and leave destination alpha untouched.
    color = vec4(texture(u_tex, uv).rgb, 0.0);
}
)GLSL";

    const auto compile = [](GLenum type, const char* src) -> GLuint {
        const GLuint sh = glCreateShader(type);
        if (!sh) return 0;
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        GLint ok = GL_FALSE;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (ok != GL_TRUE) {
            glDeleteShader(sh);
            return 0;
        }
        return sh;
    };

    const GLuint vs = compile(GL_VERTEX_SHADER, vertexSrc);
    const GLuint fs = compile(GL_FRAGMENT_SHADER, fragmentSrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return false;
    }

    program_ = glCreateProgram();
    glAttachShader(program_, vs);
    glAttachShader(program_, fs);
    glLinkProgram(program_);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = GL_FALSE;
    glGetProgramiv(program_, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        glDeleteProgram(std::exchange(program_, 0));
        return false;
    }
    const GLint texLoc = glGetUniformLocation(program_, "u_tex");
    if (texLoc >= 0) {
        GLint prevProg = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
        glUseProgram(program_);
        glUniform1i(texLoc, 0);
        glUseProgram(static_cast<GLuint>(prevProg));
    }
    if (!emptyVao_) glGenVertexArrays(1, &emptyVao_);
    return emptyVao_ != 0;
}

bool GpuConsolidatedAdditive::ensureResources(GLsizei targetW, GLsizei targetH, GLint restoreFbo) {
    const GLsizei wantW = std::max<GLsizei>(1, targetW / 2);
    const GLsizei wantH = std::max<GLsizei>(1, targetH / 2);
    if (complete_ && wantW == halfW_ && wantH == halfH_) return true;

    if (!initCompositeProgram()) return false;
    if (!fbo_) glGenFramebuffers(1, &fbo_);
    if (!colorTex_) glGenTextures(1, &colorTex_);
    if (!depthRb_) glGenRenderbuffers(1, &depthRb_);
    if (!fbo_ || !colorTex_ || !depthRb_) return false;

    halfW_ = wantW;
    halfH_ = wantH;

    GLint savedRb = 0, savedTex = 0, activeTex = 0;
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &savedRb);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTex);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedTex);

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
    glBindTexture(GL_TEXTURE_2D, colorTex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glBindRenderbuffer(GL_RENDERBUFFER, depthRb_);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, halfW_, halfH_);
    glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthRb_);

    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, halfW_, halfH_, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorTex_, 0);
    complete_ = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(restoreFbo));
    glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(savedRb));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(savedTex));
    glActiveTexture(static_cast<GLenum>(activeTex));
    return complete_;
}

bool GpuConsolidatedAdditive::beginAccumulate(uint32_t frameId, GLint targetFbo, const GLint targetViewport[4], bool targetScissorOn,
                                              bool hasDepthBlockers, bool depthFlipped,
                                              const std::function<void()>& drawBlockersFn,
                                              GLuint restoreVao) {
    if (active_ && (targetFbo_ != targetFbo ||
                    targetViewport_[0] != targetViewport[0] || targetViewport_[1] != targetViewport[1] ||
                    targetViewport_[2] != targetViewport[2] || targetViewport_[3] != targetViewport[3])) {
        flush(targetFbo, restoreVao);
    }

    if (!ensureResources(targetViewport[2], targetViewport[3], targetFbo)) return false;

    const bool scissorOn = targetScissorOn;
    std::array<GLint, 4> scissorBox{};
    if (scissorOn) glGetIntegerv(GL_SCISSOR_BOX, scissorBox.data());

    const auto applyScaledScissor = [&] {
        if (!scissorOn) return;
        const double sx = static_cast<double>(halfW_) / static_cast<double>(std::max(1, targetViewport[2]));
        const double sy = static_cast<double>(halfH_) / static_cast<double>(std::max(1, targetViewport[3]));
        const GLint rx = static_cast<GLint>(std::floor((scissorBox[0] - targetViewport[0]) * sx));
        const GLint ry = static_cast<GLint>(std::floor((scissorBox[1] - targetViewport[1]) * sy));
        const GLint rw = static_cast<GLint>(std::ceil(scissorBox[2] * sx));
        const GLint rh = static_cast<GLint>(std::ceil(scissorBox[3] * sy));
        glScissor(std::clamp(rx, 0, halfW_), std::clamp(ry, 0, halfH_),
                  std::clamp(rw, 0, halfW_), std::clamp(rh, 0, halfH_));
    };

    if (!active_) {
        targetFbo_ = targetFbo;
        targetViewport_ = {targetViewport[0], targetViewport[1], targetViewport[2], targetViewport[3]};
        targetScissorEnabled_ = scissorOn;
        targetScissorBox_ = scissorBox;
        depthActive_ = false;
        depthFlipped_ = depthFlipped;

        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
        glViewport(0, 0, halfW_, halfH_);
        if (scissorOn) glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        if (scissorOn) {
            glEnable(GL_SCISSOR_TEST);
            applyScaledScissor();
        }
        if (hasDepthBlockers && drawBlockersFn) {
            if (depthPopulatedFrame_ != frameId || depthPopulatedFbo_ != targetFbo) {
                drawBlockersFn();
                depthPopulatedFrame_ = frameId;
                depthPopulatedFbo_ = targetFbo;
                ++stats_.depthMaskedPasses;
            }
            depthActive_ = true;
        }
        active_ = true;
    } else {
        targetScissorEnabled_ = scissorOn;
        targetScissorBox_ = scissorBox;
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
        glViewport(0, 0, halfW_, halfH_);
        if (scissorOn) applyScaledScissor();
    }

    if (depthActive_) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(depthFlipped_ ? GL_GREATER : GL_LESS);
        glDepthMask(GL_FALSE);
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    return true;
}

void GpuConsolidatedAdditive::endBatch(GLint targetFbo, const GLint targetViewport[4]) {
    if (depthActive_) {
        glDisable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glDepthMask(GL_TRUE);
    }
    if (targetScissorEnabled_) {
        glScissor(targetScissorBox_[0], targetScissorBox_[1], targetScissorBox_[2], targetScissorBox_[3]);
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(targetFbo));
    glViewport(targetViewport[0], targetViewport[1], targetViewport[2], targetViewport[3]);
    ++stats_.batchesDeferred;
}

void GpuConsolidatedAdditive::flush(GLint currentFbo, GLuint restoreVao) {
    if (!active_) return;
    active_ = false;

    std::array<GLint, 4> prevViewport{};
    const bool switchFbo = currentFbo != targetFbo_;
    if (switchFbo) {
        glGetIntegerv(GL_VIEWPORT, prevViewport.data());
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(targetFbo_));
        glViewport(targetViewport_[0], targetViewport_[1], targetViewport_[2], targetViewport_[3]);
    }

    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    ccGLBlendFunc(GL_ONE, GL_ONE);
    ccGLUseProgram(program_);
    ccGLBindTexture2D(colorTex_);
    glBindVertexArray(emptyVao_);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(restoreVao);

    if (switchFbo) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(currentFbo));
        glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
    }
    ++stats_.flushes;
}

void GpuConsolidatedAdditive::reset() {
    active_ = false;
    complete_ = false;
    depthActive_ = false;
    depthFlipped_ = false;
    depthPopulatedFrame_ = UINT32_MAX;
    depthPopulatedFbo_ = -1;
    halfW_ = 0;
    halfH_ = 0;
    if (fbo_) glDeleteFramebuffers(1, &fbo_);
    if (colorTex_) ccGLDeleteTexture(colorTex_);
    if (depthRb_) glDeleteRenderbuffers(1, &depthRb_);
    if (program_) glDeleteProgram(program_);
    if (emptyVao_) glDeleteVertexArrays(1, &emptyVao_);
    fbo_ = colorTex_ = depthRb_ = program_ = emptyVao_ = 0;
    enabled_ = false;
    stats_ = {};
}

}
#endif
