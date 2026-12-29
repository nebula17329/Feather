#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_WINDOWS
#include "LivePixelDiff.hpp"
#include "GLFunctions.hpp"
#include "GpuStaticRenderer.hpp"
#include "ParticleBatch.hpp"
#include "../VisualCheck.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/FLAlertLayer.hpp>
#include <Geode/binding/GJGroundLayer.hpp>
#include <Geode/binding/PauseLayer.hpp>
#include <Geode/binding/ShaderLayer.hpp>
#include <Geode/loader/GameEvent.hpp>
#include <Geode/modify/CCRenderTexture.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/utils/crypto.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace geode::prelude;

namespace {
thread_local bool stockPass = false;

thread_local CCSprite* croppedBackground = nullptr;
struct BackgroundCrop {
    CCTexture2D* texture;
    CCRect rect;
    ccV3F_C4B_T2F_Quad quad;
};
thread_local std::optional<BackgroundCrop> backgroundCrop;

auto shaderVisitState(ShaderLayer& shader) {
    return std::tie(
        shader.m_state,
        shader.m_savedCameraPosition, shader.m_savedCameraRotation,
        shader.m_shockWaveTimeMult, shader.m_scaleFactor, shader.m_aspectRatio,
        shader.m_screenSize, shader.m_textureContentSize,
        shader.m_targetTextureSize, shader.m_targetTextureSizeExtra,
        shader.m_shockWaveTime1, shader.m_shockWaveTime2,
        shader.m_shockWaveTime3, shader.m_shockWaveTime4,
        shader.m_shockWaveMaxDistVal, shader.m_shockWaveMinSize,
        shader.m_shockWaveMaxSize, shader.m_shockWaveUnk46c,
        shader.m_shockLineTime1, shader.m_shockLineTime2,
        shader.m_shockLineTime3, shader.m_shockLineTime4, shader.m_shockLineMaxDistVal,
        shader.m_unk4b4, shader.m_unk4b8, shader.m_unk4bc,
        shader.m_antiAlias, shader.m_configuredAntiAlias
    );
}

auto copyShaderVisitState(ShaderLayer& shader) {
    return std::apply([](const auto&... fields) { return std::tuple{fields...}; }, shaderVisitState(shader));
}

constexpr auto vertexShader = R"glsl(#version 430 core
void main() {
    const vec2 positions[3] = vec2[3](vec2(-1, -1), vec2(3, -1), vec2(-1, 3));
    gl_Position = vec4(positions[gl_VertexID], 0, 1);
}
)glsl";

constexpr auto fragmentShader = R"glsl(#version 430 core
layout(binding = 0) uniform sampler2D stockFrame;
layout(binding = 1) uniform sampler2D optiFrame;
layout(binding = 0, offset = 0) uniform atomic_uint diffPixelCount;
uniform ivec2 viewportOrigin;
uniform bool countPixels;
out vec4 color;

vec3 reverseColor(vec3 stock, vec3 opti) {
    vec3 inverse = 1.0 - 0.5 * (stock + opti);
    vec3 vivid = clamp(0.5 + (inverse - 0.5) * 1.6, 0.0, 1.0);
    float peak = max(vivid.r, max(vivid.g, vivid.b));
    if (peak < 0.1) return vec3(1.0, 0.08, 0.78);
    return vivid / peak;
}

void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy) - viewportOrigin;
    vec3 stock = texelFetch(stockFrame, pixel, 0).rgb;
    vec3 opti = texelFetch(optiFrame, pixel, 0).rgb;
    if (any(notEqual(stock, opti))) {
        if (countPixels) atomicCounterIncrement(diffPixelCount);
        color = vec4(reverseColor(stock, opti), 1.0);
        return;
    }

    vec3 gameplay = opti * 0.25;
    const ivec2 offsets[8] = ivec2[8](ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1),
                                       ivec2(-1, -1), ivec2(1, -1), ivec2(-1, 1), ivec2(1, 1));
    ivec2 size = textureSize(stockFrame, 0);
    for (int i = 0; i < 8; ++i) {
        ivec2 neighbor = pixel + offsets[i];
        if (any(lessThan(neighbor, ivec2(0))) || any(greaterThanEqual(neighbor, size))) continue;
        vec3 nearbyStock = texelFetch(stockFrame, neighbor, 0).rgb;
        vec3 nearbyOpti = texelFetch(optiFrame, neighbor, 0).rgb;
        if (any(notEqual(nearbyStock, nearbyOpti))) {
            gameplay = mix(gameplay, reverseColor(nearbyStock, nearbyOpti), 0.38);
            break;
        }
    }
    color = vec4(gameplay, 1.0);
}
)glsl";

GLint glInteger(GLenum name) {
    GLint value = 0;
    glGetIntegerv(name, &value);
    return value;
}

struct RenderDestination {
    GLint draw = glInteger(GL_DRAW_FRAMEBUFFER_BINDING);
    GLint read = glInteger(GL_READ_FRAMEBUFFER_BINDING);
    std::array<GLint, 4> viewport{};

    RenderDestination() { glGetIntegerv(GL_VIEWPORT, viewport.data()); }
    ~RenderDestination() {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    }
};

struct DiffTarget {
    GLuint fbo = 0;
    GLuint color = 0;
    GLuint depthStencil = 0;

    bool allocate(GLsizei width, GLsizei height) {
        glGenTextures(1, &color);
        glBindTexture(GL_TEXTURE_2D, color);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, width, height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

        glGenRenderbuffers(1, &depthStencil);
        glBindRenderbuffer(GL_RENDERBUFFER, depthStencil);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);

        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthStencil);
        return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }

    void release() {
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &color);
        glDeleteRenderbuffers(1, &depthStencil);
        *this = {};
    }
};

struct FrameStamp {
    double time = 0;
    int attempt = 0;
};

struct DiffRange {
    FrameStamp first;
    double lastTime;
    uint64_t frames;
};

struct CounterBinding {
    GLint generic = glInteger(GL_ATOMIC_COUNTER_BUFFER_BINDING);
    GLint indexed = 0;
    GLint64 start = 0;
    GLint64 size = 0;

    explicit CounterBinding(GLuint buffer) {
        gdopti::gl::GetIntegeri_v(GL_ATOMIC_COUNTER_BUFFER_BINDING, 0, &indexed);
        if (indexed) {
            glGetInteger64i_v(GL_ATOMIC_COUNTER_BUFFER_START, 0, &start);
            glGetInteger64i_v(GL_ATOMIC_COUNTER_BUFFER_SIZE, 0, &size);
        }
        gdopti::gl::BindBufferBase(GL_ATOMIC_COUNTER_BUFFER, 0, buffer);
    }

    ~CounterBinding() {
        if (size > 0) {
            glBindBufferRange(GL_ATOMIC_COUNTER_BUFFER, 0, indexed, start, size);
        } else {
            gdopti::gl::BindBufferBase(GL_ATOMIC_COUNTER_BUFFER, 0, indexed);
        }
        glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, generic);
    }
};

GLuint compileShader(GLenum type, const char* source) {
    const auto shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled) return shader;

    std::array<GLchar, 1024> info{};
    glGetShaderInfoLog(shader, static_cast<GLsizei>(info.size()), nullptr, info.data());
    log::warn("Live Pixel Diff shader compilation failed: {}", info.data());
    glDeleteShader(shader);
    return 0;
}

std::optional<unsigned> pairedWindowLimit(std::string_view name) {
    const auto argument = Mod::get()->getLaunchArgument(name);
    if (!argument) return std::nullopt;
    unsigned value = 0;
    const auto* end = argument->data() + argument->size();
    const auto [next, error] = std::from_chars(argument->data(), end, value);
    if (error != std::errc{} || next != end) return std::nullopt;
    return value;
}

class LivePixelDiff {
public:
    bool init(PlayLayer& layer, bool& standaloneRenderEnabled) {
        if (gdopti::gpu::pairedDiffRequested()) {
            auto path = std::filesystem::path(Mod::get()->getSaveDir().native()) / "captures";
            std::error_code error;
            std::filesystem::create_directories(path, error);
            if (error) return false;
            digests_.open(path / "paired-diff.sha256", std::ios::binary | std::ios::trunc);
            if (!digests_) return false;
            layer_ = &layer;
            paired_ = true;
            if (const auto start = pairedWindowLimit("diff-paired-window-start"),
                           end = pairedWindowLimit("diff-paired-window-end");
                start && end && *start <= *end) {
                pairedWindow_ = std::array{*start, *end};
            }
            return true;
        }
        const auto vertex = compileShader(GL_VERTEX_SHADER, vertexShader);
        const auto fragment = compileShader(GL_FRAGMENT_SHADER, fragmentShader);
        if (vertex && fragment) {
            program_ = glCreateProgram();
            glAttachShader(program_, vertex);
            glAttachShader(program_, fragment);
            glLinkProgram(program_);
        }
        if (vertex) glDeleteShader(vertex);
        if (fragment) glDeleteShader(fragment);
        if (!program_) return false;

        GLint linked = GL_FALSE;
        glGetProgramiv(program_, GL_LINK_STATUS, &linked);
        if (!linked) {
            std::array<GLchar, 1024> info{};
            glGetProgramInfoLog(program_, static_cast<GLsizei>(info.size()), nullptr, info.data());
            log::warn("Live Pixel Diff shader link failed: {}", info.data());
            return false;
        }
        originUniform_ = glGetUniformLocation(program_, "viewportOrigin");
        countUniform_ = glGetUniformLocation(program_, "countPixels");
        glGenVertexArrays(1, &vao_);
        glGenBuffers(1, &counter_);
        if (!vao_ || !counter_) return false;
        const auto previous = glInteger(GL_ATOMIC_COUNTER_BUFFER_BINDING);
        glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, counter_);
        glBufferData(GL_ATOMIC_COUNTER_BUFFER, sizeof(uint32_t), nullptr, GL_DYNAMIC_READ);
        GLint bytes = 0;
        glGetBufferParameteriv(GL_ATOMIC_COUNTER_BUFFER, GL_BUFFER_SIZE, &bytes);
        glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, previous);
        if (bytes != sizeof(uint32_t)) return false;
        layer_ = &layer;
        levelName_ = layer.m_level->m_levelName.c_str();
        standaloneRenderEnabled_ = &standaloneRenderEnabled;
        if (auto* counter = CCLabelBMFont::create("Differing frames: 0", "bigFont.fnt")) {
            counter->setAnchorPoint({0.0f, 0.0f});
            counter->setPosition({6.0f, 6.0f});
            counter->setScale(0.32f);
            counter->setOpacity(210);
            counter->setColor({120, 255, 140});
            diffCounter_ = counter;
        }
        return true;
    }

    void report() {
        if (!layer_ || std::exchange(reported_, true)) return;
        if (paired_) {
            digests_.flush();
            log::info("Live Pixel Diff paired digests: scanned={}, unscanned={}, written={}",
                      scanned_, unscanned_, digests_.good());
            return;
        }
        log::info("Live Pixel Diff scan '{}': scanned={}, zero={}, differing={}, unscanned={}, "
                  "first_s={:.9f}, last_s={:.9f}, worst_attempt={}, worst_s={:.9f}, worst_pixels={}, ranges={}",
                  levelName_, scanned_, scanned_ - differing_, differing_, unscanned_,
                  first_.time, last_.time, worst_.attempt, worst_.time, worstPixels_, ranges_.size());
        for (const auto& range : ranges_) {
            log::info("Live Pixel Diff range: attempt={}, first_s={:.9f}, last_s={:.9f}, frames={}",
                      range.first.attempt, range.first.time, range.lastTime, range.frames);
        }
    }

    void shutdown() {
        report();
        if (program_) glDeleteProgram(program_);
        if (vao_) glDeleteVertexArrays(1, &vao_);
        if (counter_) glDeleteBuffers(1, &counter_);
        if (stock_.fbo) stock_.release();
        if (opti_.fbo) opti_.release();
        *this = {};
    }

    template <class Visit>
    bool render(Visit visit) {
        if (passFbo_ || !layer_->isVisible()) return false;
        gdopti::gpu::flushParticles();
        if (paired_) return renderPaired(visit);
        const bool scan = !layer_->m_isPaused;
        std::array<GLint, 4> viewport;
        std::vector<Ref<CCNode>> overlays;
        {
            const RenderDestination destination;
            viewport = destination.viewport;
            if (!resize(viewport[2], viewport[3])) {
                if (scan) {
                    ++unscanned_;
                    previousDiffered_ = false;
                }
                return false;
            }
            frame_ = {layer_->m_gameState.m_levelTime, layer_->m_attempts};

            for (auto* child : layer_->getChildrenExt()) {
                if (child->m_bVisible && (typeinfo_cast<PauseLayer*>(child) || typeinfo_cast<FLAlertLayer*>(child))) {
                    overlays.emplace_back(child);
                    child->m_bVisible = false;
                }
            }

            auto* renderer = gdopti::gpu::activeRenderer();
            const bool standalone = std::exchange(*standaloneRenderEnabled_, false);
            gdopti::gpu::setActiveRenderer(nullptr);
            beginPass(stock_);
            auto* shader = layer_->m_shaderLayer;
            std::optional<decltype(copyShaderVisitState(*shader))> shaderState;
            if (shader) shaderState.emplace(copyShaderVisitState(*shader));

            const auto ground = layer_->m_groundLayer;
            const auto ceiling = layer_->m_groundLayer2;
            const auto bottom = ground ? ground->getPosition() : CCPoint{};
            const auto top = ceiling ? ceiling->getPosition() : CCPoint{};
            croppedBackground = shader && shader->m_state.m_usesShaders ? layer_->m_background : nullptr;
            backgroundCrop.reset();
            stockPass = true;
            visit();
            stockPass = false;

            *standaloneRenderEnabled_ = standalone;
            gdopti::gpu::setActiveRenderer(renderer);
            beginPass(opti_);
            if (ground && ground == layer_->m_groundLayer && ground->getPosition() != bottom) ground->setPosition(bottom);
            if (ceiling && ceiling == layer_->m_groundLayer2 && ceiling->getPosition() != top) ceiling->setPosition(top);
            if (shaderState && shader == layer_->m_shaderLayer) shaderVisitState(*shader) = *shaderState;
            visit();
            gdopti::gpu::flushParticles();
            croppedBackground = nullptr;
            passFbo_ = 0;
        }

        const bool takeSnapshot = scan && visualCheck::stockComparisonReady(layer_);
        composite(viewport, scan, takeSnapshot);
        if (!takeSnapshot && diffCounter_) {
            kmGLPushMatrix();
            layer_->transform();
            diffCounter_->visit();
            kmGLPopMatrix();
        }
        if (!overlays.empty()) {
            for (const auto& overlay : overlays) overlay->m_bVisible = true;
            kmGLPushMatrix();
            layer_->transform();

            for (auto* child : layer_->getChildrenExt()) {
                if (std::ranges::any_of(overlays, [child](const auto& overlay) { return overlay.data() == child; })) {
                    child->visit();
                }
            }
            kmGLPopMatrix();
        }
        return true;
    }

    CCNode* layer() const { return layer_; }

    void restorePassViewport() const {

        if (passFbo_ && glInteger(GL_DRAW_FRAMEBUFFER_BINDING) == static_cast<GLint>(passFbo_)) {
            glViewport(0, 0, width_, height_);
        }
    }

private:
    template <class Visit>
    bool renderPaired(Visit visit) {

        if (!scanned_ && layer_->m_gameState.m_levelTime + 1.0 < visualCheck::practiceDiffSecond()) return false;
        const RenderDestination destination;
        const auto [x, y, width, height] = destination.viewport;
        if (!resize(width, height)) {
            ++unscanned_;
            return false;
        }
        beginPass(opti_);
        visit();
        gdopti::gpu::flushParticles();
        passFbo_ = 0;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, opti_.fbo);
        const double time = layer_->m_gameState.m_levelTime;

        const bool inWindow = !pairedWindow_ || (time >= (*pairedWindow_)[0] && time <= (*pairedWindow_)[1]);
        if (!layer_->m_isPaused && inWindow) {
            const auto packAlignment = glInteger(GL_PACK_ALIGNMENT);
            pixels_.resize(static_cast<size_t>(width) * height);
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glReadPixels(0, 0, width, height, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, pixels_.data());
            glPixelStorei(GL_PACK_ALIGNMENT, packAlignment);
            if (glGetError() == GL_NO_ERROR) {

                for (auto& pixel : pixels_) pixel &= 0x00ffffffu;
                const auto digest = geode::sha256({reinterpret_cast<const uint8_t*>(pixels_.data()),
                                                  pixels_.size() * sizeof(pixels_.front())});
                const std::array<uint32_t, 4> frame{static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                    static_cast<uint32_t>(layer_->m_attempts), static_cast<uint32_t>(layer_->m_gameState.m_currentProgress)};
                digests_.write(reinterpret_cast<const char*>(frame.data()), sizeof(frame));
                digests_.write(reinterpret_cast<const char*>(&time), sizeof(time));
                digests_.write(reinterpret_cast<const char*>(digest.data.data()), digest.data.size());
                ++scanned_;
            } else {
                ++unscanned_;
            }
        }
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, destination.draw);
        glBlitFramebuffer(0, 0, width, height, x, y, x + width, y + height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        return true;
    }

    void composite(const std::array<GLint, 4>& viewport, bool scan, bool snapshot) {
        const auto program = glInteger(GL_CURRENT_PROGRAM);
        const auto vao = glInteger(GL_VERTEX_ARRAY_BINDING);
        const auto activeTexture = glInteger(GL_ACTIVE_TEXTURE);
        constexpr std::array capabilities{GL_BLEND, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST,
                                          GL_CULL_FACE, GL_FRAMEBUFFER_SRGB, GL_COLOR_LOGIC_OP,
                                          GL_RASTERIZER_DISCARD, GL_MULTISAMPLE};
        std::array<GLboolean, capabilities.size()> enabled{};
        for (size_t i = 0; i < capabilities.size(); ++i) {
            enabled[i] = glIsEnabled(capabilities[i]);
            if (enabled[i]) glDisable(capabilities[i]);
        }
        std::array<GLboolean, 4> colorMask{};
        glGetBooleanv(GL_COLOR_WRITEMASK, colorMask.data());
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glActiveTexture(GL_TEXTURE0);
        const auto stockBinding = glInteger(GL_TEXTURE_BINDING_2D);
        glBindTexture(GL_TEXTURE_2D, stock_.color);
        glActiveTexture(GL_TEXTURE1);
        const auto optiBinding = glInteger(GL_TEXTURE_BINDING_2D);
        glBindTexture(GL_TEXTURE_2D, opti_.color);

        glUseProgram(program_);
        glUniform2i(originUniform_, viewport[0], viewport[1]);
        glUniform1i(countUniform_, scan);
        glBindVertexArray(vao_);
        const CounterBinding binding(counter_);
        if (scan) {
            const uint32_t zero = 0;
            glBufferSubData(GL_ATOMIC_COUNTER_BUFFER, 0, sizeof(zero), &zero);
        }
        glDrawArrays(GL_TRIANGLES, 0, 3);
        if (scan) {
            gdopti::gl::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
            uint32_t diffPixelCount = std::numeric_limits<uint32_t>::max();
            glGetBufferSubData(GL_ATOMIC_COUNTER_BUFFER, 0, sizeof(diffPixelCount), &diffPixelCount);
            record(diffPixelCount);
            if (diffPixelCount > 0 && diffPixelCount <= uint64_t(width_) * height_) {
                maybeDumpDiagnostics(diffPixelCount);
            }
            if (snapshot) {
                log::info("Live Pixel Diff snapshot: differing RGB pixels={} at {:.9f} s",
                          diffPixelCount, frame_.time);
                const auto read = glInteger(GL_READ_FRAMEBUFFER_BINDING);
                const auto [x, y, width, height] = viewport;
                glBindFramebuffer(GL_READ_FRAMEBUFFER, opti_.fbo);
                glBlitFramebuffer(0, 0, width, height, x, y, x + width, y + height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
            }
        }

        glBindVertexArray(vao);
        glUseProgram(program);
        glBindTexture(GL_TEXTURE_2D, optiBinding);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, stockBinding);
        glActiveTexture(activeTexture);
        glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
        for (size_t i = 0; i < capabilities.size(); ++i) {
            if (enabled[i]) glEnable(capabilities[i]);
        }
    }

    void record(uint32_t diffPixelCount) {
        if (diffPixelCount > uint64_t(width_) * height_) {
            ++unscanned_;
            previousDiffered_ = false;
            log::warn("Live Pixel Diff counter read failed at level_time_s={:.9f}", frame_.time);
            return;
        }
        if (scanned_++ == 0) first_ = frame_;
        if (diffPixelCount != 0) {
            ++differing_;
            if (diffCounter_) {
                diffCounter_->setString(fmt::format("Differing frames: {}", differing_).c_str());
                diffCounter_->setColor({255, 100, 100});
            }
            log::info("Live Pixel Diff frame: frame={}, attempt={}, level_time_s={:.9f}, diffPixelCount={}",
                      scanned_, frame_.attempt, frame_.time, diffPixelCount);
            if (diffPixelCount > worstPixels_) {
                worstPixels_ = diffPixelCount;
                worst_ = frame_;
            }
            if (previousDiffered_ && last_.attempt == frame_.attempt && last_.time <= frame_.time) {
                ranges_.back().lastTime = frame_.time;
                ++ranges_.back().frames;
            } else {
                ranges_.push_back({frame_, frame_.time, 1});
            }
        }
        previousDiffered_ = diffPixelCount != 0;
        last_ = frame_;
    }

    static bool diagnosticsEnabled() {
        static const bool launchFlag = Mod::get()->getLaunchFlag("live-diff-diagnostics");
        if (launchFlag) return true;
        auto* mod = Mod::get();
        return mod->getSettingValue<bool>("debug-options") && mod->getSettingValue<bool>("live-diff-diagnostics");
    }

    void maybeDumpDiagnostics(uint32_t diffPixelCount) {
        if (!diagnosticsEnabled() || !layer_ || diagDumps_ >= 24) return;
        const bool trigger =
            diagDumps_ == 0 ||
            std::fabs(frame_.time - lastDiagTime_) >= 3.0 ||
            diffPixelCount >= std::max<uint32_t>(lastDiagMaxPixels_ * 4u, 200u) ||
            (frame_.attempt != lastDiagAttempt_ && std::fabs(frame_.time - lastDiagTime_) >= 0.25);
        if (!trigger) return;

        ++diagDumps_;
        lastDiagTime_ = frame_.time;
        lastDiagAttempt_ = frame_.attempt;
        lastDiagMaxPixels_ = std::max(lastDiagMaxPixels_, diffPixelCount);

        const auto readFbo = glInteger(GL_READ_FRAMEBUFFER_BINDING);
        const auto packAlignment = glInteger(GL_PACK_ALIGNMENT);
        const size_t total = static_cast<size_t>(width_) * height_;
        std::vector<uint32_t> stockPx(total);
        std::vector<uint32_t> optiPx(total);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, stock_.fbo);
        glReadPixels(0, 0, width_, height_, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, stockPx.data());
        glBindFramebuffer(GL_READ_FRAMEBUFFER, opti_.fbo);
        glReadPixels(0, 0, width_, height_, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, optiPx.data());
        glPixelStorei(GL_PACK_ALIGNMENT, packAlignment);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, readFbo);

        int minX = width_, minY = height_, maxX = -1, maxY = -1;
        int maxDelta = 0, worstX = -1, worstY = -1;
        uint32_t worstStock = 0, worstOpti = 0;
        uint32_t verifiedCount = 0;
        for (int y = 0; y < height_; ++y) {
            const size_t row = static_cast<size_t>(y) * width_;
            for (int x = 0; x < width_; ++x) {
                const uint32_t s = stockPx[row + x] & 0x00ffffffu;
                const uint32_t o = optiPx[row + x] & 0x00ffffffu;
                if (s == o) continue;
                ++verifiedCount;
                minX = std::min(minX, x);
                maxX = std::max(maxX, x);
                minY = std::min(minY, y);
                maxY = std::max(maxY, y);
                const int db = std::abs(int(s & 0xff) - int(o & 0xff));
                const int dg = std::abs(int((s >> 8) & 0xff) - int((o >> 8) & 0xff));
                const int dr = std::abs(int((s >> 16) & 0xff) - int((o >> 16) & 0xff));
                const int d = std::max({dr, dg, db});
                if (d > maxDelta) {
                    maxDelta = d;
                    worstX = x;
                    worstY = y;
                    worstStock = s;
                    worstOpti = o;
                }
            }
        }
        log::info(
            "Live Diff Diag #{}: attempt={} t={:.6f} px={} (readback={}) screenBox=[{},{}..{},{}]/{}x{} "
            "maxChDelta={} worstPx=({},{}) stockRGB=({},{},{}) optiRGB=({},{},{})",
            diagDumps_, frame_.attempt, frame_.time, diffPixelCount, verifiedCount,
            minX, minY, maxX, maxY, width_, height_, maxDelta, worstX, worstY,
            (worstStock >> 16) & 0xff, (worstStock >> 8) & 0xff, worstStock & 0xff,
            (worstOpti >> 16) & 0xff, (worstOpti >> 8) & 0xff, worstOpti & 0xff
        );

        std::array<float, 4> worldBox{0.0f, 0.0f, 0.0f, 0.0f};
        bool hasWorldBox = false;
        if (maxX >= minX && layer_->m_objectLayer && width_ > 0 && height_ > 0) {
            const auto winSize = CCDirector::get()->getWinSize();
            const float sx = winSize.width / static_cast<float>(width_);
            const float sy = winSize.height / static_cast<float>(height_);
            const std::array<CCPoint, 4> corners = {
                CCPoint{minX * sx, minY * sy},
                CCPoint{maxX * sx, minY * sy},
                CCPoint{minX * sx, maxY * sy},
                CCPoint{maxX * sx, maxY * sy},
            };
            float wMinX = std::numeric_limits<float>::max();
            float wMinY = std::numeric_limits<float>::max();
            float wMaxX = -std::numeric_limits<float>::max();
            float wMaxY = -std::numeric_limits<float>::max();
            for (const auto& c : corners) {
                const auto w = layer_->m_objectLayer->convertToNodeSpace(c);
                wMinX = std::min(wMinX, w.x);
                wMinY = std::min(wMinY, w.y);
                wMaxX = std::max(wMaxX, w.x);
                wMaxY = std::max(wMaxY, w.y);
            }
            if (std::isfinite(wMinX) && std::isfinite(wMaxX)) {
                worldBox = {wMinX, wMinY, wMaxX, wMaxY};
                hasWorldBox = true;
            }
        }
        if (auto* renderer = gdopti::gpu::activeRenderer()) {
            renderer->dumpLiveDiffDiagnostics(frame_.attempt, frame_.time, diffPixelCount, worldBox, hasWorldBox);
        }
    }

    bool resize(GLsizei width, GLsizei height) {
        if (width == width_ && height == height_) return (paired_ || stock_.fbo) && opti_.fbo;
        if (stock_.fbo) stock_.release();
        if (opti_.fbo) opti_.release();
        width_ = width;
        height_ = height;
        if (width <= 0 || height <= 0) return false;

        const auto texture = glInteger(GL_TEXTURE_BINDING_2D);
        const auto renderbuffer = glInteger(GL_RENDERBUFFER_BINDING);
        const bool complete = (paired_ || stock_.allocate(width, height)) && opti_.allocate(width, height);
        glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
        glBindTexture(GL_TEXTURE_2D, texture);
        if (!complete) {
            log::warn("Live Pixel Diff could not allocate {} × {} framebuffers", width, height);
            stock_.release();
            opti_.release();
        }
        return complete;
    }

    void beginPass(const DiffTarget& target) {
        passFbo_ = target.fbo;
        glBindFramebuffer(GL_FRAMEBUFFER, passFbo_);
        glViewport(0, 0, width_, height_);
        const bool scissor = glIsEnabled(GL_SCISSOR_TEST);
        if (scissor) glDisable(GL_SCISSOR_TEST);
        std::array<GLboolean, 4> colorMask{};
        glGetBooleanv(GL_COLOR_WRITEMASK, colorMask.data());
        GLboolean depthMask = GL_TRUE;
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
        const auto frontStencilMask = glInteger(GL_STENCIL_WRITEMASK);
        const auto backStencilMask = glInteger(GL_STENCIL_BACK_WRITEMASK);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        glStencilMask(~0u);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        glStencilMaskSeparate(GL_FRONT, frontStencilMask);
        glStencilMaskSeparate(GL_BACK, backStencilMask);
        glDepthMask(depthMask);
        glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
        if (scissor) glEnable(GL_SCISSOR_TEST);
    }

    DiffTarget stock_;
    DiffTarget opti_;
    GLsizei width_ = 0;
    GLsizei height_ = 0;
    GLuint passFbo_ = 0;
    GLuint program_ = 0;
    GLuint vao_ = 0;
    GLuint counter_ = 0;
    GLint originUniform_ = -1;
    GLint countUniform_ = -1;
    PlayLayer* layer_ = nullptr;
    bool* standaloneRenderEnabled_ = nullptr;
    std::string levelName_;
    FrameStamp frame_, first_, last_, worst_;
    uint64_t scanned_ = 0, differing_ = 0, unscanned_ = 0;
    uint32_t worstPixels_ = 0;
    bool previousDiffered_ = false;
    bool paired_ = false;
    std::optional<std::array<unsigned, 2>> pairedWindow_;
    std::ofstream digests_;
    std::vector<uint32_t> pixels_;
    bool reported_ = false;
    std::vector<DiffRange> ranges_;
    Ref<CCLabelBMFont> diffCounter_;
    uint32_t diagDumps_ = 0;
    double lastDiagTime_ = -1e9;
    int lastDiagAttempt_ = -1;
    uint32_t lastDiagMaxPixels_ = 0;
};

LivePixelDiff liveDiff;
std::array<Hook*, 2> hooks{};

void registerHook(auto& modification, size_t index) {
    for (auto& [name, hook] : modification.m_hooks) {
        hook->setAutoEnable(false);
        hooks[index] = hook.get();
    }
}
}

class $modify(LiveDiffPlayLayerVisit, GJBaseGameLayer) {
    static void onModify(auto& self) { registerHook(self, 0); }

    void visit() {
        if (static_cast<CCNode*>(this) == liveDiff.layer() &&
            liveDiff.render([this] { GJBaseGameLayer::visit(); })) return;
        GJBaseGameLayer::visit();
    }
};

class $modify(LiveDiffRenderTextureEnd, CCRenderTexture) {
    static void onModify(auto& self) { registerHook(self, 1); }

    void end() {
        CCRenderTexture::end();
        liveDiff.restorePassViewport();
    }
};

bool gdopti::gpu::isLivePixelDiffActive() {
    return liveDiff.layer() != nullptr;
}

bool gdopti::gpu::isDiffBackground(CCSprite* sprite) {
    return sprite == croppedBackground;
}

void gdopti::gpu::useFrameBackgroundCrop(CCSprite* sprite) {
    auto& quad = sprite->m_sQuad;
    if (stockPass) {
        backgroundCrop.emplace(sprite->getTexture(), sprite->getTextureRect(), quad);
    } else if (backgroundCrop && backgroundCrop->texture == sprite->getTexture() &&
               !sprite->getTextureRect().equals(backgroundCrop->rect)) {

        const auto useCrop = [](auto& dst, const auto& src) {
            dst.vertices.x = src.vertices.x;
            dst.vertices.y = src.vertices.y;
            dst.texCoords = src.texCoords;
        };
        const auto& crop = backgroundCrop->quad;
        useCrop(quad.bl, crop.bl);
        useCrop(quad.br, crop.br);
        useCrop(quad.tl, crop.tl);
        useCrop(quad.tr, crop.tr);
    }
}

bool gdopti::gpu::isLivePixelDiffStockPass() {
    return stockPass;
}

bool gdopti::gpu::detachedDiffRequested() {
    static const bool enabled = Mod::get()->getLaunchFlag("diff-detached") && visualCheck::practiceDiffSecond() != 0;
    return enabled;
}

bool gdopti::gpu::pairedDiffRequested() {
    static const bool enabled = detachedDiffRequested() || Mod::get()->getLaunchFlag("diff-paired");
    return enabled;
}

bool gdopti::gpu::startLivePixelDiff(PlayLayer& layer, bool& standaloneRenderEnabled) {
    if (!gl::init() || !gl::GetIntegeri_v || !glGetInteger64i_v || !glGetBufferSubData) return false;
    if (liveDiff.init(layer, standaloneRenderEnabled)) {
        for (auto* hook : hooks) {
            if (!hook) break;
            if (auto result = hook->enable(); result.isErr()) {
                log::warn("Live Pixel Diff could not enable {}: {}", hook->getDisplayName(), result.unwrapErr());
                break;
            }
        }
        if (std::ranges::all_of(hooks, [](auto* hook) { return hook && hook->isEnabled(); })) {
            log::info("Live Pixel Diff active for this level");
            return true;
        }
    }
    stopLivePixelDiff();
    return false;
}

void gdopti::gpu::stopLivePixelDiff() {
    for (auto* hook : hooks) {
        if (!hook || !hook->isEnabled()) continue;
        if (auto result = hook->disable(); result.isErr()) {
            log::warn("Live Pixel Diff could not disable {}: {}", hook->getDisplayName(), result.unwrapErr());
        }
    }
    liveDiff.shutdown();
}

$execute {
    geode::GameEvent(geode::GameEventType::Exiting).listen([] { liveDiff.report(); }).leak();
}

#endif
