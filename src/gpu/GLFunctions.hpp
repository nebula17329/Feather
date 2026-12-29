#pragma once

#include <Geode/cocos/platform/CCGL.h>

#include <array>

#ifndef GL_MAJOR_VERSION
#define GL_MAJOR_VERSION 0x821B
#endif
#ifndef GL_MINOR_VERSION
#define GL_MINOR_VERSION 0x821C
#endif
#ifndef GL_COMPUTE_SHADER
#define GL_COMPUTE_SHADER 0x91B9
#endif
#ifndef GL_SHADER_STORAGE_BUFFER
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#endif
#ifndef GL_MAX_SHADER_STORAGE_BLOCK_SIZE
#define GL_MAX_SHADER_STORAGE_BLOCK_SIZE 0x90DE
#endif
#ifndef GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS
#define GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS 0x90DD
#endif
#ifndef GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS
#define GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS 0x90DB
#endif
#ifndef GL_SHADER_STORAGE_BUFFER_BINDING
#define GL_SHADER_STORAGE_BUFFER_BINDING 0x90D3
#define GL_SHADER_STORAGE_BUFFER_START 0x90D4
#define GL_SHADER_STORAGE_BUFFER_SIZE 0x90D5
#endif
#ifndef GL_DRAW_INDIRECT_BUFFER
#define GL_DRAW_INDIRECT_BUFFER 0x8F3F
#endif
#ifndef GL_SHADER_STORAGE_BARRIER_BIT
#define GL_SHADER_STORAGE_BARRIER_BIT 0x00002000
#endif
#ifndef GL_COMMAND_BARRIER_BIT
#define GL_COMMAND_BARRIER_BIT 0x00000040
#endif
#ifndef GL_MAX_COMPUTE_WORK_GROUP_COUNT
#define GL_MAX_COMPUTE_WORK_GROUP_COUNT 0x91BE
#endif
#ifndef GL_MAX_COMPUTE_WORK_GROUP_SIZE
#define GL_MAX_COMPUTE_WORK_GROUP_SIZE 0x91BF
#endif
#ifndef GL_CLIENT_STORAGE_BIT
#define GL_CLIENT_STORAGE_BIT 0x0200
#endif
#ifndef GL_MAP_PERSISTENT_BIT
#define GL_MAP_PERSISTENT_BIT 0x0040
#define GL_MAP_COHERENT_BIT 0x0080
#endif

namespace gdopti::gl {

struct Capabilities {
    int major = 0;
    int minor = 0;
    bool computeSupported = false;
    int maxWorkGroupCountX = 0;
    int maxWorkGroupSizeX = 0;
};

using DispatchComputeFn = void(APIENTRY*)(GLuint num_groups_x, GLuint num_groups_y, GLuint num_groups_z);
using MemoryBarrierFn = void(APIENTRY*)(GLbitfield barriers);
using BindBufferBaseFn = void(APIENTRY*)(GLenum target, GLuint index, GLuint buffer);
using DrawElementsBaseVertexFn = void(APIENTRY*)(GLenum mode, GLsizei count, GLenum type,
                                                const void* indices, GLint baseVertex);
using MultiDrawElementsIndirectFn = void(APIENTRY*)(GLenum mode, GLenum type, const void* indirect,
                                                     GLsizei drawcount, GLsizei stride);
using BufferStorageFn = void(APIENTRY*)(GLenum target, GLsizeiptr size, const void* data, GLbitfield flags);
using GetIntegeri_vFn = void(APIENTRY*)(GLenum target, GLuint index, GLint* data);
using BindVertexBufferFn = void(APIENTRY*)(GLuint binding, GLuint buffer, GLintptr offset, GLsizei stride);
using VertexAttribFormatFn = void(APIENTRY*)(GLuint attrib, GLint size, GLenum type, GLboolean normalized, GLuint offset);
using VertexAttribIFormatFn = void(APIENTRY*)(GLuint attrib, GLint size, GLenum type, GLuint offset);
using VertexAttribBindingFn = void(APIENTRY*)(GLuint attrib, GLuint binding);
using NamedBufferDataFn = void(APIENTRY*)(GLuint buffer, GLsizeiptr size, const void* data, GLenum usage);
using NamedBufferSubDataFn = void(APIENTRY*)(GLuint buffer, GLintptr offset, GLsizeiptr size, const void* data);

extern DispatchComputeFn DispatchCompute;
extern MemoryBarrierFn MemoryBarrier;
extern BindBufferBaseFn BindBufferBaseProc;
extern DrawElementsBaseVertexFn DrawElementsBaseVertex;
extern MultiDrawElementsIndirectFn MultiDrawElementsIndirect;
extern BufferStorageFn BufferStorage;
extern GetIntegeri_vFn GetIntegeri_v;
extern BindVertexBufferFn BindVertexBuffer;
extern VertexAttribFormatFn VertexAttribFormat;
extern VertexAttribIFormatFn VertexAttribIFormat;
extern VertexAttribBindingFn VertexAttribBinding;
extern NamedBufferDataFn NamedBufferData;
extern NamedBufferSubDataFn NamedBufferSubData;

bool init();
const Capabilities& capabilities();

inline constexpr GLuint kTrackedStorageBindings = 16;
extern std::array<GLuint, kTrackedStorageBindings> storageBindings;

inline void BindBufferBase(GLenum target, GLuint index, GLuint buffer) {
    if (target == GL_SHADER_STORAGE_BUFFER && index < kTrackedStorageBindings) storageBindings[index] = buffer;
    BindBufferBaseProc(target, index, buffer);
}

inline GLuint boundStorageBuffer(GLuint index) {
    return index < kTrackedStorageBindings ? storageBindings[index] : 0;
}

}
