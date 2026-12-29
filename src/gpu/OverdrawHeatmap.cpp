#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_WINDOWS
#include "OverdrawHeatmap.hpp"
#include "GLFunctions.hpp"
#include "LivePixelDiff.hpp"
#include "ParticleBatch.hpp"
#include "ParticleDrawBarriers.hpp"
#include "PotatoShader.hpp"
#include "../MiniStatsHud.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/binding/ShaderLayer.hpp>
#include <Geode/binding/UILayer.hpp>
#include <Geode/modify/CCRenderTexture.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>

#include <algorithm>
#include <array>
#include <functional>
#include <string>
#include <vector>

#ifndef GL_DEPTH_STENCIL_TEXTURE_MODE
#define GL_DEPTH_STENCIL_TEXTURE_MODE 0x90EA
#endif
#ifndef GL_STENCIL_INDEX
#define GL_STENCIL_INDEX 0x1901
#endif
#ifndef GL_DEPTH_STENCIL
#define GL_DEPTH_STENCIL 0x84F9
#endif
#ifndef GL_UNSIGNED_INT_24_8
#define GL_UNSIGNED_INT_24_8 0x84FA
#endif
#ifndef GL_DEPTH24_STENCIL8
#define GL_DEPTH24_STENCIL8 0x88F0
#endif
#ifndef GL_DEPTH_STENCIL_ATTACHMENT
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#endif
#ifndef GL_STENCIL_ATTACHMENT
#define GL_STENCIL_ATTACHMENT 0x8D20
#endif
#ifndef GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE 0x8CD0
#endif

using namespace geode::prelude;

namespace {

constexpr const char* kFullVert = R"GLSL(
#version 430 core
out vec2 uv;
void main() {
    vec2 pos = vec2((gl_VertexID & 1) * 4.0 - 1.0, (gl_VertexID & 2) * 2.0 - 1.0);
    uv = pos * 0.5 + 0.5;
    gl_Position = vec4(pos, 0.0, 1.0);
}
)GLSL";

constexpr const char* kContinuousCompositeFrag = R"GLSL(
#version 430 core
uniform sampler2D worldTex;
uniform usampler2D mainStencilTex;
uniform usampler2D shaderStencilTex;
uniform ivec2 viewOrigin;
uniform vec2 viewSize;
uniform ivec2 mainSize;
uniform ivec2 shaderSize;
uniform int hasShaderStencil;
in vec2 uv;
out vec4 fragColor;

vec3 heatRamp(float t) {
    // Clean Unreal/Unity-style thermal overdraw ramp: dark navy -> teal -> green -> amber -> red -> white
    const vec3 stops[6] = vec3[6](
        vec3(0.04, 0.09, 0.24), // 1x: dark navy (calm background)
        vec3(0.03, 0.44, 0.66), // ~11x: cool teal
        vec3(0.14, 0.74, 0.36), // ~42x: emerald green
        vec3(0.96, 0.62, 0.06), // ~92x: warm amber
        vec3(0.94, 0.12, 0.14), // ~164x: hot crimson
        vec3(1.00, 1.00, 1.00)  // 256x+: pure white hotspot
    );
    float s = clamp(t, 0.0, 1.0) * 5.0;
    int i0 = min(int(floor(s)), 4);
    return mix(stops[i0], stops[i0 + 1], clamp(s - float(i0), 0.0, 1.0));
}

void main() {
    vec3 world = texture(worldTex, uv).rgb;
    float lum = dot(world, vec3(0.299, 0.587, 0.114));

    ivec2 mc = clamp(ivec2(gl_FragCoord.xy) - viewOrigin, ivec2(0), mainSize - 1);
    uint mainCount = texelFetch(mainStencilTex, mc, 0).r;
    uint total = mainCount;
    if (hasShaderStencil != 0 && shaderSize.x > 0 && shaderSize.y > 0) {
        ivec2 sc = clamp(ivec2(uv * vec2(shaderSize)), ivec2(0), shaderSize - 1);
        uint shCount = texelFetch(shaderStencilTex, sc, 0).r;
        // Subtract the 1 fullscreen composite quad that ShaderLayer drew onto the main FBO.
        uint extraForeground = mainCount > 0u ? (mainCount - 1u) : 0u;
        total = shCount + extraForeground;
    }

    vec3 heat = vec3(0.02, 0.03, 0.06);
    if (total > 0u) {
        // Piecewise scale matching the evenly spaced legend ticks: 1x (0.0), 16x (0.25), 64x (0.50), 128x (0.75), 256x+ (1.0).
        float c = float(total);
        float t;
        if (c <= 16.0) t = 0.25 * (c - 1.0) / 15.0;
        else if (c <= 64.0) t = 0.25 + 0.25 * (c - 16.0) / 48.0;
        else if (c <= 128.0) t = 0.50 + 0.25 * (c - 64.0) / 64.0;
        else t = 0.75 + 0.25 * clamp((c - 128.0) / 127.0, 0.0, 1.0);
        heat = heatRamp(t);
    }
    vec3 col = mix(vec3(lum) * 0.45, heat, 0.80);

    // Resolution-independent legend bar in bottom-right corner (u in [0.745, 0.985], v in [0.018, 0.040])
    vec2 px = uv * viewSize;
    vec2 bMin = vec2(0.745, 0.018) * viewSize;
    vec2 bMax = vec2(0.985, 0.040) * viewSize;
    float border = max(2.0, viewSize.y * 0.0022);
    if (px.x >= bMin.x - border && px.x <= bMax.x + border && px.y >= bMin.y - border && px.y <= bMax.y + border) {
        if (px.x < bMin.x || px.x > bMax.x || px.y < bMin.y || px.y > bMax.y) {
            col = vec3(0.06, 0.07, 0.10);
        } else {
            float t = clamp((px.x - bMin.x) / (bMax.x - bMin.x), 0.0, 1.0);
            col = heatRamp(t);
        }
    }

    fragColor = vec4(clamp(col, 0.0, 1.0), 1.0);
}
)GLSL";

GLint glInt(GLenum pname) {
    GLint v = 0;
    glGetIntegerv(pname, &v);
    return v;
}

GLuint compileShader(GLenum type, const char* src) {
    const GLuint s = glCreateShader(type);
    if (!s) return 0;
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = GL_FALSE;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE) {
        GLint len = 0;
        glGetShaderiv(s, GL_INFO_LOG_LENGTH, &len);
        std::string info(static_cast<size_t>(std::max(len, 1)), '\0');
        glGetShaderInfoLog(s, static_cast<GLsizei>(info.size()), nullptr, info.data());
        log::warn("Overdraw Heatmap shader compile failed: {}", info.data());
        glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint linkProgram(const char* vertSrc, const char* fragSrc) {
    const GLuint v = compileShader(GL_VERTEX_SHADER, vertSrc);
    const GLuint f = compileShader(GL_FRAGMENT_SHADER, fragSrc);
    if (!v || !f) {
        if (v) glDeleteShader(v);
        if (f) glDeleteShader(f);
        return 0;
    }
    const GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = GL_FALSE;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (ok != GL_TRUE) {
        GLint len = 0;
        glGetProgramiv(p, GL_INFO_LOG_LENGTH, &len);
        std::string info(static_cast<size_t>(std::max(len, 1)), '\0');
        glGetProgramInfoLog(p, static_cast<GLsizei>(info.size()), nullptr, info.data());
        log::warn("Overdraw Heatmap shader link failed: {}", info.data());
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

GLuint createColorTex(GLsizei w, GLsizei h) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    return tex;
}

GLuint createDepthStencilTex(GLsizei w, GLsizei h) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, w, h, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, nullptr);
    return tex;
}

bool isPlayLayerUiChild(PlayLayer& play, CCNode* child) {
    if (!child || !child->isVisible()) return false;
    if (gdopti::gpu::isWorldComposite(child)) return false;
    if (child == play.m_uiLayer || child == play.m_progressBar ||
        child == play.m_percentageLabel || child == play.m_attemptLabel ||
        child == play.m_infoLabel || child == gdopti::miniStatsHud(play)) {
        return true;
    }
    if (typeinfo_cast<UILayer*>(child)) return true;
    return child->getZOrder() >= 10;
}

class OverdrawHeatmapRenderer {
public:
    bool capturing() const { return capturing_; }

    bool render(PlayLayer& play, const std::function<void()>& visitWorld) {
        if (capturing_ || !play.isVisible() || gdopti::gpu::isLivePixelDiffActive()) return false;
        if (!ensurePrograms()) return false;

        gdopti::gpu::flushParticles();
        const GLint savedDraw = glInt(GL_DRAW_FRAMEBUFFER_BINDING);
        const GLint savedRead = glInt(GL_READ_FRAMEBUFFER_BINDING);
        std::array<GLint, 4> savedVp{};
        glGetIntegerv(GL_VIEWPORT, savedVp.data());
        const GLboolean savedScissor = glIsEnabled(GL_SCISSOR_TEST);
        std::array<GLint, 4> savedScissorBox{};
        if (savedScissor) glGetIntegerv(GL_SCISSOR_BOX, savedScissorBox.data());

        if (!ensureMainTarget(savedVp[2], savedVp[3], savedDraw)) return false;

        std::vector<CCNode*> uiOverlays;
        if (auto* children = play.getChildren()) {
            uiOverlays.reserve(16);
            for (auto* child : CCArrayExt<CCNode*>(children)) {
                if (isPlayLayerUiChild(play, child)) {
                    child->setVisible(false);
                    uiOverlays.push_back(child);
                }
            }
        }

        const GLboolean savedStencilTest = glIsEnabled(GL_STENCIL_TEST);
        GLboolean savedDepthMask = GL_TRUE;
        glGetBooleanv(GL_DEPTH_WRITEMASK, &savedDepthMask);
        const GLint savedStencilFunc = glInt(GL_STENCIL_FUNC);
        const GLint savedStencilRef = glInt(GL_STENCIL_REF);
        const GLint savedStencilValMask = glInt(GL_STENCIL_VALUE_MASK);
        const GLint savedStencilFail = glInt(GL_STENCIL_FAIL);
        const GLint savedStencilDpFail = glInt(GL_STENCIL_PASS_DEPTH_FAIL);
        const GLint savedStencilDpPass = glInt(GL_STENCIL_PASS_DEPTH_PASS);
        const GLint savedStencilWrite = glInt(GL_STENCIL_WRITEMASK);
        std::array<GLfloat, 4> savedClear{};
        glGetFloatv(GL_COLOR_CLEAR_VALUE, savedClear.data());

        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        gdopti::gpu::trackedPotatoViewport(0, 0, width_, height_);
        if (savedScissor) glDisable(GL_SCISSOR_TEST);

        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        glStencilMask(0xFF);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClearStencil(0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        glDepthMask(savedDepthMask);

        glEnable(GL_STENCIL_TEST);
        glStencilFunc(GL_ALWAYS, 0, 0xFF);
        glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
        glStencilMask(0xFF);

        activePlay_ = &play;
        hasShaderStencil_ = false;
        shaderCaptureActive_ = false;
        attachedShaderDs_ = false;
        capturing_ = true;
        visitWorld();
        gdopti::gpu::flushParticles();
        capturing_ = false;
        activePlay_ = nullptr;

        const GLint savedProg = glInt(GL_CURRENT_PROGRAM);
        const GLint savedVao = glInt(GL_VERTEX_ARRAY_BINDING);
        const GLboolean savedBlend = glIsEnabled(GL_BLEND);
        const GLboolean savedDepthTest = glIsEnabled(GL_DEPTH_TEST);
        const GLboolean savedCull = glIsEnabled(GL_CULL_FACE);

        glDisable(GL_STENCIL_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, savedDraw);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, savedRead);
        gdopti::gpu::trackedPotatoViewport(savedVp[0], savedVp[1], savedVp[2], savedVp[3]);

        const GLint savedActiveTex = glInt(GL_ACTIVE_TEXTURE);
        glActiveTexture(GL_TEXTURE0);
        const GLint savedTex0 = glInt(GL_TEXTURE_BINDING_2D);
        glBindTexture(GL_TEXTURE_2D, worldTex_);
        glBindSampler(0, 0);

        glActiveTexture(GL_TEXTURE1);
        const GLint savedTex1 = glInt(GL_TEXTURE_BINDING_2D);
        glBindTexture(GL_TEXTURE_2D, mainDsTex_);
        glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
        glBindSampler(1, 0);

        glActiveTexture(GL_TEXTURE2);
        const GLint savedTex2 = glInt(GL_TEXTURE_BINDING_2D);
        glBindTexture(GL_TEXTURE_2D, hasShaderStencil_ ? shaderDsTex_ : mainDsTex_);
        glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
        glBindSampler(2, 0);

        glUseProgram(compositeProg_);
        glUniform2i(viewOriginLoc_, savedVp[0], savedVp[1]);
        glUniform2f(viewSizeLoc_, static_cast<float>(savedVp[2]), static_cast<float>(savedVp[3]));
        glUniform2i(mainSizeLoc_, width_, height_);
        glUniform2i(shaderSizeLoc_, shaderW_, shaderH_);
        glUniform1i(hasShaderStencilLoc_, hasShaderStencil_ ? 1 : 0);
        glBindVertexArray(vao_);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, savedTex2);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, savedTex1);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, savedTex0);
        glActiveTexture(savedActiveTex);
        glBindVertexArray(savedVao);
        glUseProgram(savedProg);
        glClearColor(savedClear[0], savedClear[1], savedClear[2], savedClear[3]);
        glStencilMask(static_cast<GLuint>(savedStencilWrite));
        glDepthMask(savedDepthMask);
        glStencilFunc(static_cast<GLenum>(savedStencilFunc), savedStencilRef, static_cast<GLuint>(savedStencilValMask));
        glStencilOp(static_cast<GLenum>(savedStencilFail), static_cast<GLenum>(savedStencilDpFail), static_cast<GLenum>(savedStencilDpPass));
        if (savedStencilTest) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);
        if (savedBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
        if (savedDepthTest) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
        if (savedCull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
        if (savedScissor) {
            glEnable(GL_SCISSOR_TEST);
            gdopti::gpu::trackedPotatoScissor(savedScissorBox[0], savedScissorBox[1], savedScissorBox[2], savedScissorBox[3]);
        }
        ccGLBindTexture2D(0);
        ccGLUseProgram(0);

        if (!uiOverlays.empty()) {
            kmGLPushMatrix();
            play.transform();
            for (auto* child : uiOverlays) {
                child->setVisible(true);
                child->visit();
            }
            kmGLPopMatrix();
        }
        return true;
    }

    void afterRenderTextureBegin(CCRenderTexture& rt) {
        if (!capturing_ || !activePlay_ || !activePlay_->m_shaderLayer) return;
        if (activePlay_->m_shaderLayer->m_renderTexture != &rt) return;

        std::array<GLint, 4> vp{};
        glGetIntegerv(GL_VIEWPORT, vp.data());
        const GLsizei w = vp[2], h = vp[3];
        if (w <= 0 || h <= 0) return;

        const GLint rtFbo = glInt(GL_DRAW_FRAMEBUFFER_BINDING);
        if (!rtFbo || rtFbo == static_cast<GLint>(fbo_)) return;
        if (!ensureShaderTarget(w, h, rtFbo)) return;

        GLint stencilType = GL_NONE, depthType = GL_NONE, depthName = 0;
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &stencilType);
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &depthType);
        if (depthType == GL_RENDERBUFFER || depthType == GL_TEXTURE) {
            glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &depthName);
        }
        attachedShaderDs_ = false;
        savedShaderDepthType_ = GL_NONE;
        savedShaderDepthName_ = 0;
        if (stencilType == GL_NONE) {
            if (depthType == GL_RENDERBUFFER || depthType == GL_TEXTURE) {
                savedShaderDepthType_ = depthType;
                savedShaderDepthName_ = static_cast<GLuint>(depthName);
            }
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, shaderDsTex_, 0);
            if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                attachedShaderDs_ = true;
            } else {
                glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
                restoreSavedShaderDepth();
                return;
            }
        }

        glStencilMask(0xFF);
        glClearStencil(0);
        glClear(GL_STENCIL_BUFFER_BIT);
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(GL_ALWAYS, 0, 0xFF);
        glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
        shaderCaptureActive_ = true;
    }

    void beforeRenderTextureEnd(CCRenderTexture& rt) {
        if (!shaderCaptureActive_ || !activePlay_ || !activePlay_->m_shaderLayer) return;
        if (activePlay_->m_shaderLayer->m_renderTexture != &rt) return;

        gdopti::gpu::flushParticles();
        const GLint rtFbo = glInt(GL_DRAW_FRAMEBUFFER_BINDING);
        if (attachedShaderDs_) {

            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
            restoreSavedShaderDepth();
            attachedShaderDs_ = false;
            hasShaderStencil_ = true;
        } else if (shaderBlitFbo_ && rtFbo && rtFbo != static_cast<GLint>(shaderBlitFbo_)) {

            const GLint prevRead = glInt(GL_READ_FRAMEBUFFER_BINDING);
            const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
            if (scissor) glDisable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, rtFbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, shaderBlitFbo_);
            glBlitFramebuffer(0, 0, shaderW_, shaderH_, 0, 0, shaderW_, shaderH_, GL_STENCIL_BUFFER_BIT, GL_NEAREST);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rtFbo);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, prevRead);
            if (scissor) glEnable(GL_SCISSOR_TEST);
            hasShaderStencil_ = true;
        }
        shaderCaptureActive_ = false;
    }

    void afterRenderTextureEnd() {
        if (capturing_ && glInt(GL_DRAW_FRAMEBUFFER_BINDING) == static_cast<GLint>(fbo_)) {
            gdopti::gpu::trackedPotatoViewport(0, 0, width_, height_);

            glEnable(GL_STENCIL_TEST);
            glStencilFunc(GL_ALWAYS, 0, 0xFF);
            glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
            glStencilMask(0xFF);
        }
    }

    void release() {
        releaseMainTarget();
        releaseShaderTarget();
        if (compositeProg_) glDeleteProgram(compositeProg_);
        if (vao_) glDeleteVertexArrays(1, &vao_);
        *this = {};
    }

private:
    bool ensurePrograms() {
        if (compositeProg_ && vao_) return true;
        if (!glCreateShader || !glBindSampler ||
            glInt(GL_MAJOR_VERSION) * 10 + glInt(GL_MINOR_VERSION) < 43) {
            return false;
        }
        if (!compositeProg_) {
            compositeProg_ = linkProgram(kFullVert, kContinuousCompositeFrag);
            if (!compositeProg_) return false;
            viewOriginLoc_ = glGetUniformLocation(compositeProg_, "viewOrigin");
            viewSizeLoc_ = glGetUniformLocation(compositeProg_, "viewSize");
            mainSizeLoc_ = glGetUniformLocation(compositeProg_, "mainSize");
            shaderSizeLoc_ = glGetUniformLocation(compositeProg_, "shaderSize");
            hasShaderStencilLoc_ = glGetUniformLocation(compositeProg_, "hasShaderStencil");
            const GLint prevProg = glInt(GL_CURRENT_PROGRAM);
            glUseProgram(compositeProg_);
            glUniform1i(glGetUniformLocation(compositeProg_, "worldTex"), 0);
            glUniform1i(glGetUniformLocation(compositeProg_, "mainStencilTex"), 1);
            glUniform1i(glGetUniformLocation(compositeProg_, "shaderStencilTex"), 2);
            glUseProgram(prevProg);
        }
        if (!vao_) {
            glGenVertexArrays(1, &vao_);
            if (!vao_) return false;
        }
        return true;
    }

    void releaseMainTarget() {
        if (fbo_) {
            const GLint prev = glInt(GL_DRAW_FRAMEBUFFER_BINDING);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, prev == static_cast<GLint>(fbo_) ? 0 : prev);
            glDeleteFramebuffers(1, &fbo_);
        }
        if (mainDsTex_) glDeleteTextures(1, &mainDsTex_);
        if (worldTex_) glDeleteTextures(1, &worldTex_);
        fbo_ = mainDsTex_ = worldTex_ = 0;
        width_ = height_ = 0;
    }

    void releaseShaderTarget() {
        if (shaderBlitFbo_) {
            const GLint prev = glInt(GL_DRAW_FRAMEBUFFER_BINDING);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, shaderBlitFbo_);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, prev == static_cast<GLint>(shaderBlitFbo_) ? 0 : prev);
            glDeleteFramebuffers(1, &shaderBlitFbo_);
        }
        if (shaderDsTex_) glDeleteTextures(1, &shaderDsTex_);
        shaderBlitFbo_ = shaderDsTex_ = 0;
        shaderW_ = shaderH_ = 0;
    }

    bool ensureMainTarget(GLsizei w, GLsizei h, GLint savedDraw) {
        if (w == width_ && h == height_ && fbo_) return true;
        releaseMainTarget();
        if (w <= 0 || h <= 0) return false;
        width_ = w;
        height_ = h;

        const GLint prevTex = glInt(GL_TEXTURE_BINDING_2D);
        const GLint prevUnpack = glInt(GL_PIXEL_UNPACK_BUFFER_BINDING);
        if (prevUnpack) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        worldTex_ = createColorTex(w, h);
        mainDsTex_ = createDepthStencilTex(w, h);
        if (prevUnpack) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, prevUnpack);
        glBindTexture(GL_TEXTURE_2D, prevTex);

        glGenFramebuffers(1, &fbo_);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, worldTex_, 0);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, mainDsTex_, 0);
        const bool ok = fbo_ && worldTex_ && mainDsTex_ &&
                        glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, savedDraw);
        if (!ok) {
            log::warn("Overdraw Heatmap could not allocate {}x{} main target", w, h);
            releaseMainTarget();
            return false;
        }
        return true;
    }

    bool ensureShaderTarget(GLsizei w, GLsizei h, GLint savedDraw) {
        if (w == shaderW_ && h == shaderH_ && shaderBlitFbo_ && shaderDsTex_) return true;
        releaseShaderTarget();
        if (w <= 0 || h <= 0) return false;
        shaderW_ = w;
        shaderH_ = h;

        const GLint prevTex = glInt(GL_TEXTURE_BINDING_2D);
        const GLint prevUnpack = glInt(GL_PIXEL_UNPACK_BUFFER_BINDING);
        if (prevUnpack) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        shaderDsTex_ = createDepthStencilTex(w, h);
        if (prevUnpack) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, prevUnpack);
        glBindTexture(GL_TEXTURE_2D, prevTex);

        glGenFramebuffers(1, &shaderBlitFbo_);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, shaderBlitFbo_);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, shaderDsTex_, 0);
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
        const bool ok = shaderBlitFbo_ && shaderDsTex_ &&
                        glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, savedDraw);
        if (!ok) {
            log::warn("Overdraw Heatmap could not allocate {}x{} shader stencil target", w, h);
            releaseShaderTarget();
            return false;
        }
        return true;
    }

    void restoreSavedShaderDepth() {
        if (savedShaderDepthType_ == GL_RENDERBUFFER && savedShaderDepthName_) {
            glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, savedShaderDepthName_);
        } else if (savedShaderDepthType_ == GL_TEXTURE && savedShaderDepthName_) {
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, savedShaderDepthName_, 0);
        }
        savedShaderDepthType_ = GL_NONE;
        savedShaderDepthName_ = 0;
    }

    GLuint compositeProg_ = 0, vao_ = 0;
    GLint viewOriginLoc_ = -1, viewSizeLoc_ = -1, mainSizeLoc_ = -1, shaderSizeLoc_ = -1, hasShaderStencilLoc_ = -1;
    GLuint fbo_ = 0, worldTex_ = 0, mainDsTex_ = 0;
    GLuint shaderBlitFbo_ = 0, shaderDsTex_ = 0;
    GLint savedShaderDepthType_ = GL_NONE;
    GLuint savedShaderDepthName_ = 0;
    GLsizei width_ = 0, height_ = 0;
    GLsizei shaderW_ = 0, shaderH_ = 0;
    PlayLayer* activePlay_ = nullptr;
    bool capturing_ = false;
    bool shaderCaptureActive_ = false;
    bool attachedShaderDs_ = false;
    bool hasShaderStencil_ = false;
};

OverdrawHeatmapRenderer gHeatmap;
std::array<Hook*, 3> gHeatmapHooks{};
Ref<CCNode> gLegendNode;

bool heatmapEnabled() {
    const auto* mod = Mod::get();
    return mod && mod->getSettingValue<bool>("enabled") &&
           mod->getSettingValue<bool>("debug-options") &&
           mod->getSettingValue<bool>("overdraw-heatmap") &&
           !gdopti::gpu::isLivePixelDiffActive();
}

void syncHeatmapHooks() {
    const bool on = heatmapEnabled();
    for (auto* h : gHeatmapHooks) {
        if (!h || h->isEnabled() == on) continue;
        (void)h->toggle(on);
    }
    if (!on) {
        gHeatmap.release();
        if (gLegendNode) {
            gLegendNode->removeFromParentAndCleanup(true);
            gLegendNode = nullptr;
        }
    }
}

void ensureLegendLabel(PlayLayer& play) {
    if (gLegendNode && gLegendNode->getParent() == &play) return;
    if (gLegendNode) {
        gLegendNode->removeFromParentAndCleanup(true);
        gLegendNode = nullptr;
    }
    auto* container = CCNode::create();
    const auto win = CCDirector::sharedDirector()->getWinSize();
    const float barLeft = win.width * 0.745f;
    const float barW = win.width * 0.240f;
    const float lblY = win.height * 0.048f;

    struct Tick { const char* text; float frac; float anchorX; };
    constexpr Tick ticks[]{
        {"1x",    0.00f, 0.0f},
        {"16x",   0.25f, 0.5f},
        {"64x",   0.50f, 0.5f},
        {"128x",  0.75f, 0.5f},
        {"256x+", 1.00f, 1.0f},
    };
    for (const auto& t : ticks) {
        if (auto* lbl = CCLabelBMFont::create(t.text, "bigFont.fnt")) {
            lbl->setScale(0.24f);
            lbl->setAnchorPoint({t.anchorX, 0.f});
            lbl->setPosition({barLeft + barW * t.frac, lblY});
            lbl->setOpacity(235);
            container->addChild(lbl);
        }
    }
    play.addChild(container, 10001);
    gLegendNode = container;
}

}

class $modify(OverdrawHeatmapVisit, GJBaseGameLayer) {
    static void onModify(auto& self) {
        const bool on = heatmapEnabled();
        for (auto& [name, hook] : self.m_hooks) {
            hook->setAutoEnable(on);
            gHeatmapHooks[0] = hook.get();
        }
    }

    void visit() {
        auto* play = typeinfo_cast<PlayLayer*>(this);
        if (play && heatmapEnabled()) {
            ensureLegendLabel(*play);
            if (gHeatmap.render(*play, [this] { GJBaseGameLayer::visit(); })) return;
        }
        GJBaseGameLayer::visit();
    }
};

class $modify(OverdrawHeatmapRtHooks, CCRenderTexture) {
    static void onModify(auto& self) {

        (void)self.setHookPriority("cocos2d::CCRenderTexture::begin", Priority::Early);
        const bool on = heatmapEnabled();
        for (auto& [name, hook] : self.m_hooks) {
            hook->setAutoEnable(on);
            if (name == "cocos2d::CCRenderTexture::begin") gHeatmapHooks[1] = hook.get();
            else if (name == "cocos2d::CCRenderTexture::end") gHeatmapHooks[2] = hook.get();
        }
    }

    void begin() {
        CCRenderTexture::begin();
        gHeatmap.afterRenderTextureBegin(*this);
    }

    void end() {
        gHeatmap.beforeRenderTextureEnd(*this);
        CCRenderTexture::end();
        gHeatmap.afterRenderTextureEnd();
    }
};

class $modify(OverdrawHeatmapCleanup, PlayLayer) {
    void onExit() {
        if (gLegendNode) {
            gLegendNode->removeFromParentAndCleanup(true);
            gLegendNode = nullptr;
        }
        PlayLayer::onExit();
    }
};

bool gdopti::gpu::isOverdrawHeatmapActive() {
    return gHeatmap.capturing();
}

$execute {
    syncHeatmapHooks();
    const auto refresh = [](bool) { Loader::get()->queueInMainThread(syncHeatmapHooks); };
    listenForSettingChanges<bool>("enabled", refresh);
    listenForSettingChanges<bool>("debug-options", refresh);
    listenForSettingChanges<bool>("overdraw-heatmap", refresh);
}

#endif
