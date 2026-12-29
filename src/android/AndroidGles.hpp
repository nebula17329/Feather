#pragma once

#undef glGenVertexArrays
#undef glDeleteVertexArrays
#undef glBindVertexArray
#undef glUnmapBuffer
#undef GL_DEPTH24_STENCIL8
#include <EGL/egl.h>
#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#include <string>

namespace gdopti::gles {
struct Api {
    EGLContext context = EGL_NO_CONTEXT;
    int major = 0, minor = 0;
    std::string version, vendor, renderer, shading, egl, missing;
    bool coreVao = false, wide = false, packedDepth = false, depth24 = false, clientBarrier = false;
    PFNGLGENVERTEXARRAYSPROC genVao = nullptr;
    PFNGLBINDVERTEXARRAYPROC bindVao = nullptr;
    PFNGLDELETEVERTEXARRAYSPROC deleteVao = nullptr;
    PFNGLDISPATCHCOMPUTEPROC dispatch = nullptr;
    PFNGLMEMORYBARRIERPROC barrier = nullptr;
    PFNGLBINDBUFFERBASEPROC bindBase = nullptr;
    PFNGLBINDBUFFERRANGEPROC bindRange = nullptr;
    PFNGLMAPBUFFERRANGEPROC map = nullptr;
    PFNGLUNMAPBUFFERPROC unmap = nullptr;
    PFNGLCOPYBUFFERSUBDATAPROC copy = nullptr;
    PFNGLGETINTEGERI_VPROC getIndexed = nullptr;
    PFNGLGETINTEGER64I_VPROC getIndexed64 = nullptr;
    PFNGLGETINTEGER64VPROC get64 = nullptr;
    PFNGLUNIFORM4UIVPROC uniform4ui = nullptr;
    PFNGLFENCESYNCPROC fence = nullptr;
    PFNGLCLIENTWAITSYNCPROC wait = nullptr;
    PFNGLDELETESYNCPROC deleteSync = nullptr;

    bool vao() const { return genVao && bindVao && deleteVao; }
    bool es31() const { return major > 3 || (major == 3 && minor >= 1); }
    GLbitfield readBarrier() const {

        return GL_BUFFER_UPDATE_BARRIER_BIT |
            (clientBarrier ? GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT_EXT : 0);
    }
};
const Api& api();
std::string computeSummary();
}
