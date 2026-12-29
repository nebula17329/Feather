#include "AppleMetal.hpp"
#ifdef GEODE_IS_WINDOWS
#include "ParticleBatch.hpp"
#include "DirtyRedraw.hpp"
#include "ParticleSimOptimization.hpp"
#include "ParticleDrawBarriers.hpp"
#include "GLFunctions.hpp"
#include "GpuStageProfile.hpp"
#include "LivePixelDiff.hpp"
#include "ShaderVariants.hpp"
#include "GpuSceneQueries.hpp"
#include <Geode/loader/GameEvent.hpp>

#include <Geode/Geode.hpp>
#include <Geode/cocos/kazmath/include/kazmath/GL/matrix.h>
#include <Geode/modify/CCNode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/CCParticleSystemQuad.hpp>
#include <Geode/modify/CCParticleBatchNode.hpp>
#include <Geode/modify/ShaderLayer.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include "ReplayMatrix.hpp"
#include <utility>

using namespace geode::prelude;

thread_local bool gdopti::gpu::particleBarrierPending = false;

namespace {
constexpr unsigned maxQuads = 16384;
constexpr unsigned maxEmitters = 4096;
constexpr unsigned inlineMatrices = 32;
constexpr unsigned mappedSliceCount = 8;
constexpr unsigned mappedSliceQuads = maxQuads * 2;

using StreamQuad = ccV3F_C4B_T2F_Quad;
static_assert(sizeof(StreamQuad) == 96 && sizeof(kmMat4) == 64);
static_assert(offsetof(StreamQuad, tl) == 0 && offsetof(StreamQuad, bl) == 24 &&
              offsetof(StreamQuad, tr) == 48 && offsetof(StreamQuad, br) == 72);
constexpr unsigned streamQuads = mappedSliceCount * mappedSliceQuads;
constexpr size_t matrixStart = streamQuads * sizeof(GLuint);
constexpr size_t vertexStart = matrixStart + mappedSliceCount * maxEmitters * sizeof(kmMat4);
constexpr GLsizeiptr streamBytes = vertexStart + streamQuads * sizeof(StreamQuad);
constexpr unsigned orphanQuads = 4 * maxQuads;
constexpr GLsizeiptr orphanBytes = vertexStart + orphanQuads * sizeof(StreamQuad);

constexpr auto vertexSource = R"glsl(
layout(location = 0) in vec4 a_position;
layout(location = 1) in vec4 a_color;
layout(location = 2) in vec2 a_texCoord;
#ifdef INLINE_MATRICES
layout(location = 3) in uint emitter;
uniform mat4 transforms[INLINE_MATRICES];
#else
layout(std430, binding = 7) readonly buffer ParticleStream {
    uint indices[PARTICLE_QUADS];
    mat4 transforms[];
};
#endif
out vec4 v_fragmentColor;
out vec2 v_texCoord;
void main() {
#ifndef INLINE_MATRICES
    uint emitter = indices[gl_VertexID >> 2];
#endif
    gl_Position = transforms[emitter] * a_position;
    v_fragmentColor = a_color;
    v_texCoord = a_texCoord;
}
)glsl";

constexpr auto fragmentSource = R"glsl(
layout(binding = 0) uniform sampler2D CC_Texture0;
in vec4 v_fragmentColor;
in vec2 v_texCoord;
out vec4 color;
void main() {
    color = v_fragmentColor * texture(CC_Texture0, v_texCoord);
}
)glsl";

GLuint compileShader(GLenum type, const char* source, bool compact = false) {
    const auto shader = glCreateShader(type);
    if (!shader) return 0;
    const auto header = compact ? fmt::format("#version 430 core\n#define INLINE_MATRICES {}\n", inlineMatrices)
                                : fmt::format("#version 430 core\n#define PARTICLE_QUADS {}\n", streamQuads);
    std::array sources{header.c_str(), source};
    glShaderSource(shader, sources.size(), sources.data(), nullptr);
    glCompileShader(shader);
    GLint status;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
    if (status) return shader;

    std::array<GLchar, 512> message{};
    glGetShaderInfoLog(shader, message.size(), nullptr, message.data());
    log::warn("Particle shader compilation failed: {}", message.data());
    glDeleteShader(shader);
    return 0;
}

struct Material {
    CCGLProgram* shader;
    GLuint texture;
    ccBlendFunc blend;

    bool operator==(const Material& other) const {
        return shader == other.shader && texture == other.texture &&
            blend.src == other.blend.src && blend.dst == other.blend.dst;
    }
};

struct DrawCounts {
    uint64_t emitters = 0;
    uint64_t draws = 0;
    uint64_t quads = 0;
    uint64_t stock = 0;
    unsigned positionTypes = 0;
    uint64_t shaderEmitters = 0;
    uint64_t additiveEmitters = 0;
};

enum class RestoreState { all, vertexArray, none };

struct ParticleBatch {
    bool init();
    void releaseBuffers(bool destroy = true);
    bool createBuffers();
    bool submit(CCParticleSystemQuad* emitter, unsigned count);
    void flush(RestoreState restore = RestoreState::all);

    PlayLayer* layer = nullptr;
    gdopti::gpu::GpuStageProfile* stageProfile = nullptr;
    CCGLProgram* stockShader = nullptr;
    HGLRC context = nullptr;
    bool collectCounts = false;
    GLuint program = 0;
    GLuint compactProgram = 0;
    GLint transformsLocation = -1;
    GLuint vertexStream = 0;
    GLuint vao = 0;
    GLuint vbo = 0;
    GLuint ebo = 0;
    GLuint mappedVbo = 0;
    std::byte* mapping = nullptr;
    std::array<GLsync, mappedSliceCount> sliceFences{};
    unsigned mappedSlice = 0;
    unsigned mappedUsed = 0;
    unsigned mappedMatrices = 0;
    bool mappedBatch = false;
    bool deferNativeUploads = false;
    unsigned streamUsed = 0;
    unsigned streamMatrices = 0;
    unsigned quadCount = 0;
    unsigned emitterCount = 0;
    Material material{};
    std::array<StreamQuad, maxQuads> quads;
    std::array<GLuint, maxQuads> indices;
    std::array<unsigned, maxEmitters> lengths;
    std::array<kmMat4, maxEmitters> transforms;
    DrawCounts frame;
    DrawCounts total;
};

ParticleBatch batch;
std::unique_ptr<gdopti::gpu::ShaderVariants> variants;
gdopti::gpu::GpuSceneQueries sceneQueries;
thread_local bool inScene = false;
thread_local bool inParticleUpdate = false;
thread_local ShaderLayer* visitingShaderLayer = nullptr;

bool isPlayerEmitter(CCParticleSystemQuad* emitter, const PlayerObject* player) {
    if (!player) return false;

    const std::array emitters{player->m_playerGroundParticles, player->m_trailingParticles,
        player->m_shipClickParticles, player->m_vehicleGroundParticles, player->m_ufoClickParticles,
        player->m_robotBurstParticles, player->m_dashParticles, player->m_swingBurstParticles1,
        player->m_swingBurstParticles2, player->m_landParticles0, player->m_landParticles1};
    return std::ranges::find(emitters, emitter) != emitters.end() ||
        (player->m_particleSystems && player->m_particleSystems->containsObject(emitter));
}

bool ParticleBatch::init() {
    context = wglGetCurrentContext();
    if (!context) return false;
    stockShader = CCShaderCache::sharedShaderCache()->programForKey(kCCShader_PositionTextureColor);
    if (!stockShader || !gdopti::gl::BindVertexBuffer || !gdopti::gl::VertexAttribFormat ||
        !gdopti::gl::VertexAttribBinding || !gdopti::gl::VertexAttribIFormat ||
        !gdopti::gl::DrawElementsBaseVertex) return false;

    const auto link = [](GLuint& program, bool compact) {
        const auto vertex = compileShader(GL_VERTEX_SHADER, vertexSource, compact);
        const auto fragment = compileShader(GL_FRAGMENT_SHADER, fragmentSource);
        if (vertex && fragment) {
            program = glCreateProgram();
            glAttachShader(program, vertex);
            glAttachShader(program, fragment);
            glLinkProgram(program);
        }
        if (vertex) glDeleteShader(vertex);
        if (fragment) glDeleteShader(fragment);
        if (!program) return false;

        GLint linked;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked) {
            std::array<GLchar, 512> message{};
            glGetProgramInfoLog(program, message.size(), nullptr, message.data());
            log::warn("Particle shader link failed: {}", message.data());
            return false;
        }

        return true;
    };
    if (!link(program, false) || !link(compactProgram, true)) return false;
    transformsLocation = glGetUniformLocation(compactProgram, "transforms[0]");
    return transformsLocation >= 0 && createBuffers();
}

bool ParticleBatch::createBuffers() {
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ebo);
    if (!vao || !vbo || !ebo) return false;

    GLint previousVao, previousBuffer;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousVao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &previousBuffer);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, orphanBytes, nullptr, GL_STREAM_DRAW);
    GLint vboBytes = 0;
    glGetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &vboBytes);
    streamUsed = streamMatrices = 0;
    if (gdopti::gl::BufferStorage && glMapBufferRange && glFenceSync && glClientWaitSync && glDeleteSync) {
        glGenBuffers(1, &mappedVbo);
        if (mappedVbo) {
            constexpr GLsizeiptr bytes = streamBytes;
            constexpr GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
            glBindBuffer(GL_ARRAY_BUFFER, mappedVbo);
            gdopti::gl::BufferStorage(GL_ARRAY_BUFFER, bytes, nullptr, flags);
            GLint allocated = 0;
            glGetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &allocated);
            if (allocated == bytes) {
                mapping = static_cast<std::byte*>(glMapBufferRange(GL_ARRAY_BUFFER, 0, bytes, flags));
            }
            if (!mapping) {
                glDeleteBuffers(1, &mappedVbo);
                mappedVbo = 0;
            }
        }
    }

    std::array<GLushort, maxQuads * 6> indices;
    for (unsigned i = 0; i < maxQuads; ++i) {
        const auto first = static_cast<GLushort>(i * 4);
        constexpr std::array order{0, 1, 2, 3, 2, 1};
        for (size_t j = 0; j < order.size(); ++j) indices[i * 6 + j] = first + order[j];
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices.data(), GL_STATIC_DRAW);
    GLint eboBytes = 0;
    glGetBufferParameteriv(GL_ELEMENT_ARRAY_BUFFER, GL_BUFFER_SIZE, &eboBytes);

    gdopti::gl::VertexAttribFormat(0, 3, GL_FLOAT, GL_FALSE, offsetof(ccV3F_C4B_T2F, vertices));
    gdopti::gl::VertexAttribFormat(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(ccV3F_C4B_T2F, colors));
    gdopti::gl::VertexAttribFormat(2, 2, GL_FLOAT, GL_FALSE, offsetof(ccV3F_C4B_T2F, texCoords));
    for (GLuint i = 0; i < 3; ++i) {
        gdopti::gl::VertexAttribBinding(i, 0);
        glEnableVertexAttribArray(i);
    }
    gdopti::gl::VertexAttribIFormat(3, 1, GL_UNSIGNED_BYTE, 0);
    gdopti::gl::VertexAttribBinding(3, 1);
    glEnableVertexAttribArray(3);
    vertexStream = 0;
    glBindVertexArray(previousVao);
    glBindBuffer(GL_ARRAY_BUFFER, previousBuffer);
    return vboBytes == orphanBytes && eboBytes == sizeof(indices);
}

void ParticleBatch::releaseBuffers(bool destroy) {
    for (auto& fence : sliceFences) {
        if (destroy && fence) glDeleteSync(fence);
        fence = nullptr;
    }
    if (destroy && mappedVbo) glDeleteBuffers(1, &mappedVbo);
    mappedVbo = mappedSlice = mappedUsed = mappedMatrices = 0;
    mapping = nullptr;
    mappedBatch = false;
    if (destroy && vao) glDeleteVertexArrays(1, &vao);
    if (destroy && vbo) glDeleteBuffers(1, &vbo);
    if (destroy && ebo) glDeleteBuffers(1, &ebo);
    vao = vbo = ebo = 0;
}

kmMat4 particleTransform(const kmMat4& projection, const kmMat4& modelView) {
    kmMat4 result;
    gdopti::gpu::mulMat4(projection.mat, modelView.mat, result.mat);
    return result;
}

bool ParticleBatch::submit(CCParticleSystemQuad* emitter, unsigned count) {
    using namespace gdopti::gpu;
    GpuStageTimer timer(stageProfile, GpuStage::particleSubmit);
    const auto shader = emitter->getShaderProgram();
    if (shader != stockShader || !emitter->m_pQuads || !count || count > maxQuads ||
        !emitter->m_pBuffersVBO[0] || !emitter->m_pBuffersVBO[1] || emitter->getBatchNode()) {
        timer.stop();
        flush();
        if (collectCounts) ++frame.stock;
        return false;
    }

    const Material next{shader, emitter->getTexture()->getName(), emitter->getBlendFunc()};
    const auto capacity = mappedBatch ? std::min(maxQuads, mappedSliceQuads - mappedUsed) : maxQuads;
    if (!(material == next) || quadCount + count > capacity ||
        emitterCount == (mappedBatch ? maxEmitters - mappedMatrices : maxEmitters)) {
        timer.stop();
        flush(RestoreState::vertexArray);
        timer.next(GpuStage::particleSubmit, false);
    }
    if (!emitterCount) {
        mappedBatch = mapping != nullptr;
        if (mappedBatch && (mappedUsed + count > mappedSliceQuads || mappedMatrices == maxEmitters)) {
            auto& fence = sliceFences[mappedSlice];
            fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            if (!fence) mapping = nullptr;
            mappedSlice = (mappedSlice + 1) % mappedSliceCount;
            mappedUsed = mappedMatrices = 0;
            mappedBatch = mapping != nullptr;
        }
        if (mappedBatch && sliceFences[mappedSlice]) {
            auto& fence = sliceFences[mappedSlice];
            const auto status = glClientWaitSync(fence, 0, 0);
            mappedBatch = status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED;
            if (mappedBatch) glDeleteSync(std::exchange(fence, nullptr));
        }
        material = next;
        ccGLEnable(emitter->getGLServerState());
        shader->use();
        ccGLBindTexture2D(material.texture);
        ccGLBlendFunc(material.blend.src, material.blend.dst);
        ccGLEnableVertexAttribs(kCCVertexAttribFlag_PosColorTex);
    }

    kmMat4 projection, modelView;
    kmGLGetMatrix(KM_GL_PROJECTION, &projection);
    kmGLGetMatrix(KM_GL_MODELVIEW, &modelView);
    transforms[emitterCount] = particleTransform(projection, modelView);
    const unsigned first = mappedBatch ? mappedSlice * mappedSliceQuads + mappedUsed : 0;
    auto* output = mappedBatch ? mapping + vertexStart : reinterpret_cast<std::byte*>(quads.data());
    std::memcpy(output + (first + quadCount) * sizeof(StreamQuad), emitter->m_pQuads, count * sizeof(StreamQuad));
    lengths[emitterCount] = count;
    quadCount += count;
    if (emitterCount++ == 0) particleBarrierPending = true;
    if (!collectCounts) return true;
    ++frame.emitters;
    frame.quads += count;
    const auto positionType = static_cast<unsigned>(emitter->getPositionType());
    if (positionType <= kCCPositionTypeGrouped) frame.positionTypes |= 1u << positionType;
    frame.additiveEmitters += next.blend.dst == GL_ONE;
    return true;
}

void ParticleBatch::flush(RestoreState restore) {
    if (!quadCount) return;
    gdopti::gpu::GpuStageTimer timer(stageProfile, gdopti::gpu::GpuStage::particleFlush);
    gdopti::gpu::GpuStageTimer detail(stageProfile, gdopti::gpu::GpuStage::particleState);
    gdopti::gpu::particleBarrierPending = false;
    const auto count = std::exchange(quadCount, 0);
    const auto matrices = std::exchange(emitterCount, 0);
    if (stageProfile && visitingShaderLayer && visitingShaderLayer->m_renderTexture &&
        gdopti::gpu::particleDrawFramebuffer() == visitingShaderLayer->m_renderTexture->m_uFBO) {
        frame.shaderEmitters += matrices;
    }
    const auto previousVao = restore == RestoreState::none ? 0 : gdopti::gpu::trackedParticleVertexArray();
    GLint previousProgram = 0;
    if (restore == RestoreState::all) {

        const auto knownProgram = gdopti::gpu::trackedParticleProgram();
        if (knownProgram && knownProgram == material.shader->getProgram()) {
            previousProgram = static_cast<GLint>(knownProgram);
        } else {
            glGetIntegerv(GL_CURRENT_PROGRAM, &previousProgram);
            if (stageProfile) ++stageProfile->particleProgramQueries;
        }
    }
    glBindVertexArray(vao);

    const bool namedBuffers = gdopti::gl::NamedBufferData && gdopti::gl::NamedBufferSubData;
    detail.next(gdopti::gpu::GpuStage::particleUpload);
    unsigned first;
    const auto buffer = mappedBatch ? mappedVbo : vbo;
    const bool compact = matrices <= inlineMatrices;
    const auto writeIndices = [&](GLuint* dst, unsigned matrix) {
        for (unsigned i = 0; i < matrices; ++i) {
            std::fill_n(dst, lengths[i], compact ? i * 0x01010101u : matrix + i);
            dst += lengths[i];
        }
    };
    if (mappedBatch) {
        first = mappedSlice * mappedSliceQuads + mappedUsed;
        const auto matrix = mappedSlice * maxEmitters + mappedMatrices;
        writeIndices(reinterpret_cast<GLuint*>(mapping) + first, matrix);
        if (!compact) {
            std::memcpy(mapping + matrixStart + matrix * sizeof(kmMat4), transforms.data(), matrices * sizeof(kmMat4));
            mappedMatrices += matrices;
        }
        mappedUsed += count;
    } else {

        if (!namedBuffers) glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, vbo);
        if (streamUsed + count > orphanQuads || streamMatrices + matrices > mappedSliceCount * maxEmitters) {
            if (namedBuffers) gdopti::gl::NamedBufferData(vbo, orphanBytes, nullptr, GL_STREAM_DRAW);
            else glBufferData(GL_ELEMENT_ARRAY_BUFFER, orphanBytes, nullptr, GL_STREAM_DRAW);
            streamUsed = streamMatrices = 0;
        }
        const auto upload = [&](GLintptr offset, GLsizeiptr bytes, const void* data) {
            if (namedBuffers) gdopti::gl::NamedBufferSubData(vbo, offset, bytes, data);
            else glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, offset, bytes, data);
        };
        first = streamUsed;
        writeIndices(indices.data(), streamMatrices);
        upload(first * sizeof(GLuint), count * sizeof(GLuint), indices.data());
        if (!compact) {
            upload(matrixStart + streamMatrices * sizeof(kmMat4), matrices * sizeof(kmMat4), transforms.data());
            streamMatrices += matrices;
        }
        upload(vertexStart + first * sizeof(StreamQuad), count * sizeof(StreamQuad), quads.data());
        if (!namedBuffers) glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        streamUsed += count;
    }
    if (vertexStream != buffer) {
        gdopti::gl::BindVertexBuffer(0, buffer, vertexStart, sizeof(ccV3F_C4B_T2F));
        gdopti::gl::BindVertexBuffer(1, buffer, 0, sizeof(GLubyte));
        vertexStream = buffer;
    }

    if (!compact) gdopti::gl::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, buffer);

    detail.next(gdopti::gpu::GpuStage::particleDraw);

    const auto active = compact ? compactProgram : program;
    if (restore == RestoreState::all) glUseProgram(active);
    else ccGLUseProgram(active);
    if (compact) glUniformMatrix4fv(transformsLocation, matrices, GL_FALSE, transforms.front().mat);
    gdopti::gl::DrawElementsBaseVertex(GL_TRIANGLES, count * 6, GL_UNSIGNED_SHORT, nullptr, first * 4);
    if (restore == RestoreState::all) glUseProgram(previousProgram);
    if (restore != RestoreState::none) glBindVertexArray(previousVao);
    if (!compact) gdopti::gl::BindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, 0);
    CC_INCREMENT_GL_DRAWS(1);
    if (collectCounts) ++frame.draws;
}

Hook* sceneVisitHook = nullptr;
Hook* particleDrawHook = nullptr;
Hook* potatoParticleDrawHook = nullptr;
Hook* potatoBatchDrawHook = nullptr;

bool playerEmitter(CCParticleSystemQuad* emitter) {
    return isPlayerEmitter(emitter, batch.layer->m_player1) || isPlayerEmitter(emitter, batch.layer->m_player2);
}
}

void gdopti::gpu::startParticleBatching(PlayLayer* layer, GpuStageProfile* profile, bool halfWorld,
                                      bool stripParticles, bool allowStreaming) {
    const bool potatoMode = halfWorld || stripParticles;
    if (batch.layer == layer || Mod::get()->getLaunchFlag("snapshot-hide-particles")) return;
    if (batch.layer) stopParticleBatching(batch.layer);
    const bool compute = allowStreaming && gl::init();
    if (!compute && !potatoMode) return;

    batch.layer = layer;
    static GpuStageProfile standalone;
    if (!profile && Mod::get()->getLaunchFlag("profile-gpu-stages")) {
        standalone = {};
        profile = &standalone;
    }
    batch.stageProfile = profile;
    batch.collectCounts = profile || Mod::get()->getLaunchFlag("profile") || Mod::get()->getLaunchFlag("frame-only");
    const bool canStream = compute && sceneVisitHook && batch.init();
    const bool canTrack = canStream || (potatoMode && glBindFramebuffer && glBlitFramebuffer && glBindVertexArray);
    const bool tracking = canTrack && installParticleDrawBarriers(halfWorld);
    if (!tracking) removeParticleDrawBarriers();
    const bool streaming = canStream && tracking && sceneVisitHook->enable().isOk();
    batch.deferNativeUploads = streaming && !potatoMode;
    if (batch.deferNativeUploads) startParticleWorkers();
    if (!streaming && !potatoMode) {
        stopParticleBatching(layer);
        return;
    }
    bool stockComposite = false;
    if (streaming && profile) {
        auto* mod = Mod::get();
        stockComposite = mod->getLaunchFlag("profile-stock-composite");
        sceneQueries.init(mod->getLaunchArgument("profile-gpu-windows").value_or(""),
                          stockComposite || mod->getLaunchFlag("profile-composite"));
    }
    if (streaming && !potatoMode && !stockComposite && layer->m_shaderLayer) {
        auto compiler = std::make_unique<ShaderVariants>();
        if (compiler->start(*layer->m_shaderLayer, profile != nullptr)) variants = std::move(compiler);
        else log::info("GPU shader specialization unavailable");
    }
    if (stripParticles && potatoParticleDrawHook && particleDrawHook && potatoParticleDrawHook->enable().isOk()) {
        (void)particleDrawHook->disable();
        if (potatoBatchDrawHook) (void)potatoBatchDrawHook->enable();
    }
}

void gdopti::gpu::resetParticleBatching(PlayLayer* layer) {
    if (batch.layer != layer) return;
    if (!sceneVisitHook || !sceneVisitHook->isEnabled()) return;
    const bool sameContext = batch.context && batch.context == wglGetCurrentContext();
    const bool programValid = sameContext && glIsProgram(batch.program) && glIsProgram(batch.compactProgram);
    if (programValid && glIsVertexArray(batch.vao) && glIsBuffer(batch.vbo) &&
        glIsBuffer(batch.ebo) && (!batch.mappedVbo || glIsBuffer(batch.mappedVbo))) {

        batch.flush();
        return;
    }

    variants.reset();
    sceneQueries.reset();
    batch.quadCount = batch.emitterCount = 0;
    particleBarrierPending = false;
    batch.releaseBuffers(sameContext);
    resetParticleStateTracking();
    if (!programValid) {
        if (sameContext && glIsProgram(batch.program)) glDeleteProgram(batch.program);
        if (sameContext && glIsProgram(batch.compactProgram)) glDeleteProgram(batch.compactProgram);
        batch.program = batch.compactProgram = 0;
    }
    if (!(programValid ? batch.createBuffers() : batch.init())) stopParticleBatching(layer);
}

void gdopti::gpu::stopParticleBatching(PlayLayer* layer) {
    if (batch.layer != layer) return;
    const bool sameContext = batch.context && batch.context == wglGetCurrentContext();
    if (sameContext) batch.flush();
    batch.quadCount = batch.emitterCount = 0;
    particleBarrierPending = false;
    if (sceneVisitHook && sceneVisitHook->isEnabled()) (void)sceneVisitHook->disable();
    if (potatoParticleDrawHook && potatoParticleDrawHook->isEnabled()) {
        (void)potatoParticleDrawHook->disable();
        (void)particleDrawHook->enable();
    }
    if (potatoBatchDrawHook && potatoBatchDrawHook->isEnabled()) (void)potatoBatchDrawHook->disable();
    variants.reset();
    sceneQueries.reset();
    removeParticleDrawBarriers();
    batch.releaseBuffers(sameContext);
    if (sameContext && batch.program) glDeleteProgram(batch.program);
    if (sameContext && batch.compactProgram) glDeleteProgram(batch.compactProgram);
    batch.context = nullptr;
    batch.layer = nullptr;
    stopParticleWorkers();
    batch.deferNativeUploads = false;
    batch.stageProfile = nullptr;
    batch.stockShader = nullptr;
    batch.program = batch.compactProgram = 0;
    batch.frame = batch.total = {};
}

unsigned gdopti::gpu::spriteStreamVertexArray() {
    if (inScene && batch.layer && batch.context == wglGetCurrentContext()) return trackedParticleVertexArray();
    GLint vao = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    return static_cast<unsigned>(vao);
}

void gdopti::gpu::flushParticles() {
    if (inScene && batch.quadCount) batch.flush();
}

void gdopti::gpu::flushParticlesBeforeAtlasDraw() {
    if (inScene && batch.quadCount) batch.flush(RestoreState::none);
}

void gdopti::gpu::flushParticlesAtBarrier() {
    if (batch.stageProfile) ++batch.stageProfile->particleBarrierFlushes;
    batch.flush();
}

void gdopti::gpu::reportParticleDraws(bool fullRun) {
    if (!batch.layer) return;
    if (fullRun && batch.deferNativeUploads) reportParticleWorkers();
    if (fullRun && variants) variants->report();
    if (fullRun && batch.stageProfile) sceneQueries.report();
    const auto& counts = fullRun ? batch.total : batch.frame;
    log::info("GPU particle {}: {} emitter draws -> {} GPU draws ({} quads, {} native, positionMask={}, "
              "shaderEmitters={}, additiveEmitters={})",
              fullRun ? "run" : "frame", counts.emitters, counts.draws, counts.quads, counts.stock,
              counts.positionTypes, batch.stageProfile ? fmt::to_string(counts.shaderEmitters) : "unprofiled",
              counts.additiveEmitters);
}

class $modify(ParticleBatchSceneVisit, CCNode) {
    static void onModify(auto& self) {
        for (auto& [name, hook] : self.m_hooks) {
            hook->setAutoEnable(false);
            sceneVisitHook = hook.get();
        }
    }

    void visit() {
        if (!inScene && batch.layer &&
            static_cast<CCNode*>(this) == CCDirector::get()->getRunningScene()) {
            if (batch.collectCounts) batch.frame = {};
            gdopti::gpu::beginParticleSceneTracking();
            inScene = true;
            if (batch.stageProfile) sceneQueries.begin(batch.layer->m_gameState.m_levelTime);
            CCNode::visit();
            batch.flush();
            if (batch.stageProfile) sceneQueries.end();
            inScene = false;
            if (!batch.collectCounts) return;
            batch.total.emitters += batch.frame.emitters;
            batch.total.draws += batch.frame.draws;
            batch.total.quads += batch.frame.quads;
            batch.total.stock += batch.frame.stock;
            batch.total.positionTypes |= batch.frame.positionTypes;
            batch.total.shaderEmitters += batch.frame.shaderEmitters;
            batch.total.additiveEmitters += batch.frame.additiveEmitters;
            return;
        }
        if (visitingShaderLayer && visitingShaderLayer->m_sprite == static_cast<CCNode*>(this) &&
            inScene && !gdopti::gpu::isLivePixelDiffStockPass()) {
            if (!variants) {
                if (batch.stageProfile) sceneQueries.mark();
                CCNode::visit();
                if (batch.stageProfile) sceneQueries.mark();
                return;
            }
            const auto previous = variants->misses();
            if (batch.stageProfile) sceneQueries.mark();
            auto* original = getShaderProgram();
            auto* replacement = variants->bind(*visitingShaderLayer, original);
            if (replacement) {
                original->retain();
                setShaderProgram(replacement);
            }
            CCNode::visit();
            if (replacement) {
                setShaderProgram(original);
                original->use();
                original->release();
            }
            if (batch.stageProfile) {
                sceneQueries.mark();
                sceneQueries.visit(batch.layer->m_gameState.m_levelTime, replacement != nullptr,
                                   previous != variants->misses());
            }
            return;
        }
        CCNode::visit();
    }
};

$execute {
    GameEvent(GameEventType::Exiting).listen([] {
        variants.reset();
        sceneQueries.reset();
    }).leak();
}

class $modify(ParticleBatchShaderVisit, ShaderLayer) {
    void visit() {
        gdopti::gpu::flushParticles();
        auto* previous = std::exchange(visitingShaderLayer, this);
        const gdopti::gpu::ShaderStateQueryScope shaderState(
            inScene && batch.layer && !gdopti::gpu::isLivePixelDiffStockPass());
        ShaderLayer::visit();
        gdopti::gpu::flushParticles();
        visitingShaderLayer = previous;
    }
};

class $modify(ParticleBatchNativeUpdate, GJBaseGameLayer) {
    void updateParticles(float dt) {
        const bool previous = std::exchange(inParticleUpdate, batch.deferNativeUploads &&
            static_cast<GJBaseGameLayer*>(batch.layer) == this);
        const bool staged = inParticleUpdate && gdopti::gpu::stageParticles(this, dt);
        GJBaseGameLayer::updateParticles(dt);
        if (staged) gdopti::gpu::endParticleStage();
        inParticleUpdate = previous;
    }
};

class $modify(ParticleBatchQuadDraw, CCParticleSystemQuad) {
    struct Fields {
        bool nativeUploadPending = false;
    };

    static void onModify(auto& self) {
        for (auto& [name, hook] : self.m_hooks) {
            if (name.ends_with("::draw")) particleDrawHook = hook.get();
        }
    }

    void postStep() {

        if (inParticleUpdate && m_pTexture && m_pQuads && m_pBuffersVBO[0] && m_pBuffersVBO[1] &&
            !getBatchNode() && getShaderProgram() == batch.stockShader) {

            m_fields->nativeUploadPending = true;
            return;
        }
        m_fields->nativeUploadPending = false;
        CCParticleSystemQuad::postStep();
    }

    void draw() {
        if (inScene && batch.layer && !gdopti::gpu::isLivePixelDiffStockPass() &&
            m_pTexture && m_uParticleCount && m_uOpacity) {
            for (auto* node = m_pParent; node; node = node->m_pParent) {
                if (node != batch.layer) continue;
                gdopti::gpu::noteDirtyRedrawParticleEmitter(this);

                if (batch.submit(this, CCParticleSystem::m_uParticleIdx)) return;
                break;
            }
        }
        syncNativeQuads();
        CCParticleSystemQuad::draw();
    }

    void syncNativeQuads() {
        if (m_pTexture && m_uParticleCount && m_uOpacity && m_fields->nativeUploadPending &&
            m_pQuads && m_pBuffersVBO[0] && !getBatchNode()) {
            postStepNative();
        }
    }

    void postStepNative() {
        m_fields->nativeUploadPending = false;
        CCParticleSystemQuad::postStep();
    }
};

class $modify(PotatoParticleBatchQuadDraw, CCParticleSystemQuad) {
    static void onModify(auto& self) {
        for (auto& [name, hook] : self.m_hooks) {
            potatoParticleDrawHook = hook.get();
            hook->setAutoEnable(false);
        }
    }

    void draw() {
        if (batch.layer && !gdopti::gpu::isLivePixelDiffStockPass()) {
            bool belowPlayer = false;
            for (auto* node = m_pParent; node; node = node->m_pParent) {
                if (node == batch.layer->m_player1 || node == batch.layer->m_player2) belowPlayer = true;
                if (node != batch.layer) continue;
                if (!belowPlayer && !playerEmitter(this)) return;
                gdopti::gpu::noteDirtyRedrawParticleEmitter(this);
                if (inScene && m_pTexture && m_uParticleCount && m_uOpacity &&
                    batch.submit(this, CCParticleSystem::m_uParticleIdx)) return;
                break;
            }
        }
        static_cast<ParticleBatchQuadDraw*>(static_cast<CCParticleSystemQuad*>(this))->syncNativeQuads();
        CCParticleSystemQuad::draw();
    }
};

class $modify(PotatoParticleBatchDraw, CCParticleBatchNode) {
    static void onModify(auto& self) {
        for (auto& [name, hook] : self.m_hooks) {
            potatoBatchDrawHook = hook.get();
            hook->setAutoEnable(false);
        }
    }

    void draw() {
        if (!batch.layer || gdopti::gpu::isLivePixelDiffStockPass()) return CCParticleBatchNode::draw();
        for (auto* node = m_pParent; node; node = node->m_pParent) {
            if (node == batch.layer->m_player1 || node == batch.layer->m_player2) break;
            if (node != batch.layer) continue;
            auto* atlas = getTextureAtlas();
            if (!m_pChildren || !atlas || !atlas->getTotalQuads()) return;
            bool started = false;
            for (auto* child : CCArrayExt<CCParticleSystemQuad*>(m_pChildren)) {
                if (!playerEmitter(child) || child->getAtlasIndex() >= atlas->getTotalQuads()) continue;
                if (!started) {
                    gdopti::gpu::flushParticles();
                    ccGLEnable(getGLServerState());
                    getShaderProgram()->use();
                    getShaderProgram()->setUniformsForBuiltins();
                    const auto blend = getBlendFunc();
                    ccGLBlendFunc(blend.src, blend.dst);
                    started = true;
                }
                atlas->drawNumberOfQuads(std::min(child->getTotalParticles(), atlas->getTotalQuads() - child->getAtlasIndex()),
                                         child->getAtlasIndex());
            }
            return;
        }
        CCParticleBatchNode::draw();
    }
};

#endif

#ifdef FEATHER_MOBILE_REPLAY
#include "ParticleBatch.hpp"
#include "ReplayMatrix.hpp"
#include "../ios/IosGles.hpp"
#include "../ios/IosHardwareProbe.hpp"
#include "../ios/ParticlePolicy.hpp"
#include "../ios/ReplayBudget.hpp"
#include <Geode/Geode.hpp>
#include <Geode/cocos/effects/CCGrid.h>
#include <Geode/cocos/kazmath/include/kazmath/GL/matrix.h>
#include <Geode/modify/CCNode.hpp>
#include <Geode/modify/CCParticleSystemQuad.hpp>
#include <Geode/modify/CCRenderTexture.hpp>
#include <Geode/modify/CCSprite.hpp>
#include <Geode/modify/CCTextureAtlas.hpp>
#include <Geode/modify/ShaderLayer.hpp>

using namespace geode::prelude;

namespace {
namespace es = gdopti::ios::gles;
#ifdef GEODE_IS_MACOS
#define FEATHER_PARTICLE_VARYINGS "varying vec4 v_fragmentColor;\nvarying vec2 v_texCoord;\n"
#define FEATHER_PARTICLE_FRAGMENT "#version 120\n"
#else
#define FEATHER_PARTICLE_VARYINGS "varying lowp vec4 v_fragmentColor;\nvarying mediump vec2 v_texCoord;\n"
#define FEATHER_PARTICLE_FRAGMENT "#version 100\nprecision mediump float;\n"
#endif
constexpr auto vertexSource = FEATHER_GL_HIGHP R"glsl(attribute vec4 a_position;
attribute vec4 a_color;
attribute vec2 a_texCoord;
attribute float a_emitter;
uniform mat4 transforms[16];
)glsl" FEATHER_PARTICLE_VARYINGS R"glsl(void main() {
    gl_Position = transforms[int(a_emitter + 0.5)] * a_position;
    v_fragmentColor = a_color;
    v_texCoord = a_texCoord;
}
)glsl";

constexpr auto fragmentSource = FEATHER_PARTICLE_FRAGMENT FEATHER_PARTICLE_VARYINGS R"glsl(uniform sampler2D CC_Texture0;
void main() {
    gl_FragColor = v_fragmentColor * texture2D(CC_Texture0, v_texCoord);
}
)glsl";

GLuint compileParticleShader(GLenum type, const char* source) {
    const auto shader = glCreateShader(type);
    if (!shader) return 0;
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok) return shader;
    glDeleteShader(shader);
    return 0;
}

struct ParticleState {
    GLint vao = es::integer(es::vaoBinding);
    GLint vbo = es::integer(GL_ARRAY_BUFFER_BINDING);
    GLint ebo = es::integer(GL_ELEMENT_ARRAY_BUFFER_BINDING);
    GLint program = es::integer(GL_CURRENT_PROGRAM);
    GLint active = es::integer(GL_ACTIVE_TEXTURE), texture;
    GLint src = es::integer(GL_BLEND_SRC_RGB), dst = es::integer(GL_BLEND_DST_RGB);
    GLint srcAlpha = es::integer(GL_BLEND_SRC_ALPHA), dstAlpha = es::integer(GL_BLEND_DST_ALPHA);
    GLboolean blend = glIsEnabled(GL_BLEND);

    ParticleState() {
        glActiveTexture(GL_TEXTURE0);
        texture = es::integer(GL_TEXTURE_BINDING_2D);
    }
    ~ParticleState() {
        es::bindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);

        if (es::integer(GL_ELEMENT_ARRAY_BUFFER_BINDING) != ebo)
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        glUseProgram(program);
        glBindTexture(GL_TEXTURE_2D, texture);
        glActiveTexture(active);
        glBlendFuncSeparate(src, dst, srcAlpha, dstAlpha);
        if (!blend) glDisable(GL_BLEND);
    }
};

using Vertex = ccV3F_C4B_T2F;
using Quad = ccV3F_C4B_T2F_Quad;
static_assert(sizeof(Vertex) == 24 && sizeof(Quad) == 96 && sizeof(kmMat4) == 64);
static_assert(offsetof(Quad, tl) == 0 && offsetof(Quad, bl) == 24 &&
              offsetof(Quad, tr) == 48 && offsetof(Quad, br) == 72);

struct MobileParticles {
#ifdef GEODE_IS_ANDROID
    EGLContext owner = EGL_NO_CONTEXT;
    bool stale() const { return owner && owner != eglGetCurrentContext(); }
#endif
    PlayLayer* layer = nullptr;
    bool scene = false, strip = false, debug = false, ready = false;
    uint32_t warnings = 0;
    CCGLProgram* stock = nullptr;
    GLuint program = 0, vao = 0, vbo = 0, indexVbo = 0, ebo = 0;
    GLint transforms = -1;
    std::array<kmMat4, 16> matrices;
    std::vector<Quad> quads;
    std::vector<GLubyte> indices;
    unsigned limit = 0, emitters = 0;
    ccBlendFunc blend{};
    GLuint texture = 0;
    uint64_t batched = 0, draws = 0, submitted = 0, native = 0, flushes = 0;

    bool initialize() {
        if (!es::hasVao() || !es::hasParticleUniforms()) return false;
#ifdef GEODE_IS_ANDROID
        owner = eglGetCurrentContext();
#endif
        auto* cache = CCShaderCache::sharedShaderCache();
        stock = cache ? cache->programForKey(kCCShader_PositionTextureColor) : nullptr;
        if (!stock) return false;
        limit = gdopti::ios::deviceProfile().physicalMemoryMb <= 2560 ? 4096 : 8192;
        (void)glGetError();
        ParticleState state;
        const auto vs = compileParticleShader(GL_VERTEX_SHADER, vertexSource);
        const auto fs = compileParticleShader(GL_FRAGMENT_SHADER, fragmentSource);
        if (vs && fs) program = glCreateProgram();
        if (program) {
            glAttachShader(program, vs);
            glAttachShader(program, fs);
            glBindAttribLocation(program, 0, "a_position");
            glBindAttribLocation(program, 1, "a_color");
            glBindAttribLocation(program, 2, "a_texCoord");
            glBindAttribLocation(program, 3, "a_emitter");
            glLinkProgram(program);
        }
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        if (!program) return false;
        GLint linked = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked) return false;
        transforms = glGetUniformLocation(program, "transforms[0]");
        const auto sampler = glGetUniformLocation(program, "CC_Texture0");
        if (transforms < 0 || sampler < 0) return false;
        glUseProgram(program);
        glUniform1i(sampler, 0);

        es::genVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glGenBuffers(1, &indexVbo);
        glGenBuffers(1, &ebo);
        if (!vao || !vbo || !indexVbo || !ebo) return false;
        es::bindVertexArray(vao);
        if (glGetError() != GL_NO_ERROR) return false;
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        if (glGetError() != GL_NO_ERROR) return false;
        std::vector<GLushort> elements;
        elements.reserve(6 * limit);
        for (unsigned i = 0; i < limit; ++i)
            for (unsigned corner : {0, 1, 2, 3, 2, 1}) elements.push_back(GLushort(4 * i + corner));
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, elements.size() * sizeof(GLushort), elements.data(), GL_STATIC_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), nullptr);
        glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vertex),
                              reinterpret_cast<void*>(offsetof(Vertex, colors)));
        glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex),
                              reinterpret_cast<void*>(offsetof(Vertex, texCoords)));
        glBindBuffer(GL_ARRAY_BUFFER, indexVbo);
        glVertexAttribPointer(3, 1, GL_UNSIGNED_BYTE, GL_FALSE, 1, nullptr);
        for (GLuint i = 0; i < 4; ++i) glEnableVertexAttribArray(i);
        if (glGetError() != GL_NO_ERROR) return false;
        quads.reserve(limit);
        indices.reserve(limit * 4);
        return true;
    }

    void release() {
        ready = false;
#ifdef GEODE_IS_ANDROID
        if (stale()) { *this = {}; return; }
#endif
        if (vao) es::deleteVertexArrays(1, &vao);
        if (vbo) glDeleteBuffers(1, &vbo);
        if (indexVbo) glDeleteBuffers(1, &indexVbo);
        if (ebo) glDeleteBuffers(1, &ebo);
        if (program) glDeleteProgram(program);
        vao = vbo = indexVbo = ebo = program = emitters = 0;
        decltype(quads){}.swap(quads);
        decltype(indices){}.swap(indices);
    }

    void flush() {
        if (!emitters) return;
#ifdef GEODE_IS_ANDROID
        if (stale()) { release(); return; }
#endif
        ParticleState state;
        ++flushes;
        es::bindVertexArray(vao);
        const auto quadBytes = quads.size() * sizeof(Quad);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, quadBytes, nullptr, GL_STREAM_DRAW);
        glBufferSubData(GL_ARRAY_BUFFER, 0, quadBytes, quads.data());
        glBindBuffer(GL_ARRAY_BUFFER, indexVbo);
        glBufferData(GL_ARRAY_BUFFER, indices.size(), nullptr, GL_STREAM_DRAW);
        glBufferSubData(GL_ARRAY_BUFFER, 0, indices.size(), indices.data());
        glUseProgram(program);
        glUniformMatrix4fv(transforms, emitters, GL_FALSE, matrices.front().mat);
        glBindTexture(GL_TEXTURE_2D, texture);
        glEnable(GL_BLEND);
        glBlendFunc(blend.src, blend.dst);
        glDrawElements(GL_TRIANGLES, GLsizei(quads.size() * 6), GL_UNSIGNED_SHORT, nullptr);
        ++draws;
        emitters = 0;
        quads.clear();
        indices.clear();
    }

    bool eligible(CCParticleSystemQuad* e) const {
#ifdef GEODE_IS_ANDROID
        if (stale()) return false;
#endif
        if (!ready || !e->m_pQuads || !e->m_pTexture || !e->m_pBuffersVBO[0] || !e->m_pBuffersVBO[1] ||
            e->getBatchNode() || e->getShaderProgram() != stock) return false;
        const auto n = e->CCParticleSystem::m_uParticleIdx;
        if (!n || n > limit || n > e->m_uTotalParticles || !e->m_pTexture->getName()) return false;
        for (auto* p = e->m_pParent; p; p = p->m_pParent)
            if (p == layer) return true;
        return false;
    }

    void submit(CCParticleSystemQuad* e) {
        const auto n = e->CCParticleSystem::m_uParticleIdx;
        const auto name = e->m_pTexture->getName();
        const auto material = e->getBlendFunc();
        if (name != texture || material.src != blend.src || material.dst != blend.dst ||
            quads.size() + n > limit || emitters == matrices.size()) flush();
        texture = name;
        blend = material;
        kmMat4 projection, model;
        kmGLGetMatrix(KM_GL_PROJECTION, &projection);
        kmGLGetMatrix(KM_GL_MODELVIEW, &model);
        gdopti::gpu::mulMat4(projection.mat, model.mat, matrices[emitters].mat);
        quads.insert(quads.end(), e->m_pQuads, e->m_pQuads + n);
        indices.insert(indices.end(), n * 4, GLubyte(emitters++));
        ++batched;
        submitted += n;
    }
};
MobileParticles batch;
}

void gdopti::gpu::startParticleBatching(PlayLayer* layer, bool strip, bool debug) {

    if (!layer || ios::availableMemoryMb() <= ios::jetsamFloorMb + 4) return;
    batch.layer = layer;
    batch.strip = strip;
    batch.debug = debug;
    batch.warnings = ios::memoryWarningCount();
    batch.ready = batch.initialize();
    if (!batch.ready) batch.release();
}

void gdopti::gpu::resetParticleBatching(PlayLayer* layer) {
    if (layer == batch.layer) batch.flush();
}

void gdopti::gpu::stopParticleBatching(PlayLayer* layer) {
    if (!batch.layer || (layer && layer != batch.layer)) return;
    batch.flush();
    if (batch.debug)
        log::info(
#ifdef GEODE_IS_ANDROID
                  "Android particles:"
#else
                  "iOS particles:"
#endif
                  " batched={} draws={} quads={} native={} flushes={}",
                  batch.batched, batch.draws, batch.submitted, batch.native, batch.flushes);
    batch.release();
    batch = {};
}

void gdopti::gpu::pollParticleMemory(PlayLayer* layer) {
    if (batch.layer == layer && batch.ready &&
        (batch.warnings != ios::memoryWarningCount() || ios::availableMemoryMb() < 64))
        stopParticleBatching(layer);
}

void gdopti::gpu::flushParticles() { batch.flush(); }

class $modify(ParticleBatchSceneVisit, CCNode) {
    void visit() {
        if (!batch.ready) return CCNode::visit();
        const bool scene = !batch.scene && static_cast<CCNode*>(this) == CCDirector::get()->getRunningScene();
        if (scene) batch.scene = true;
        if (!batch.scene) return CCNode::visit();
        const bool grid = m_pGrid && m_pGrid->isActive();
        const bool children = m_pChildren && m_pChildren->count();

        if (batch.emitters) {
            const bool emitter = typeinfo_cast<CCParticleSystemQuad*>(static_cast<CCNode*>(this)) != nullptr;
            if (gdopti::ios::particleBarrier(emitter, grid, children)) batch.flush();
        }

        const bool flushAfter = scene || grid || children || m_nZOrder < 0;
        CCNode::visit();
        if (flushAfter) batch.flush();
        if (scene) batch.scene = false;
    }
};

class $modify(PotatoParticleBatchQuadDraw, CCParticleSystemQuad) {
    struct Fields { bool pending = false, syncing = false; };

    void postStep() {
        if (batch.eligible(this) && !m_fields->syncing) {
            m_fields->pending = true;
            return;
        }
        m_fields->pending = false;
        CCParticleSystemQuad::postStep();
    }

    void syncNativeQuads() {
        if (m_fields->pending && m_pQuads && m_pBuffersVBO[0] && !getBatchNode()) {

            m_fields->pending = false;
            m_fields->syncing = true;
            CCParticleSystemQuad::postStep();
            m_fields->syncing = false;
        }
    }

    void draw() {
        if (batch.strip && !getBatchNode() && gdopti::ios::stripEmitter(m_pParent,
                static_cast<CCParticleSystemQuad*>(this), batch.layer)) return;
        if (batch.scene && m_uParticleCount && m_uOpacity && batch.eligible(this)) {
            batch.submit(this);
            return;
        }
        batch.flush();
        if (batch.layer) ++batch.native;
        syncNativeQuads();
        CCParticleSystemQuad::draw();
    }
};

class $modify(ParticleSpriteBarrier, CCSprite) {
    void draw() {
        batch.flush();
        CCSprite::draw();
    }
};

class $modify(ParticleAtlasBarrier, CCTextureAtlas) {
    void drawNumberOfQuads(unsigned int count, unsigned int start) {
        batch.flush();
        CCTextureAtlas::drawNumberOfQuads(count, start);
    }
};

class $modify(ParticleShaderBarrier, ShaderLayer) {
    void visit() {
        batch.flush();
        ShaderLayer::visit();
        batch.flush();
    }
};

class $modify(ParticleTextureBarrier, CCRenderTexture) {
    void begin() {
        batch.flush();
        CCRenderTexture::begin();
    }
    void end() {
        batch.flush();
        CCRenderTexture::end();
    }
};
#endif
