#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_WINDOWS
#include "GLFunctions.hpp"

#include <Geode/Geode.hpp>

#include <cstring>

using namespace geode::prelude;

namespace gdopti::gl {

DispatchComputeFn DispatchCompute = nullptr;
MemoryBarrierFn MemoryBarrier = nullptr;
BindBufferBaseFn BindBufferBaseProc = nullptr;
std::array<GLuint, kTrackedStorageBindings> storageBindings{};
DrawElementsBaseVertexFn DrawElementsBaseVertex = nullptr;
MultiDrawElementsIndirectFn MultiDrawElementsIndirect = nullptr;
BufferStorageFn BufferStorage = nullptr;
GetIntegeri_vFn GetIntegeri_v = nullptr;
BindVertexBufferFn BindVertexBuffer = nullptr;
VertexAttribFormatFn VertexAttribFormat = nullptr;
VertexAttribIFormatFn VertexAttribIFormat = nullptr;
VertexAttribBindingFn VertexAttribBinding = nullptr;
NamedBufferDataFn NamedBufferData = nullptr;
NamedBufferSubDataFn NamedBufferSubData = nullptr;

namespace {
bool initialized = false;
Capabilities caps;

template <typename Fn>
Fn loadProc(const char* name) {
    return reinterpret_cast<Fn>(wglGetProcAddress(name));
}

bool smokeTestComputeShader() {
    const GLchar* source =
        "#version 430 core\n"
        "layout(local_size_x = 1) in;\n"
        "void main() {}\n";

    const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    if (!shader) return false;
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);

    GLint status = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
    if (!status) {
        glDeleteShader(shader);
        return false;
    }

    const GLuint program = glCreateProgram();
    glAttachShader(program, shader);
    glLinkProgram(program);
    glGetProgramiv(program, GL_LINK_STATUS, &status);
    glDetachShader(program, shader);
    glDeleteShader(shader);
    glDeleteProgram(program);
    return status != 0;
}
}

bool init() {
    if (initialized) return caps.computeSupported;
    initialized = true;

    glGetIntegerv(GL_MAJOR_VERSION, &caps.major);
    glGetIntegerv(GL_MINOR_VERSION, &caps.minor);

    DispatchCompute = loadProc<DispatchComputeFn>("glDispatchCompute");
    MemoryBarrier = loadProc<MemoryBarrierFn>("glMemoryBarrier");
    BindBufferBaseProc = loadProc<BindBufferBaseFn>("glBindBufferBase");
    DrawElementsBaseVertex = loadProc<DrawElementsBaseVertexFn>("glDrawElementsBaseVertex");
    MultiDrawElementsIndirect = loadProc<MultiDrawElementsIndirectFn>("glMultiDrawElementsIndirect");
    bool bufferStorageSupported = caps.major > 4 || (caps.major == 4 && caps.minor >= 4);
    if (!bufferStorageSupported && glGetStringi) {
        GLint extensions = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &extensions);
        for (GLint i = 0; i < extensions && !bufferStorageSupported; ++i) {
            const auto* name = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, i));
            bufferStorageSupported = name && std::strcmp(name, "GL_ARB_buffer_storage") == 0;
        }
    }
    if (bufferStorageSupported) BufferStorage = loadProc<BufferStorageFn>("glBufferStorage");
    GetIntegeri_v = loadProc<GetIntegeri_vFn>("glGetIntegeri_v");
    BindVertexBuffer = loadProc<BindVertexBufferFn>("glBindVertexBuffer");
    VertexAttribFormat = loadProc<VertexAttribFormatFn>("glVertexAttribFormat");
    VertexAttribIFormat = loadProc<VertexAttribIFormatFn>("glVertexAttribIFormat");
    VertexAttribBinding = loadProc<VertexAttribBindingFn>("glVertexAttribBinding");
    if (caps.major > 4 || (caps.major == 4 && caps.minor >= 5)) {
        NamedBufferData = loadProc<NamedBufferDataFn>("glNamedBufferData");
        NamedBufferSubData = loadProc<NamedBufferSubDataFn>("glNamedBufferSubData");
    }

    if (!DispatchCompute || !MemoryBarrier || !BindBufferBaseProc || !MultiDrawElementsIndirect) {
        log::warn("GL {}.{} missing required compute/indirect entry points", caps.major, caps.minor);
        caps.computeSupported = false;
        return false;
    }

    if (GetIntegeri_v) {
        GetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0, &caps.maxWorkGroupCountX);
        GetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_SIZE, 0, &caps.maxWorkGroupSizeX);
    }

    caps.computeSupported = smokeTestComputeShader();
    if (!caps.computeSupported) {
        log::warn("GL {}.{} compute shader smoke test failed", caps.major, caps.minor);
    }
    return caps.computeSupported;
}

const Capabilities& capabilities() {
    return caps;
}

}

#endif
