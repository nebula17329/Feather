#include "PotatoShader.hpp"
#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "../ios/IosGles.hpp"
#include "ParticleBatch.hpp"
#include <Geode/modify/CCTexture2D.hpp>
namespace es = gdopti::ios::gles;
#else
#include "GLFunctions.hpp"
#include "OverdrawHeatmap.hpp"
#include "ParticleBatch.hpp"
#include "ParticleDrawBarriers.hpp"
#endif
#include "../MiniStatsHud.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/CCRenderTexture.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/ShaderLayer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <utility>

using namespace geode::prelude;
using namespace gdopti::gpu;

namespace {
Hook* worldVisitHook = nullptr;
Hook* rtBeginHook = nullptr;
#ifdef FEATHER_MOBILE_REPLAY
Hook* shaderVisitHook = nullptr;
Hook* textureInitHook = nullptr;

thread_local CCTexture2D* reducedTexture = nullptr;
Hook* rtEndHook = nullptr;
#else
Hook* shaderSetupHook = nullptr;
Hook* shaderFilterHook = nullptr;
#endif
int shaderPercent = 100;
gdopti::UpscaleFilter shaderUpscale = gdopti::UpscaleFilter::Bilinear;
ShaderLayer* potatoShader = nullptr;

void applyShaderTextureFilter(CCTexture2D& texture) {
    if (shaderUpscale == gdopti::UpscaleFilter::Nearest) texture.setAliasTexParameters();
    else texture.setAntiAliasTexParameters();
}

struct ShaderTarget {
    CCRenderTexture* render = nullptr;
    int width = 0;
    int height = 0;
    int reducedWidth = 0;
    int reducedHeight = 0;
    int viewportWidth = 0;
    int viewportHeight = 0;

#ifdef FEATHER_MOBILE_REPLAY
    GLuint name = 0;

    bool matches(CCRenderTexture* current) const {
        return current && render == current && reducedTexture && reducedTexture == current->m_pTexture &&
            reducedTexture->getName() == name && reducedTexture->getPixelsWide() == width &&
            reducedTexture->getPixelsHigh() == height;
    }
#endif

    bool resizeStorage(int newWidth, int newHeight) const {
        GLint previous = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
        glBindTexture(GL_TEXTURE_2D, render->m_pTexture->getName());
#ifdef FEATHER_MOBILE_REPLAY
        (void)glGetError();
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, newWidth, newHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        const bool ok = glGetError() == GL_NO_ERROR;
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous));
        return ok;
#else
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, newWidth, newHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        GLint actualWidth = 0;
        GLint actualHeight = 0;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &actualWidth);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &actualHeight);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous));
        return actualWidth == newWidth && actualHeight == newHeight;
#endif
    }
} shaderTarget;

void resizeShaderTarget(ShaderLayer& shader) {
    auto* render = shader.m_renderTexture;
    if (!render || !render->m_pTexture || !shader.m_sprite || render->m_uDepthRenderBufffer ||
        render->m_pTextureCopy || shader.m_sprite->getTexture() != render->m_pTexture ||
        render->m_pTexture->getPixelFormat() != kCCTexture2DPixelFormat_RGBA8888) return;

    const auto width = static_cast<int>(render->m_pTexture->getPixelsWide());
    const auto height = static_cast<int>(render->m_pTexture->getPixelsHigh());
    if (width <= 64 || height <= 64) return;
    const ShaderTarget next{render, width, height, std::max(1, width * shaderPercent / 100), std::max(1, height * shaderPercent / 100)};
    if (!next.resizeStorage(next.reducedWidth, next.reducedHeight)) return;
    shaderTarget = next;
#ifdef FEATHER_MOBILE_REPLAY
    reducedTexture = render->m_pTexture;
    shaderTarget.name = render->m_pTexture->getName();
#endif
    applyShaderTextureFilter(*render->m_pTexture);
    log::info("Shader target: {}x{} -> {}x{}", width, height, shaderTarget.reducedWidth, shaderTarget.reducedHeight);
}

#ifdef FEATHER_MOBILE_REPLAY
void prepareShaderTarget(ShaderLayer& shader) {
    if (!shaderTarget.matches(shader.m_renderTexture)) {
        reducedTexture = nullptr;
        shaderTarget = {};
        resizeShaderTarget(shader);
    } else {

        applyShaderTextureFilter(*shader.m_renderTexture->m_pTexture);
    }
}
#endif

std::string buildCompositeFragment(gdopti::AntiAliasing aa, bool useSharpness) {
#ifdef FEATHER_MOBILE_REPLAY
    std::string src = FEATHER_GL_HIGHP R"GLSL(uniform sampler2D world;
uniform vec2 invSize;
uniform float sharpness;
varying vec2 uv;
#define texture texture2D
#define color gl_FragColor
)GLSL"
#else
    if (aa == gdopti::AntiAliasing::Off && !useSharpness) {
        return R"GLSL(#version 130
uniform sampler2D world;
in vec2 uv;
out vec4 color;
void main() { color = texture(world, uv); }
)GLSL";
    }

    std::string src = R"GLSL(#version 130
uniform sampler2D world;
uniform vec2 invSize;
uniform float sharpness;
in vec2 uv;
out vec4 color;
)GLSL"
#endif
R"GLSL(
float luma(vec3 rgb) {
    return dot(rgb, vec3(0.299, 0.587, 0.114));
}
)GLSL";

    if (aa != gdopti::AntiAliasing::Off) {
        const bool high = aa == gdopti::AntiAliasing::High;
        src += high ? R"GLSL(
const float EDGE_THRESHOLD = 0.125;
const float EDGE_THRESHOLD_MIN = 0.0312;
const float SUBPIX_QUALITY = 0.75;
const int SEARCH_STEPS = 10;
)GLSL" : R"GLSL(
const float EDGE_THRESHOLD = 0.166;
const float EDGE_THRESHOLD_MIN = 0.0625;
const float SUBPIX_QUALITY = 0.65;
const int SEARCH_STEPS = 5;
)GLSL";
        src += R"GLSL(
vec4 sampleFxaa(vec2 pos) {
    vec4 cM = texture(world, pos);
    float lumaM = luma(cM.rgb);
    float lumaS = luma(texture(world, pos + vec2(0.0, -invSize.y)).rgb);
    float lumaN = luma(texture(world, pos + vec2(0.0,  invSize.y)).rgb);
    float lumaW = luma(texture(world, pos + vec2(-invSize.x, 0.0)).rgb);
    float lumaE = luma(texture(world, pos + vec2( invSize.x, 0.0)).rgb);

    float lumaMin = min(lumaM, min(min(lumaN, lumaS), min(lumaW, lumaE)));
    float lumaMax = max(lumaM, max(max(lumaN, lumaS), max(lumaW, lumaE)));
    float range = lumaMax - lumaMin;
    if (range < max(EDGE_THRESHOLD_MIN, lumaMax * EDGE_THRESHOLD)) return cM;

    float lumaNW = luma(texture(world, pos + vec2(-invSize.x,  invSize.y)).rgb);
    float lumaNE = luma(texture(world, pos + vec2( invSize.x,  invSize.y)).rgb);
    float lumaSW = luma(texture(world, pos + vec2(-invSize.x, -invSize.y)).rgb);
    float lumaSE = luma(texture(world, pos + vec2( invSize.x, -invSize.y)).rgb);

    float lumaNS = lumaN + lumaS;
    float lumaWE = lumaW + lumaE;
    float lumaLeftCorners = lumaNW + lumaSW;
    float lumaRightCorners = lumaNE + lumaSE;
    float lumaTopCorners = lumaNW + lumaNE;
    float lumaBottomCorners = lumaSW + lumaSE;

    float edgeHorz = abs(-2.0 * lumaW + lumaLeftCorners) + abs(-2.0 * lumaM + lumaNS) * 2.0 + abs(-2.0 * lumaE + lumaRightCorners);
    float edgeVert = abs(-2.0 * lumaN + lumaTopCorners) + abs(-2.0 * lumaM + lumaWE) * 2.0 + abs(-2.0 * lumaS + lumaBottomCorners);
    bool isHorz = edgeHorz >= edgeVert;

    float luma1 = isHorz ? lumaS : lumaW;
    float luma2 = isHorz ? lumaN : lumaE;
    float grad1 = abs(luma1 - lumaM);
    float grad2 = abs(luma2 - lumaM);
    float stepLen = isHorz ? invSize.y : invSize.x;
    float lumaLocalAvg;
    float gradScaled;
    if (grad1 >= grad2) {
        stepLen = -stepLen;
        lumaLocalAvg = 0.5 * (luma1 + lumaM);
        gradScaled = 0.25 * grad1;
    } else {
        lumaLocalAvg = 0.5 * (luma2 + lumaM);
        gradScaled = 0.25 * grad2;
    }

    vec2 curUv = pos;
    if (isHorz) curUv.y += stepLen * 0.5;
    else curUv.x += stepLen * 0.5;

    vec2 offset = isHorz ? vec2(invSize.x, 0.0) : vec2(0.0, invSize.y);
    vec2 uv1 = curUv - offset;
    vec2 uv2 = curUv + offset;
    float end1 = luma(texture(world, uv1).rgb) - lumaLocalAvg;
    float end2 = luma(texture(world, uv2).rgb) - lumaLocalAvg;
    bool reached1 = abs(end1) >= gradScaled;
    bool reached2 = abs(end2) >= gradScaled;

)GLSL"
#ifdef FEATHER_MOBILE_REPLAY
R"GLSL(    for (int i = 1; i < SEARCH_STEPS; ++i) {
        if (reached1 && reached2) break;
)GLSL"
#else
R"GLSL(    for (int i = 1; i < SEARCH_STEPS && !(reached1 && reached2); ++i) {
)GLSL"
#endif
R"GLSL(        float mul = (i < 4) ? 1.0 : 2.0;
        if (!reached1) {
            uv1 -= offset * mul;
            end1 = luma(texture(world, uv1).rgb) - lumaLocalAvg;
            reached1 = abs(end1) >= gradScaled;
        }
        if (!reached2) {
            uv2 += offset * mul;
            end2 = luma(texture(world, uv2).rgb) - lumaLocalAvg;
            reached2 = abs(end2) >= gradScaled;
        }
    }

    float dist1 = isHorz ? (pos.x - uv1.x) : (pos.y - uv1.y);
    float dist2 = isHorz ? (uv2.x - pos.x) : (uv2.y - pos.y);
    bool isDir1 = dist1 < dist2;
    float distMin = min(dist1, dist2);
    float edgeLen = max(dist1 + dist2, 1e-5);
    bool lumaSmaller = lumaM < lumaLocalAvg;
    bool correctVar = ((isDir1 ? end1 : end2) < 0.0) != lumaSmaller;
    float pixelOffset = correctVar ? (-distMin / edgeLen + 0.5) : 0.0;

    float avgLuma = (1.0 / 12.0) * (2.0 * (lumaNS + lumaWE) + lumaLeftCorners + lumaRightCorners);
    float subpix1 = clamp(abs(avgLuma - lumaM) / range, 0.0, 1.0);
    float subpix2 = (-2.0 * subpix1 + 3.0) * subpix1 * subpix1;
    float subpixOffset = subpix2 * subpix2 * SUBPIX_QUALITY;
    float finalOffset = max(pixelOffset, subpixOffset);

    vec2 finalUv = pos;
    if (isHorz) finalUv.y += finalOffset * stepLen;
    else finalUv.x += finalOffset * stepLen;
    return texture(world, finalUv);
}
)GLSL";
    }

    if (useSharpness) {
        src += R"GLSL(
vec4 applyCas(vec4 center, vec2 pos) {
    vec3 e = center.rgb;
    vec3 b = texture(world, pos + vec2(0.0,  invSize.y)).rgb;
    vec3 d = texture(world, pos + vec2(-invSize.x, 0.0)).rgb;
    vec3 f = texture(world, pos + vec2( invSize.x, 0.0)).rgb;
    vec3 h = texture(world, pos + vec2(0.0, -invSize.y)).rgb;

    vec3 mn = min(e, min(min(b, h), min(d, f)));
    vec3 mx = max(e, max(max(b, h), max(d, f)));
    vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-5)), 0.0, 1.0));
    vec3 w = -amp * (0.195 * sharpness);
    vec3 outRgb = clamp((e + (b + d + f + h) * w) / (1.0 + 4.0 * w), 0.0, 1.0);
    return vec4(outRgb, center.a);
}
)GLSL";
    }

    src += "void main() {\n";
    if (aa != gdopti::AntiAliasing::Off) src += "    vec4 base = sampleFxaa(uv);\n";
    else src += "    vec4 base = texture(world, uv);\n";
    if (useSharpness) src += "    color = applyCas(base, uv);\n";
    else src += "    color = base;\n";
    src += "}\n";
    return src;
}

class WorldTarget {
public:
    PlayLayer* layer = nullptr;
    Ref<CCNode> composite;
    int scalePercent = 100;
    gdopti::UpscaleFilter upscale = gdopti::UpscaleFilter::Bilinear;
    int sharpness = 0;
    gdopti::AntiAliasing aa = gdopti::AntiAliasing::Off;

    bool begin() {

#ifdef FEATHER_MOBILE_REPLAY
        if (active_ || !composite || !composite->isVisible()) return false;
#ifdef GEODE_IS_ANDROID
        if (triangle_.stale()) return false;
#endif
        if (!es::hasFramebuffer()) return false;
        destination_.capture();
#else
        const auto* state = potatoFramebufferState();
        if (!state || active_ || !composite || !composite->isVisible()) return false;
        destination_ = *state;
#endif
        const auto& viewport = destination_.viewport;
        if (viewport[2] < 2 || viewport[3] < 2 || !resize(viewport[2], viewport[3])) return false;

#ifdef FEATHER_MOBILE_REPLAY
        gdopti::gpu::flushParticles();
        active_ = true;
        destination_.redirect(fbo_, width_, height_);
        const bool clipped = glIsEnabled(GL_SCISSOR_TEST);
#else
        flushParticles();
        active_ = true;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        setPotatoRasterScale(fbo_, viewport, width_, height_);
        trackedPotatoViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        const auto& scissor = destination_.scissor;
        trackedPotatoScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
        const bool clipped = (destination_.capabilities & PotatoFramebufferState::kScissor) != 0;
#endif
        if (clipped) glDisable(GL_SCISSOR_TEST);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        if (clipped) glEnable(GL_SCISSOR_TEST);
        return true;
    }

    void finish() {
        if (!active_) return;
#ifdef FEATHER_MOBILE_REPLAY
        gdopti::gpu::flushParticles();
        active_ = false;
        destination_.restore();
        const es::CompositeState state(color_, color_);
        glUseProgram(program_);
        triangle_.draw();
#else
        flushParticles();
        active_ = false;
        restorePotatoRaster();
        const auto& viewport = destination_.viewport;
        const auto& scissor = destination_.scissor;
        glBindFramebuffer(GL_FRAMEBUFFER, destination_.draw);

        const bool heatmap = isOverdrawHeatmapActive();
        if (heatmap) {
            const bool clipped = glIsEnabled(GL_SCISSOR_TEST);
            if (clipped) glDisable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_);
            glBlitFramebuffer(0, 0, width_, height_, viewport[0], viewport[1],
                              viewport[0] + viewport[2], viewport[1] + viewport[3], GL_STENCIL_BUFFER_BIT, GL_NEAREST);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, destination_.draw);
            if (clipped) glEnable(GL_SCISSOR_TEST);
        }
        trackedPotatoViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        trackedPotatoScissor(scissor[0], scissor[1], scissor[2], scissor[3]);

        uint8_t caps = potatoFramebufferState() ? potatoFramebufferState()->capabilities : destination_.capabilities;

        if (heatmap) caps |= PotatoFramebufferState::kStencil;
        constexpr std::array<std::pair<GLenum, uint8_t>, 4> capabilities{{
            {GL_BLEND, PotatoFramebufferState::kBlend},
            {GL_DEPTH_TEST, PotatoFramebufferState::kDepth},
            {GL_STENCIL_TEST, PotatoFramebufferState::kStencil},
            {GL_CULL_FACE, PotatoFramebufferState::kCull},
        }};
        for (const auto& [cap, bit] : capabilities) {
            if (caps & bit) glDisable(cap);
        }
        const auto previousVao = trackedParticleVertexArray();
        const auto previousProgram = trackedParticleProgram();
        ccGLUseProgram(program_);
        ccGLBindTexture2D(color_);
        glBindVertexArray(vao_);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(previousVao);
        if (previousProgram) ccGLUseProgram(previousProgram);
        for (const auto& [cap, bit] : capabilities) {
            if (caps & bit) glEnable(cap);
        }
#endif
    }

#ifdef FEATHER_MOBILE_REPLAY
    void restoreViewport() const {
        if (active_ && es::integer(GL_FRAMEBUFFER_BINDING) == static_cast<GLint>(fbo_)) {
            glViewport(0, 0, width_, height_);
        }
    }
#endif

    void release() {
        if (composite) composite->removeFromParentAndCleanup(false);
#ifdef GEODE_IS_ANDROID
        if (triangle_.stale()) { *this = {}; return; }
#endif
        if (fbo_) glDeleteFramebuffers(1, &fbo_);
        if (color_) ccGLDeleteTexture(color_);
        if (depthStencil_) glDeleteRenderbuffers(1, &depthStencil_);
        if (program_) glDeleteProgram(program_);
#ifdef FEATHER_MOBILE_REPLAY
        triangle_.release();
#else
        if (vao_) glDeleteVertexArrays(1, &vao_);
#endif
        *this = {};
    }

private:
    bool initializeComposite() {
#ifdef FEATHER_MOBILE_REPLAY
        constexpr auto vertex = es::vertexShader;
#else
        constexpr const char* vertex = R"GLSL(#version 130
out vec2 uv;
void main() {
    uv = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
)GLSL";
#endif
        const auto fragmentSource = buildCompositeFragment(aa, sharpness > 0);
        const char* fragment = fragmentSource.c_str();
        const auto compile = [](GLenum type, const char* source) {
            const auto shader = glCreateShader(type);
            if (!shader) return GLuint{0};
            glShaderSource(shader, 1, &source, nullptr);
            glCompileShader(shader);
            return shader;
        };
        const auto vs = compile(GL_VERTEX_SHADER, vertex);
        const auto fs = compile(GL_FRAGMENT_SHADER, fragment);
        if (vs && fs) {
            program_ = glCreateProgram();
            glAttachShader(program_, vs);
            glAttachShader(program_, fs);
#ifdef FEATHER_MOBILE_REPLAY
            glBindAttribLocation(program_, 0, "a_pos");
#endif
            glLinkProgram(program_);
        }
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        GLint linked = GL_FALSE;
        if (program_) glGetProgramiv(program_, GL_LINK_STATUS, &linked);
        if (linked != GL_TRUE) {
            if (program_) glDeleteProgram(std::exchange(program_, 0));
            return false;
        }
        invSizeLoc_ = glGetUniformLocation(program_, "invSize");
        sharpnessLoc_ = glGetUniformLocation(program_, "sharpness");
#ifdef FEATHER_MOBILE_REPLAY
        if (triangle_.initialize()) return true;
        glDeleteProgram(std::exchange(program_, 0));
        return false;
#else
        glGenVertexArrays(1, &vao_);
        return vao_ != 0;
#endif
    }

    void updateProgramUniforms() const {
        if (!program_ || (invSizeLoc_ < 0 && sharpnessLoc_ < 0)) return;
#ifdef FEATHER_MOBILE_REPLAY
        const auto previousProgram = es::integer(GL_CURRENT_PROGRAM);
        glUseProgram(program_);
#else
        const auto previousProgram = trackedParticleProgram();
        ccGLUseProgram(program_);
#endif
        if (invSizeLoc_ >= 0) glUniform2f(invSizeLoc_, 1.0f / static_cast<float>(width_), 1.0f / static_cast<float>(height_));
        if (sharpnessLoc_ >= 0) glUniform1f(sharpnessLoc_, static_cast<float>(sharpness) / 100.0f);
#ifdef FEATHER_MOBILE_REPLAY
        glUseProgram(previousProgram);
#else
        if (previousProgram) ccGLUseProgram(previousProgram);
#endif
    }

    bool resize(GLsizei fullWidth, GLsizei fullHeight) {
        const double scale = std::clamp(scalePercent, 25, 100) / 100.0;
        const auto width = std::max<GLsizei>(1, static_cast<GLsizei>(std::lround(fullWidth * scale)));
        const auto height = std::max<GLsizei>(1, static_cast<GLsizei>(std::lround(fullHeight * scale)));
        if (width == width_ && height == height_) return complete_;
        width_ = width;
        height_ = height;
        if (!fbo_) {
            if (!initializeComposite()) return false;
            glGenFramebuffers(1, &fbo_);
            glGenTextures(1, &color_);
            glGenRenderbuffers(1, &depthStencil_);
        }

        const GLint filter = (aa == gdopti::AntiAliasing::Off && upscale == gdopti::UpscaleFilter::Nearest)
            ? GL_NEAREST : GL_LINEAR;
#ifdef FEATHER_MOBILE_REPLAY
        complete_ = fbo_ && depthStencil_ && es::allocateColor(color_, width, height, filter);
        if (complete_) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_, 0);
            complete_ = es::attachDepth(depthStencil_, width, height);
            destination_.restoreFramebuffer();
        }
#else
        GLint savedRenderbuffer = 0, savedTexture = 0, activeTexture = 0;
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &savedRenderbuffer);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedTexture);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
        glBindTexture(GL_TEXTURE_2D, color_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_, 0);
        glBindRenderbuffer(GL_RENDERBUFFER, depthStencil_);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthStencil_);
        complete_ = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, destination_.draw);
        glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(savedRenderbuffer));
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(savedTexture));
        glActiveTexture(static_cast<GLenum>(activeTexture));
#endif
        if (complete_) {
            updateProgramUniforms();
            log::info("World target: {}x{} -> {}x{} (filter={}, sharp={}, aa={})",
                fullWidth, fullHeight, width, height,
                filter == GL_NEAREST ? "nearest" : "bilinear", sharpness, static_cast<int>(aa));
        } else {
            log::warn("World render target unavailable. Rendering the world at native resolution.");
        }
        return complete_;
    }

#ifdef FEATHER_MOBILE_REPLAY
    es::Destination destination_;
    es::Triangle triangle_;
    GLuint fbo_ = 0, color_ = 0, depthStencil_ = 0, program_ = 0;
#else
    PotatoFramebufferState destination_;
    GLuint fbo_ = 0, color_ = 0, depthStencil_ = 0, program_ = 0, vao_ = 0;
#endif
    GLint invSizeLoc_ = -1, sharpnessLoc_ = -1;
    GLsizei width_ = 0, height_ = 0;
    bool active_ = false;
    bool complete_ = false;
} world;

class CompositeWorld : public CCNode {
public:
    void draw() override { world.finish(); }
};

CCNode* directChild(CCNode* child, const PlayLayer& layer) {
    for (; child; child = child->getParent()) {
        if (child->getParent() == &layer) return child;
    }
    return nullptr;
}

void captureHook(auto& modification, Hook*& output) {
    for (auto& [name, hook] : modification.m_hooks) {
        output = hook.get();
        hook->setAutoEnable(false);
    }
}
}

class $modify(PotatoWorldVisit, GJBaseGameLayer) {
    static void onModify(auto& self) {
        captureHook(self, worldVisitHook);

        (void)self.setHookPriority("GJBaseGameLayer::visit", Priority::Late);
    }

    void visit() {
        const bool reduced = static_cast<GJBaseGameLayer*>(world.layer) == this && m_bVisible && world.begin();
        GJBaseGameLayer::visit();
        if (reduced) world.finish();
    }
};

class $modify(PotatoRenderTexture, CCRenderTexture) {
    static void onModify(auto& self) { captureHook(self, rtBeginHook); }

    void begin() {
#ifdef FEATHER_MOBILE_REPLAY

        if (world.layer && world.layer->m_shaderLayer == potatoShader && potatoShader &&
            potatoShader->m_renderTexture == this && !shaderTarget.matches(this)) {
            prepareShaderTarget(*potatoShader);
        }
#endif
        CCRenderTexture::begin();
        if (shaderTarget.render != this) return;

        const auto& content = m_pTexture->getContentSizeInPixels();
        const auto reducedExtent = [](float extent, float internalScale, int full, int reduced) {
            const auto nativeExtent = static_cast<int>(internalScale > 0.0f ? std::round(extent * internalScale) : extent);
            return std::max(1, static_cast<int>(std::lround(static_cast<double>(nativeExtent) * reduced / full)));
        };
        shaderTarget.viewportWidth = reducedExtent(content.width, m_fInternalScaleX, shaderTarget.width, shaderTarget.reducedWidth);
        shaderTarget.viewportHeight = reducedExtent(content.height, m_fInternalScaleY, shaderTarget.height, shaderTarget.reducedHeight);
        glViewport(0, 0, shaderTarget.viewportWidth, shaderTarget.viewportHeight);
    }
};

#ifdef FEATHER_MOBILE_REPLAY
class $modify(PotatoTextureStorage, CCTexture2D) {
    static void onModify(auto& self) { captureHook(self, textureInitHook); }

    bool initWithData(const void* data, CCTexture2DPixelFormat format, unsigned int width,
                      unsigned int height, const CCSize& size) {
        const bool ok = CCTexture2D::initWithData(data, format, width, height, size);
        if (ok && reducedTexture == this) reducedTexture = nullptr;
        return ok;
    }
};

class $modify(PotatoRenderTextureEnd, CCRenderTexture) {
    static void onModify(auto& self) { captureHook(self, rtEndHook); }

    void end() {
        CCRenderTexture::end();
        world.restoreViewport();
    }
};

class $modify(PotatoShaderLayer, ShaderLayer) {
    static void onModify(auto& self) { captureHook(self, shaderVisitHook); }

    void visit() {
        if (world.layer && world.layer->m_shaderLayer == this) {
            potatoShader = this;
            prepareShaderTarget(*this);
        }
        ShaderLayer::visit();
    }
};
#else
class $modify(PotatoShaderLayer, ShaderLayer) {
    static void onModify(auto& self) {
        for (auto& [name, hook] : self.m_hooks) {
            (name == "ShaderLayer::setupShader" ? shaderSetupHook : shaderFilterHook) = hook.get();
            hook->setAutoEnable(false);
        }
    }

    void setupShader(bool reset) {
        if (potatoShader == this) shaderTarget = {};
        ShaderLayer::setupShader(reset);
        if (potatoShader == this) resizeShaderTarget(*this);
    }

    void toggleAntiAlias(bool enabled) {
        ShaderLayer::toggleAntiAlias(enabled);
        if (potatoShader == this && shaderTarget.render) {
            applyShaderTextureFilter(*shaderTarget.render->m_pTexture);
        }
    }
};
#endif

bool gdopti::gpu::isWorldComposite(const CCNode* node) {
    return world.composite.data() == node;
}

bool gdopti::gpu::matchesReducedShaderViewport(int width, int height) {
    return shaderTarget.render && width > 0 && height > 0 &&
        shaderTarget.viewportWidth == width && shaderTarget.viewportHeight == height;
}

bool gdopti::gpu::reducedShaderStorage(const CCRenderTexture& render, int& width, int& height) {
    if (shaderTarget.render != &render) return false;
    width = shaderTarget.reducedWidth;
    height = shaderTarget.reducedHeight;
    return true;
}

void gdopti::gpu::startPotatoShader(PlayLayer& layer) {
    if (world.layer == &layer) return;
    if (world.layer) stopPotatoShader(*world.layer);
    world.layer = &layer;
    const auto graphics = gdopti::levelGraphics(layer);
    shaderPercent = graphics.shaderPercent;
    shaderUpscale = graphics.upscale;
#ifdef FEATHER_MOBILE_REPLAY
    if (shaderPercent < 100 && rtBeginHook && shaderVisitHook) {
        if (rtBeginHook->enable().isOk() && shaderVisitHook->enable().isOk()) {
            if (textureInitHook) (void)textureInitHook->enable();
            potatoShader = layer.m_shaderLayer;
            if (potatoShader) prepareShaderTarget(*potatoShader);
        } else {
            if (rtBeginHook->isEnabled()) (void)rtBeginHook->disable();
            log::warn("Reduced shader target unavailable. Keeping native shader resolution.");
        }
    }
    if (!graphics.needsWorldTarget() || !worldVisitHook || !rtEndHook || rtEndHook->enable().isErr()) return;
#else
    if (shaderPercent < 100 && layer.m_shaderLayer && rtBeginHook && shaderSetupHook && shaderFilterHook) {
        if (rtBeginHook->enable().isOk() && shaderSetupHook->enable().isOk() && shaderFilterHook->enable().isOk()) {
            potatoShader = layer.m_shaderLayer;
            resizeShaderTarget(*potatoShader);
        } else {
            (void)rtBeginHook->disable();
            (void)shaderSetupHook->disable();
            (void)shaderFilterHook->disable();
            log::warn("Reduced shader target unavailable. Keeping native shader resolution.");
        }
    }
    if (!graphics.needsWorldTarget() || !worldVisitHook || !potatoFramebufferState()) return;
#endif

    world.scalePercent = graphics.worldPercent;
    world.upscale = graphics.upscale;
    world.sharpness = graphics.sharpness;
    world.aa = graphics.aa;

    int hudZ = std::numeric_limits<int>::max();
    for (auto* node : std::array<CCNode*, 3>{layer.m_uiLayer, layer.m_progressBar, layer.m_percentageLabel}) {
        if (auto* child = directChild(node, layer)) hudZ = std::min(hudZ, child->getZOrder());
    }
    if (hudZ == std::numeric_limits<int>::max()) hudZ = 9999;
    auto* composite = new CompositeWorld;
    composite->init();
    layer.addChild(composite, hudZ - 1);
    world.composite = composite;
    composite->release();
    (void)worldVisitHook->enable();
}

bool gdopti::gpu::canStripPotatoDecoration(const GameObject& obj) {
    if (obj.m_objectType != GameObjectType::Decoration || obj.m_isTrigger || obj.m_hasGroupParent ||
        obj.m_hasGroupParentsString || obj.m_linkVisibleIndex > 0 || obj.m_isUIObject || obj.m_addToNodeContainer ||
        obj.m_hasParticles || obj.m_particle) return false;

    switch (obj.m_objectID) {
        case 38: case 749: case 1816: case 2064: return false;
        case 1276: return !obj.m_colorSpriteLocked;
        default: return true;
    }
}

void gdopti::gpu::stopPotatoShader(const PlayLayer& layer) {
    if (world.layer != &layer) return;
#ifdef FEATHER_MOBILE_REPLAY
    if (potatoShader && layer.m_shaderLayer == potatoShader && shaderTarget.matches(potatoShader->m_renderTexture)) {
#else
    if (shaderTarget.render && layer.m_shaderLayer == potatoShader && potatoShader->m_renderTexture == shaderTarget.render) {
#endif
        (void)shaderTarget.resizeStorage(shaderTarget.width, shaderTarget.height);
        if (!potatoShader->m_antiAlias) shaderTarget.render->m_pTexture->setAliasTexParameters();
        else shaderTarget.render->m_pTexture->setAntiAliasTexParameters();
    }
    shaderTarget = {};
    potatoShader = nullptr;
#ifdef FEATHER_MOBILE_REPLAY
    reducedTexture = nullptr;
    if (textureInitHook && textureInitHook->isEnabled()) (void)textureInitHook->disable();
    if (shaderVisitHook && shaderVisitHook->isEnabled()) (void)shaderVisitHook->disable();
    if (rtEndHook && rtEndHook->isEnabled()) (void)rtEndHook->disable();
#else
    if (shaderFilterHook && shaderFilterHook->isEnabled()) (void)shaderFilterHook->disable();
    if (shaderSetupHook && shaderSetupHook->isEnabled()) (void)shaderSetupHook->disable();
#endif
    if (rtBeginHook && rtBeginHook->isEnabled()) (void)rtBeginHook->disable();
    if (worldVisitHook && worldVisitHook->isEnabled()) (void)worldVisitHook->disable();
    world.release();
}
