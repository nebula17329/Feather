#pragma once

#include "AppleMetal.hpp"
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>

namespace gdopti::gpu {

struct ComputeCapabilities {
    bool supported = false;
    int64_t maxStorageBlockSize = 0;
    int maxStorageBindings = 0;
    int maxComputeStorageBlocks = 0;
    int maxWorkGroupCountX = 0;
    int maxWorkGroupSizeX = 0;
    bool supportsIndirectDraw = false;
    bool supportsPersistentMap = false;
    bool supportsFp64 = false;
};

struct ComputeBuffer {
    uint32_t id = 0;
    explicit operator bool() const { return id != 0; }
};
enum class BufferUsage { Static, Dynamic, Stream, DeviceCopy, PersistentRead, PersistentClientRead };
using ComputeFence = void*;
enum class FenceStatus { Ready, Pending, Failed };

enum class BarrierKind : uint32_t {
    None = 0, Storage = 1, Command = 2, VertexFetch = 4, IndexFetch = 8, Transfer = 16, All = ~0u
};
constexpr BarrierKind operator|(BarrierKind a, BarrierKind b) {
    return static_cast<BarrierKind>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
constexpr BarrierKind& operator|=(BarrierKind& a, BarrierKind b) { return a = a | b; }

struct alignas(8) GpuVertex {
    float x, y, z;
    uint32_t rgba;
    float u, v;
};
static_assert(sizeof(GpuVertex) == 24);

struct DrawElementsIndirectCommand {
    uint32_t count;
    uint32_t instanceCount;
    uint32_t firstIndex;
    int32_t baseVertex;
    uint32_t baseInstance;
};
static_assert(sizeof(DrawElementsIndirectCommand) == 20);

struct ReplayBuffers {
    ComputeBuffer vertices, commands, stitchedCommands, stitchedIndices;
    uint32_t layout = 0, stitchedLayout = 0;
};

struct ReplayDraw {
    uint32_t firstCommand, commandCount;
    bool stitched;

    uint32_t baseVertex, indexCount;
};

class GpuElapsedQueries;

struct ComputeBackend final {
    static const ComputeCapabilities& capabilities();
    static const char* vendor();
    static const char* renderer();
    static bool supportsBindingRestore();
    static bool supportsDirectDraw();
    static bool supportsReadback();

    static ComputeBuffer createBuffer();
    static void destroyBuffer(ComputeBuffer& buffer);

    static ComputeBuffer uploadBinding();
    static void bindUpload(ComputeBuffer buffer);
    static void upload(size_t bytes, const void* data, BufferUsage usage);
    static void resize(size_t bytes, BufferUsage usage);
    static void uploadSubData(size_t offset, size_t bytes, const void* data);
    static size_t allocatedSize();
    static void read(size_t bytes, void* data);

    static void storeCopy(ComputeBuffer buffer, size_t bytes, const void* data,
                          BufferUsage usage = BufferUsage::DeviceCopy);
    static void readCopy(ComputeBuffer buffer, size_t bytes, void* data);
    static void copy(ComputeBuffer src, ComputeBuffer dst, size_t bytes, size_t offset = 0);

    static const void* mapPersistent(ComputeBuffer buffer, size_t bytes);
    static void unmap(ComputeBuffer buffer);
    static ComputeFence fence();
    static FenceStatus wait(ComputeFence fence, uint64_t timeoutNs = 0);
    static void destroyFence(ComputeFence& fence);

    static void bindStorageBuffer(uint32_t slot, ComputeBuffer buffer);
    static ComputeBuffer boundStorageBuffer(uint32_t slot);
    static void dispatchCompute(uint32_t x, uint32_t y, uint32_t z);
    static void barrier(BarrierKind consumers);

    static uint32_t submitProgram(std::string source, const char* label);
    static uint32_t finishProgram(uint32_t program);
    static void submitBlocker();
    static uint32_t finishBlocker();
    static bool programsReady(std::initializer_list<uint32_t> programs, bool blocker);
#ifdef GEODE_IS_WINDOWS
    static bool supportsParallelCompile();
#endif
    static uint32_t currentProgram();
    static void useProgram(uint32_t program, bool cache = true);
    static int location(uint32_t program, const char* name);
    static void setProgramUInt4(uint32_t program, int location, const uint32_t* values);
    static void setUInt(int location, uint32_t x);
    static void setUInt2(int location, uint32_t x, uint32_t y);
    static void setInt(int location, int x);
    static void setInt4(int location, int x, int y, int z, int w);
    static void setInt4(int location, const int* values);
    static void setFloat(int location, float x);
    static void setFloat2(int location, float x, float y);
    static void setFloat3(int location, float x, float y, float z);
    static void setFloat4(int location, float x, float y, float z, float w);

    static ComputeBuffer createQuadIndices(uint32_t quads);
    static void setupDraw(ReplayBuffers& buffers, ComputeBuffer indices);
    static void destroyDraw(ReplayBuffers& buffers);
    static void draw(const ReplayBuffers& buffers, ReplayDraw range, GpuElapsedQueries* queries, unsigned frame);
    static void restoreDraw(uint32_t layout);
};

}

#ifdef GEODE_IS_WINDOWS
#include "GL43ComputeBackend.hpp"
#elif defined(FEATHER_MOBILE_REPLAY)
#include "../ios/MetalComputeBackend.hpp"
#endif
