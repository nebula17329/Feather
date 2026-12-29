#include "AndroidGles.hpp"

#include <cstdio>
#include <string_view>

namespace gdopti::gles {
namespace {
std::string glString(GLenum key) {
    auto* value = glGetString(key);
    return value ? reinterpret_cast<const char*>(value) : "";
}

Api load(EGLContext current) {
    Api a;
    a.context = current;
    if (current == EGL_NO_CONTEXT) return a;
    if (auto* version = eglQueryString(eglGetCurrentDisplay(), EGL_VERSION)) a.egl = version;
    a.vendor = glString(GL_VENDOR);
    a.renderer = glString(GL_RENDERER);
    a.version = glString(GL_VERSION);
    a.shading = glString(GL_SHADING_LANGUAGE_VERSION);
    if (std::sscanf(a.version.c_str(), "OpenGL ES %d.%d", &a.major, &a.minor) != 2)
        a.major = a.minor = 0;
    const auto extensions = " " + glString(GL_EXTENSIONS) + " ";
    const auto has = [&](const char* ext) { return extensions.contains(std::string(" ") + ext + " "); };
    a.wide = a.major >= 3 || has("GL_OES_element_index_uint");
    a.packedDepth = a.major >= 3 || has("GL_OES_packed_depth_stencil");
    a.depth24 = a.major >= 3 || has("GL_OES_depth24");
    a.clientBarrier = has("GL_EXT_buffer_storage");
    const auto resolve = []<class T>(T& proc, const char* name) {
        proc = reinterpret_cast<T>(eglGetProcAddress(name));
    };
    if (a.major >= 3) {
        resolve(a.genVao, "glGenVertexArrays");
        resolve(a.bindVao, "glBindVertexArray");
        resolve(a.deleteVao, "glDeleteVertexArrays");
        a.coreVao = a.vao();
    }
    if (!a.coreVao && has("GL_OES_vertex_array_object")) {
        resolve(a.genVao, "glGenVertexArraysOES");
        resolve(a.bindVao, "glBindVertexArrayOES");
        resolve(a.deleteVao, "glDeleteVertexArraysOES");
    }
    if (!a.es31()) return a;
    const auto require = [&](auto& proc, const char* name) {
        resolve(proc, name);
        if (!proc && a.missing.empty()) a.missing = name;
    };
    require(a.dispatch, "glDispatchCompute");
    require(a.barrier, "glMemoryBarrier");
    require(a.bindBase, "glBindBufferBase");
    require(a.bindRange, "glBindBufferRange");
    require(a.map, "glMapBufferRange");
    require(a.unmap, "glUnmapBuffer");
    require(a.copy, "glCopyBufferSubData");
    require(a.getIndexed, "glGetIntegeri_v");
    require(a.getIndexed64, "glGetInteger64i_v");
    require(a.get64, "glGetInteger64v");
    require(a.uniform4ui, "glUniform4uiv");
    require(a.fence, "glFenceSync");
    require(a.wait, "glClientWaitSync");
    require(a.deleteSync, "glDeleteSync");
    return a;
}
}

const Api& api() {
    static Api table;
    auto current = eglGetCurrentContext();
    if (table.context != current) table = load(current);
    return table;
}
}
