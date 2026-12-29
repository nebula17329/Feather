#pragma once

#include "ComputeBackend.hpp"
#include "GLFunctions.hpp"
#include "GpuElapsedQueries.hpp"
#include <Geode/cocos/shaders/ccGLStateCache.h>

namespace gdopti::gpu {

inline bool ComputeBackend::supportsDirectDraw() { return gl::DrawElementsBaseVertex != nullptr; }
inline bool ComputeBackend::supportsReadback() { return glGetBufferSubData != nullptr; }
inline bool ComputeBackend::supportsBindingRestore() {
    return gl::GetIntegeri_v && glGetInteger64i_v && glBindBufferRange;
}
inline ComputeBuffer ComputeBackend::createBuffer() {
    ComputeBuffer buffer;
    glGenBuffers(1, &buffer.id);
    return buffer;
}
inline void ComputeBackend::destroyBuffer(ComputeBuffer& buffer) {
    if (buffer) glDeleteBuffers(1, &buffer.id);
    buffer = {};
}
inline ComputeBuffer ComputeBackend::uploadBinding() {
    GLint previous = 0;
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
    return {static_cast<uint32_t>(previous)};
}
inline void ComputeBackend::bindUpload(ComputeBuffer buffer) {
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer.id);
}
namespace gl43 {
inline constexpr GLbitfield readFlags = GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
inline void allocate(GLenum target, size_t bytes, const void* data, BufferUsage usage) {
    if (usage == BufferUsage::PersistentRead || usage == BufferUsage::PersistentClientRead) {
        gl::BufferStorage(target, bytes, data, readFlags |
                          (usage == BufferUsage::PersistentClientRead ? GL_CLIENT_STORAGE_BIT : 0));
        return;
    }
    const GLenum hint = usage == BufferUsage::Static ? GL_STATIC_DRAW :
        usage == BufferUsage::Dynamic ? GL_DYNAMIC_DRAW :
        usage == BufferUsage::Stream ? GL_STREAM_DRAW : GL_DYNAMIC_COPY;
    glBufferData(target, bytes, data, hint);
}
}
inline void ComputeBackend::upload(size_t bytes, const void* data, BufferUsage usage) {
    gl43::allocate(GL_SHADER_STORAGE_BUFFER, bytes, data, usage);
}
inline void ComputeBackend::resize(size_t bytes, BufferUsage usage) { upload(bytes, nullptr, usage); }
inline void ComputeBackend::uploadSubData(size_t offset, size_t bytes, const void* data) {
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, offset, bytes, data);
}
inline size_t ComputeBackend::allocatedSize() {
    GLint bytes = 0;
    glGetBufferParameteriv(GL_SHADER_STORAGE_BUFFER, GL_BUFFER_SIZE, &bytes);
    return static_cast<size_t>(bytes);
}
inline void ComputeBackend::read(size_t bytes, void* data) {
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, bytes, data);
}

static_assert(gl::kTrackedStorageBindings == 16);
inline void ComputeBackend::bindStorageBuffer(uint32_t slot, ComputeBuffer buffer) {
    gl::BindBufferBase(GL_SHADER_STORAGE_BUFFER, slot, buffer.id);
}
inline ComputeBuffer ComputeBackend::boundStorageBuffer(uint32_t slot) {
    return {gl::boundStorageBuffer(slot)};
}
inline void ComputeBackend::dispatchCompute(uint32_t x, uint32_t y, uint32_t z) {
    gl::DispatchCompute(x, y, z);
}
inline void ComputeBackend::barrier(BarrierKind consumers) {
    const auto has = [consumers](BarrierKind flag) {
        return (static_cast<uint32_t>(consumers) & static_cast<uint32_t>(flag)) != 0;
    };
    gl::MemoryBarrier(consumers == BarrierKind::All ? GL_ALL_BARRIER_BITS :
        (has(BarrierKind::Storage) ? GL_SHADER_STORAGE_BARRIER_BIT : 0) |
        (has(BarrierKind::Command) ? GL_COMMAND_BARRIER_BIT : 0) |
        (has(BarrierKind::VertexFetch) ? GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT : 0) |
        (has(BarrierKind::IndexFetch) ? GL_ELEMENT_ARRAY_BARRIER_BIT : 0) |
        (has(BarrierKind::Transfer) ? GL_BUFFER_UPDATE_BARRIER_BIT : 0));
}

inline uint32_t ComputeBackend::currentProgram() {
    GLint program = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    return static_cast<uint32_t>(program);
}
inline void ComputeBackend::useProgram(uint32_t program, bool cache) {
    if (cache) cocos2d::ccGLUseProgram(program);
    else glUseProgram(program);
}
inline int ComputeBackend::location(uint32_t program, const char* name) {
    return glGetUniformLocation(program, name);
}
inline void ComputeBackend::setProgramUInt4(uint32_t program, int loc, const uint32_t* values) {
    if (glProgramUniform4uiv) glProgramUniform4uiv(program, loc, 1, values);
    else {
        useProgram(program);
        glUniform4uiv(loc, 1, values);
    }
}
inline void ComputeBackend::setUInt(int loc, uint32_t x) { glUniform1ui(loc, x); }
inline void ComputeBackend::setUInt2(int loc, uint32_t x, uint32_t y) { glUniform2ui(loc, x, y); }
inline void ComputeBackend::setInt(int loc, int x) { glUniform1i(loc, x); }
inline void ComputeBackend::setInt4(int loc, int x, int y, int z, int w) { glUniform4i(loc, x, y, z, w); }
inline void ComputeBackend::setInt4(int loc, const int* values) { glUniform4iv(loc, 1, values); }
inline void ComputeBackend::setFloat(int loc, float x) { glUniform1f(loc, x); }
inline void ComputeBackend::setFloat2(int loc, float x, float y) { glUniform2f(loc, x, y); }
inline void ComputeBackend::setFloat3(int loc, float x, float y, float z) { glUniform3f(loc, x, y, z); }
inline void ComputeBackend::setFloat4(int loc, float x, float y, float z, float w) { glUniform4f(loc, x, y, z, w); }

__forceinline void ComputeBackend::draw(const ReplayBuffers& buffers, ReplayDraw range, GpuElapsedQueries* queries,
                                 unsigned frame) {
    glBindVertexArray(range.stitched ? buffers.stitchedLayout : buffers.layout);
    if (range.indexCount) {
        GpuElapsedScope elapsed(queries, frame, GpuElapsedQueries::Stage::draw);
        gl::DrawElementsBaseVertex(GL_TRIANGLES, range.indexCount, GL_UNSIGNED_SHORT, nullptr, range.baseVertex);
        return;
    }
    const auto offset = reinterpret_cast<const void*>(static_cast<uintptr_t>(range.firstCommand) *
                                                      sizeof(DrawElementsIndirectCommand));
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, (range.stitched ? buffers.stitchedCommands : buffers.commands).id);
    {
        GpuElapsedScope elapsed(queries, frame, GpuElapsedQueries::Stage::draw);
        const auto type = range.stitched ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
        if (range.commandCount == 1 && glDrawElementsIndirect) glDrawElementsIndirect(GL_TRIANGLES, type, offset);
        else gl::MultiDrawElementsIndirect(GL_TRIANGLES, type, offset, static_cast<GLsizei>(range.commandCount), 0);
    }
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
}
inline void ComputeBackend::restoreDraw(uint32_t layout) { glBindVertexArray(layout); }

}
