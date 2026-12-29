#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_WINDOWS
#include "ComputeBackend.hpp"
#include "GpuOverdrawPass.hpp"

#include <Geode/Geode.hpp>

#include <array>
#include <cstring>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace geode::prelude;

namespace gdopti::gpu {

const ComputeCapabilities& ComputeBackend::capabilities() {
    static const auto caps = [] {
        ComputeCapabilities result;
        if (!gl::init()) return result;
        const auto& driver = gl::capabilities();
        result.supportsIndirectDraw = gl::MultiDrawElementsIndirect != nullptr;
        result.supportsPersistentMap = gl::BufferStorage && glMapBufferRange && glUnmapBuffer &&
            glCopyBufferSubData && glFenceSync && glClientWaitSync && glDeleteSync;
        result.supportsFp64 = driver.major >= 4;
        result.maxWorkGroupCountX = driver.maxWorkGroupCountX;
        result.maxWorkGroupSizeX = driver.maxWorkGroupSizeX;
        glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &result.maxStorageBlockSize);
        glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &result.maxStorageBindings);
        glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &result.maxComputeStorageBlocks);
        result.supported = result.supportsIndirectDraw && result.supportsFp64;
        return result;
    }();
    return caps;
}

const char* ComputeBackend::vendor() {
    const auto* value = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
    return value ? value : "unknown";
}
const char* ComputeBackend::renderer() {
    const auto* value = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    return value ? value : "unknown";
}
void ComputeBackend::storeCopy(ComputeBuffer buffer, size_t bytes, const void* data, BufferUsage usage) {
    glBindBuffer(GL_COPY_WRITE_BUFFER, buffer.id);
    gl43::allocate(GL_COPY_WRITE_BUFFER, bytes, data, usage);
    glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
}
void ComputeBackend::readCopy(ComputeBuffer buffer, size_t bytes, void* data) {
    glBindBuffer(GL_COPY_READ_BUFFER, buffer.id);
    glGetBufferSubData(GL_COPY_READ_BUFFER, 0, bytes, data);
    glBindBuffer(GL_COPY_READ_BUFFER, 0);
}
void ComputeBackend::copy(ComputeBuffer src, ComputeBuffer dst, size_t bytes, size_t offset) {
    glBindBuffer(GL_COPY_READ_BUFFER, src.id);
    glBindBuffer(GL_COPY_WRITE_BUFFER, dst.id);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, offset, bytes);
    glBindBuffer(GL_COPY_READ_BUFFER, 0);
    glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
}
const void* ComputeBackend::mapPersistent(ComputeBuffer buffer, size_t bytes) {
    glBindBuffer(GL_COPY_WRITE_BUFFER, buffer.id);
    const auto* mapped = glMapBufferRange(GL_COPY_WRITE_BUFFER, 0, bytes, gl43::readFlags);
    glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
    return mapped;
}
void ComputeBackend::unmap(ComputeBuffer buffer) {
    glBindBuffer(GL_COPY_WRITE_BUFFER, buffer.id);
    glUnmapBuffer(GL_COPY_WRITE_BUFFER);
    glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
}
ComputeFence ComputeBackend::fence() { return glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0); }
FenceStatus ComputeBackend::wait(ComputeFence fence, uint64_t timeoutNs) {
    const auto result = glClientWaitSync(static_cast<GLsync>(fence), timeoutNs ? GL_SYNC_FLUSH_COMMANDS_BIT : 0, timeoutNs);
    if (result == GL_TIMEOUT_EXPIRED) return FenceStatus::Pending;
    return result == GL_WAIT_FAILED ? FenceStatus::Failed : FenceStatus::Ready;
}
void ComputeBackend::destroyFence(ComputeFence& fence) {
    if (fence) glDeleteSync(static_cast<GLsync>(fence));
    fence = nullptr;
}

ComputeBuffer ComputeBackend::createQuadIndices(uint32_t quads) {

    std::vector<GLushort> indices(quads * 6);
    constexpr std::array order{0u, 1u, 2u, 3u, 2u, 1u};
    for (uint32_t quad = 0; quad < quads; ++quad) {
        for (size_t i = 0; i < order.size(); ++i) {
            indices[quad * 6 + i] = static_cast<GLushort>(quad * 4 + order[i]);
        }
    }
    const auto buffer = createBuffer();
    bindUpload(buffer);
    upload(indices.size() * sizeof(indices.front()), indices.data(), BufferUsage::Static);
    return buffer;
}

void ComputeBackend::setupDraw(ReplayBuffers& buffers, ComputeBuffer indices) {
    GLint previousVao = 0, previousArrayBuffer = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousVao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &previousArrayBuffer);
    const auto setVertexAttributes = [] {
        auto setAttribute = [](GLuint index, GLint size, GLenum type, GLboolean normalized, size_t offset) {
            glEnableVertexAttribArray(index);
            glVertexAttribPointer(index, size, type, normalized, sizeof(GpuVertex), reinterpret_cast<const void*>(offset));
        };
        setAttribute(kCCVertexAttrib_Position, 3, GL_FLOAT, GL_FALSE, offsetof(GpuVertex, x));
        setAttribute(kCCVertexAttrib_TexCoords, 2, GL_FLOAT, GL_FALSE, offsetof(GpuVertex, u));
        setAttribute(kCCVertexAttrib_Color, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(GpuVertex, rgba));
    };
    glGenVertexArrays(1, &buffers.layout);
    glBindVertexArray(buffers.layout);
    glBindBuffer(GL_ARRAY_BUFFER, buffers.vertices.id);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indices.id);
    setVertexAttributes();
    if (buffers.stitchedIndices) {
        glGenVertexArrays(1, &buffers.stitchedLayout);
        glBindVertexArray(buffers.stitchedLayout);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers.stitchedIndices.id);
        setVertexAttributes();
    }
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(previousArrayBuffer));
    glBindVertexArray(static_cast<GLuint>(previousVao));
}

void ComputeBackend::destroyDraw(ReplayBuffers& buffers) {
    if (buffers.layout) glDeleteVertexArrays(1, &buffers.layout);
    if (buffers.stitchedLayout) glDeleteVertexArrays(1, &buffers.stitchedLayout);
    destroyBuffer(buffers.vertices);
    destroyBuffer(buffers.commands);
    destroyBuffer(buffers.stitchedCommands);
    destroyBuffer(buffers.stitchedIndices);
    buffers = {};
}

namespace {
struct ProgramCache {
    struct Entry {
        GLuint program = 0;

        GLuint shader = 0;
        const char* label = "";
    };
    HGLRC context = nullptr;
    bool parallel = false;
    GLuint blocker = 0;
    bool blockerPending = false;
    std::unordered_map<std::string, Entry> programs;
    std::unordered_map<GLuint, std::string> pending;
};

ProgramCache& programCache() {
    static ProgramCache cache;
    const auto current = wglGetCurrentContext();
    if (cache.context != current) {
        cache.programs.clear();
        cache.pending.clear();
        cache.context = current;

        using MaxThreadsFn = void(APIENTRY*)(GLuint count);
        cache.blocker = 0;
        cache.blockerPending = false;
        bool parallel = false;
        GLint extensions = 0;
        if (glGetStringi) glGetIntegerv(GL_NUM_EXTENSIONS, &extensions);
        for (GLint i = 0; i < extensions && !parallel; ++i) {
            const auto* name = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, i));
            parallel = name && (std::strcmp(name, "GL_KHR_parallel_shader_compile") == 0 ||
                                std::strcmp(name, "GL_ARB_parallel_shader_compile") == 0);
        }
        cache.parallel = parallel;
        auto maxThreads = parallel ? reinterpret_cast<MaxThreadsFn>(wglGetProcAddress("glMaxShaderCompilerThreadsKHR")) : nullptr;
        if (parallel && !maxThreads) maxThreads = reinterpret_cast<MaxThreadsFn>(wglGetProcAddress("glMaxShaderCompilerThreadsARB"));
        if (maxThreads) maxThreads(0xFFFFFFFFu);
    }
    return cache;
}

}

uint32_t ComputeBackend::submitProgram(std::string source, const char* label) {
    auto& cache = programCache();
    if (const auto entry = cache.programs.find(source); entry != cache.programs.end()) {
        if (glIsProgram(entry->second.program)) return entry->second.program;
        cache.pending.erase(entry->second.program);
        cache.programs.erase(entry);
    }
    const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    if (!shader) return 0;
    const GLchar* text = source.c_str();
    glShaderSource(shader, 1, &text, nullptr);
    glCompileShader(shader);
    const auto program = glCreateProgram();
    if (!program) {
        glDeleteShader(shader);
        return 0;
    }
    glAttachShader(program, shader);
    glLinkProgram(program);
    cache.pending.emplace(program, source);
    cache.programs.emplace(std::move(source), ProgramCache::Entry{program, shader, label});
    return program;
}

uint32_t ComputeBackend::finishProgram(GLuint program) {
    if (!program) return 0;
    auto& cache = programCache();
    const auto pending = cache.pending.find(program);
    if (pending == cache.pending.end()) return program;
    const auto entry = cache.programs.find(pending->second);
    cache.pending.erase(pending);
    if (entry == cache.programs.end()) return 0;
    const auto shader = std::exchange(entry->second.shader, 0u);
    const auto* label = entry->second.label;
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        GLint compiled = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
        std::array<GLchar, 1024> error{};
        if (!compiled) {
            glGetShaderInfoLog(shader, static_cast<GLsizei>(error.size() - 1), nullptr, error.data());
            log::error("GPU {} shader compile error: {}", label, error.data());
        } else {
            glGetProgramInfoLog(program, static_cast<GLsizei>(error.size()), nullptr, error.data());
            log::error("GPU {} link failed: {}", label, error.data());
        }
    }
    glDetachShader(program, shader);
    glDeleteShader(shader);
    if (linked) return program;
    glDeleteProgram(program);
    cache.programs.erase(entry);
    return 0;
}

void ComputeBackend::submitBlocker() {
    auto& cache = programCache();
    if (cache.blocker && glIsProgram(cache.blocker)) return;
    cache.blocker = GpuOverdrawPass::submitBlockerProgram();
    cache.blockerPending = cache.blocker != 0;
}

bool ComputeBackend::supportsParallelCompile() {
    return programCache().parallel;
}

bool ComputeBackend::programsReady(std::initializer_list<uint32_t> programs, bool blocker) {
    const auto& cache = programCache();
    if (!cache.parallel) return true;
    const auto ready = [](GLuint program) {
        constexpr GLenum completionStatus = 0x91B1;
        GLint complete = GL_TRUE;
        glGetProgramiv(program, completionStatus, &complete);
        return complete != GL_FALSE;
    };
    for (auto program : programs) {
        if (program && cache.pending.contains(program) && !ready(program)) return false;
    }
    return !blocker || !cache.blockerPending || ready(cache.blocker);
}

uint32_t ComputeBackend::finishBlocker() {
    auto& cache = programCache();
    if (std::exchange(cache.blockerPending, false) && !GpuOverdrawPass::checkBlockerProgram(cache.blocker)) {
        glDeleteProgram(cache.blocker);
        cache.blocker = 0;
    }
    return cache.blocker;
}

}

#endif
