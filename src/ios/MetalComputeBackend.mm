#include "../gpu/ComputeBackend.hpp"
#include "IosGles.hpp"
#include "IosMetalTrace.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gdopti::gpu {
namespace {
namespace es = gdopti::ios::gles;
using Command = id<MTLCommandBuffer>;

struct Store {
    id<MTLBuffer> buffer = nil;
    size_t bytes = 0;
    uint64_t lastUse = 0;
    bool live = false;
};

struct Program {
    id<MTLComputePipelineState> pipeline = nil;
    bool stitch = false;
    unsigned width = 0;

    std::array<std::array<uint32_t, 4>, 8> constants{};
    static_assert(sizeof(constants) == 128);
};

struct Stream {
    GLuint vao = 0, vbo = 0, ebo = 0;
    unsigned capacity = 0;
    bool wide = false;
    std::vector<unsigned char> gathered;
};

struct Ticket { Command command; };

struct Context {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLLibrary> library = nil;
    Command pending = nil;
    std::vector<Ticket> submitted;
    uint64_t serial = 1, completed = 0;
    ComputeCapabilities caps;
    std::string name;
    std::vector<Store> stores{1};
    std::vector<uint32_t> freeSlots;
    std::array<ComputeBuffer, 16> slots{};
    ComputeBuffer upload;
    std::vector<Program> programs{1};
    std::unordered_map<std::string, uint32_t> cache;
    uint32_t active = 0;
    std::unordered_map<GLuint, Stream> streams;
    bool failed = false, debug = false;

    void fail(const char* stage, const char* detail) {
        if (debug) metal::reportFailure(stage, detail);
        failed = true;
    }
    void commandError(Command command) {
        @autoreleasepool {
            fail(command.label.UTF8String ?: "command buffer", command.error.localizedDescription.UTF8String);
        }
    }

    Context() {
        @autoreleasepool {
            device = MTLCreateSystemDefaultDevice();
            caps.supported = device != nil;
            if (!device) return;
            queue = [device newCommandQueue];
            name = device.name.UTF8String;
            caps.supportsIndirectDraw = false;
            caps.supportsPersistentMap = true;
            caps.supportsFp64 = false;
            caps.maxStorageBlockSize = std::min<NSUInteger>(device.maxBufferLength, 256u << 20);
            caps.maxStorageBindings = caps.maxComputeStorageBlocks = 16;
            caps.maxWorkGroupCountX = 65535;
            caps.maxWorkGroupSizeX = int(device.maxThreadsPerThreadgroup.width);
        }
    }
    Store* find(ComputeBuffer b) {
        return b.id < stores.size() && stores[b.id].live ? &stores[b.id] : nullptr;
    }
    Command begin() {
        if (!pending) pending = [queue commandBuffer];
        if (!pending) failed = true;
        return pending;
    }
    Command submit() {

        size_t retired = 0;
        for (auto& t : submitted) {
            const auto status = t.command.status;
            if (status != MTLCommandBufferStatusCompleted && status != MTLCommandBufferStatusError) break;
            if (status == MTLCommandBufferStatusError) commandError(t.command);
            ++retired;
        }
        if (retired) {
            completed += retired;
            submitted.erase(submitted.begin(), submitted.begin() + retired);
        }
        if (pending) {
            [pending commit];
            submitted.push_back({pending});
            pending = nil;
            ++serial;
        }
        return submitted.empty() ? nil : submitted.back().command;
    }
    bool drain() {
        @autoreleasepool {

            if (Command tail = submit()) {
                [tail waitUntilCompleted];
                for (auto& t : submitted) {
                    if (t.command.status != MTLCommandBufferStatusCompleted) {
                        commandError(t.command);
                    }
                }
                submitted.clear();
                completed = serial - 1;
            }
            return !failed;
        }
    }
};

Context& ctx() {
    static Context instance;
    return instance;
}

void blit(id<MTLBuffer> src, Store& dst, size_t bytes, size_t offset) {
    auto& c = ctx();
    id<MTLBlitCommandEncoder> encoder = [c.begin() blitCommandEncoder];
    if (!encoder) return c.fail("blit", "command encoder");
    [encoder copyFromBuffer:src sourceOffset:0 toBuffer:dst.buffer destinationOffset:offset size:bytes];
    [encoder endEncoding];
    dst.lastUse = c.serial;
}

template<class T, size_t N>
void writeConstant(uint32_t p, int loc, const std::array<T, N>& values) {
    static_assert(sizeof(T) == 4 && N <= 4);
    auto& c = ctx();
    if (!p || p >= c.programs.size() || loc < 0 || size_t(loc) >= c.programs[p].constants.size()) return;
    std::memcpy(c.programs[p].constants[loc].data(), values.data(), sizeof(values));
}
}

void metal::diagnostics(bool enabled) { ctx().debug = enabled; }
bool metal::finishFrame() { return ctx().drain(); }
void metal::trimStaging() {
    for (auto& [_, stream] : ctx().streams)
        decltype(stream.gathered){}.swap(stream.gathered);
}
void metal::resetFrame() { ctx().drain(); ctx().failed = false; }
bool metal::healthy() { return !ctx().failed && ctx().queue != nil; }

const ComputeCapabilities& ComputeBackend::capabilities() { return ctx().caps; }
const char* ComputeBackend::vendor() { return "Apple"; }
const char* ComputeBackend::renderer() { return ctx().name.c_str(); }
bool ComputeBackend::supportsBindingRestore() { return true; }
bool ComputeBackend::supportsDirectDraw() { return true; }
bool ComputeBackend::supportsReadback() { return true; }

ComputeBuffer ComputeBackend::createBuffer() {
    auto& c = ctx();
    uint32_t index;
    if (c.freeSlots.empty()) {
        index = uint32_t(c.stores.size());
        c.stores.emplace_back();
    } else {
        index = c.freeSlots.back();
        c.freeSlots.pop_back();
    }
    c.stores[index].live = true;
    return {index};
}
void ComputeBackend::destroyBuffer(ComputeBuffer& b) {
    auto& c = ctx();
    if (auto* s = c.find(b)) {
        *s = {};
        c.freeSlots.push_back(b.id);
        for (auto& slot : c.slots) if (slot.id == b.id) slot = {};
        if (c.upload.id == b.id) c.upload = {};
    }
    b = {};
}
ComputeBuffer ComputeBackend::uploadBinding() { return ctx().upload; }
void ComputeBackend::bindUpload(ComputeBuffer b) { ctx().upload = b; }
void ComputeBackend::storeCopy(ComputeBuffer b, size_t n, const void* data, BufferUsage) {
    @autoreleasepool {
        auto& c = ctx();
        auto* s = c.find(b);
        if (c.failed) return;
        if (!s || n > size_t(c.caps.maxStorageBlockSize)) return c.fail("storeCopy", "invalid size or slot");
        if (!n) { s->bytes = 0; return; }

        const bool replace = s->lastUse > c.completed || !s->buffer || s->buffer.length < n;
        id<MTLBuffer> target = replace
            ? [c.device newBufferWithLength:n options:MTLResourceStorageModeShared] : s->buffer;
        if (!target || !target.contents || target.length < n)
            return c.fail("storeCopy", "shared Metal allocation");
        if (data) std::memmove(target.contents, data, n);
        s->buffer = target;
        s->bytes = n;
        if (replace) s->lastUse = 0;
    }
}
void ComputeBackend::upload(size_t n, const void* data, BufferUsage usage) {
    storeCopy(uploadBinding(), n, data, usage);
}
void ComputeBackend::resize(size_t n, BufferUsage usage) { upload(n, nullptr, usage); }
size_t ComputeBackend::allocatedSize() {
    auto* s = ctx().find(uploadBinding());
    return s ? s->bytes : 0;
}
void ComputeBackend::uploadSubData(size_t offset, size_t n, const void* data) {
    @autoreleasepool {
        if (!n) return;
        auto& c = ctx();
        auto* s = c.find(c.upload);
        if (!s || !data || offset > s->bytes || n > s->bytes - offset) { c.failed = true; return; }
        if (s->lastUse > c.completed) {

            auto staging = [c.device newBufferWithBytes:data length:n options:MTLResourceStorageModeShared];
            if (!staging) { c.failed = true; return; }
            blit(staging, *s, n, offset);
        } else {
            std::memcpy(static_cast<char*>(s->buffer.contents) + offset, data, n);
        }
    }
}
void ComputeBackend::readCopy(ComputeBuffer b, size_t n, void* data) {
    auto& c = ctx();
    auto* s = c.find(b);
    if (!n) return;
    if (!s || !data || n > s->bytes || !c.drain()) { c.failed = true; return; }
    std::memcpy(data, s->buffer.contents, n);
}
void ComputeBackend::read(size_t n, void* data) { readCopy(uploadBinding(), n, data); }
void ComputeBackend::copy(ComputeBuffer src, ComputeBuffer dst, size_t n, size_t offset) {
    @autoreleasepool {
        if (!n) return;
        auto& c = ctx();
        auto* a = c.find(src);
        auto* b = c.find(dst);
        if (!a || !b || a == b || n > a->bytes || offset > b->bytes || n > b->bytes - offset) {
            c.failed = true;
            return;
        }
        a->lastUse = c.serial;
        blit(a->buffer, *b, n, offset);
    }
}
const void* ComputeBackend::mapPersistent(ComputeBuffer b, size_t n) {
    auto* s = ctx().find(b);
    return s && s->lastUse <= ctx().completed && n <= s->bytes ? s->buffer.contents : nullptr;
}
void ComputeBackend::unmap(ComputeBuffer) {}
ComputeFence ComputeBackend::fence() {
    @autoreleasepool {
        auto& c = ctx();
        if (!c.begin() || c.failed) return nullptr;
        return new Ticket{c.submit()};
    }
}
FenceStatus ComputeBackend::wait(ComputeFence fence, uint64_t ns) {
    @autoreleasepool {
        if (!fence) return FenceStatus::Failed;
        Command command = static_cast<Ticket*>(fence)->command;
        const auto start = std::chrono::steady_clock::now();
        for (;;) {
            const auto status = command.status;
            if (status == MTLCommandBufferStatusCompleted) return FenceStatus::Ready;
            if (status == MTLCommandBufferStatusError) return FenceStatus::Failed;
            const auto elapsed = std::chrono::steady_clock::now() - start;
            if (uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()) >= ns)
                return FenceStatus::Pending;
            std::this_thread::yield();
        }
    }
}
void ComputeBackend::destroyFence(ComputeFence& f) { delete static_cast<Ticket*>(f); f = nullptr; }
void ComputeBackend::bindStorageBuffer(uint32_t i, ComputeBuffer b) {
    if (i < 16) ctx().slots[i] = b;
    else ctx().failed = true;
}
ComputeBuffer ComputeBackend::boundStorageBuffer(uint32_t i) { return i < 16 ? ctx().slots[i] : ComputeBuffer{}; }

void ComputeBackend::dispatchCompute(uint32_t x, uint32_t y, uint32_t z) {
    @autoreleasepool {
        auto& c = ctx();
        if (c.failed || !x || !y || !z) return;
        if (!c.active || c.active >= c.programs.size()) { c.failed = true; return; }
        auto& p = c.programs[c.active];
        const char* stage = p.stitch ? "stitch_commands" : "quad_main";
        const auto& limits = p.constants[0];
        const size_t slots = limits[0], capacity = limits[1];
        if (!slots || slots > (60u << 20) / 240 || !capacity || !limits[2] || !limits[3] ||
            capacity > 65536 || capacity > slots || p.constants[3][3] > slots ||
            p.constants[5][1] > std::min(limits[1], p.constants[3][3]) ||
            x != (slots + 127) / 128 || x > unsigned(c.caps.maxWorkGroupCountX) ||
            y != 1 || z != 1 || !p.pipeline || p.width != 128)
            return c.fail(stage, "invalid dispatch extent");
        const size_t vertices = capacity * 4 * sizeof(GpuVertex);
        const size_t command = sizeof(DrawElementsIndirectCommand);
        const size_t required[] = {
            p.stitch ? vertices : slots * 240, vertices, command * x,
            p.stitch ? 0 : size_t(limits[2]) * 16, p.stitch ? 0 : size_t(limits[3]) * 32,
            4, capacity * 4, p.stitch ? capacity * 4 : std::max<size_t>(1, p.constants[5][1]) * 32, p.stitch ? command : 0,
            p.stitch ? 0 : std::max<size_t>(1, p.constants[3][1]) * 16,
            p.stitch ? 0 : std::max<size_t>(1, p.constants[5][0]) * 4,
            p.stitch ? 0 : 2000 * sizeof(float),
            p.stitch ? 0 : std::max<size_t>(1, limits[2]) * sizeof(uint32_t),
            p.stitch ? 0 : std::max<size_t>(1, p.constants[3][3]) * sizeof(uint32_t)
        };
        for (unsigned i = 0; i < std::size(required); ++i) {
            if (!required[i]) continue;
            auto* s = c.find(c.slots[i]);
            if (!s || !s->buffer || s->bytes < required[i] || s->bytes > s->buffer.length)
                return c.fail(stage, "missing or undersized storage");
        }
        Command commandBuffer = c.begin();
        commandBuffer.label = [NSString stringWithUTF8String:stage];
        id<MTLComputeCommandEncoder> encoder = [commandBuffer computeCommandEncoder];
        if (!encoder) return c.fail(stage, "compute encoder");
        encoder.label = [NSString stringWithUTF8String:stage];
        [encoder setComputePipelineState:p.pipeline];
        for (unsigned i = 0; i < std::size(required); ++i) {
            if (!required[i]) continue;
            auto* s = c.find(c.slots[i]);
            [encoder setBuffer:s->buffer offset:0 atIndex:i];
            s->lastUse = c.serial;
        }
        [encoder setBytes:p.constants.data() length:sizeof(p.constants) atIndex:16];
        [encoder dispatchThreadgroups:MTLSizeMake(x,y,z) threadsPerThreadgroup:MTLSizeMake(p.width,1,1)];
        [encoder endEncoding];

        if (c.debug && !p.stitch) c.submit();
    }
}

void ComputeBackend::barrier(BarrierKind) {}

uint32_t ComputeBackend::submitProgram(std::string key, const char* label) {
    @autoreleasepool {
        auto& c = ctx();
        if (!c.queue || key.size() != 1 || !label) return 0;
        key += label;
        if (auto it = c.cache.find(key); it != c.cache.end()) return it->second;
        NSError* error = nil;
        if (!c.library) {
            auto path = metal::libraryPath();
            auto url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
            c.library = [c.device newLibraryWithURL:url error:&error];
            if (!c.library) { c.fail("load metallib", error.localizedDescription.UTF8String); return 0; }
        }
        NSString* name = [NSString stringWithUTF8String:label];
        const std::string_view kernel(label);
        if (kernel != "quad_main" && kernel != "stitch_commands") return 0;
        id<MTLFunction> function = [c.library newFunctionWithName:name];
        Program p;
        p.stitch = kernel == "stitch_commands";
        p.width = 128;
        if (function) p.pipeline = [c.device newComputePipelineStateWithFunction:function error:&error];
        if (!p.pipeline || p.pipeline.maxTotalThreadsPerThreadgroup < p.width) {
            c.fail(label, error.localizedDescription.UTF8String);
            return 0;
        }
        const auto index = uint32_t(c.programs.size());
        c.programs.push_back(p);
        c.cache.emplace(key, index);
        return index;
    }
}
uint32_t ComputeBackend::finishProgram(uint32_t p) { return p < ctx().programs.size() ? p : 0; }
void ComputeBackend::submitBlocker() {}
uint32_t ComputeBackend::finishBlocker() { return 0; }
bool ComputeBackend::programsReady(std::initializer_list<uint32_t> programs, bool blocker) {
    return !blocker && std::all_of(programs.begin(), programs.end(), [](auto p) { return !p || finishProgram(p); });
}
uint32_t ComputeBackend::currentProgram() { return ctx().active; }
void ComputeBackend::useProgram(uint32_t p, bool) { ctx().active = p; }
int ComputeBackend::location(uint32_t p, const char* name) {
    constexpr std::string_view names[]{"u_count", "u_chunkOffset", "u_firstChunk", "u_mode",
                                       "u_start", "u_firstGroup", "u_cameraEdges", "u_viewRect"};
    if (finishProgram(p) && name)
        for (int i = 0; i < 8; ++i) if (name == names[i]) return i;
    return -1;
}
void ComputeBackend::setProgramUInt4(uint32_t p, int l, const uint32_t* v) {
    writeConstant(p,l,std::array{v[0],v[1],v[2],v[3]});
}
void ComputeBackend::setUInt(int l,uint32_t x) { writeConstant(currentProgram(),l,std::array{x}); }
void ComputeBackend::setUInt2(int l,uint32_t x,uint32_t y) { writeConstant(currentProgram(),l,std::array{x,y}); }
void ComputeBackend::setInt(int l,int x) { writeConstant(currentProgram(),l,std::array{x}); }
void ComputeBackend::setInt4(int l,int x,int y,int z,int w) { writeConstant(currentProgram(),l,std::array{x,y,z,w}); }
void ComputeBackend::setInt4(int l,const int* v) { setInt4(l,v[0],v[1],v[2],v[3]); }
void ComputeBackend::setFloat(int l,float x) { writeConstant(currentProgram(),l,std::array{x}); }
void ComputeBackend::setFloat2(int l,float x,float y) { writeConstant(currentProgram(),l,std::array{x,y}); }
void ComputeBackend::setFloat3(int l,float x,float y,float z) { writeConstant(currentProgram(),l,std::array{x,y,z}); }
void ComputeBackend::setFloat4(int l,float x,float y,float z,float w) { writeConstant(currentProgram(),l,std::array{x,y,z,w}); }

namespace {
bool glOK(const char* stage) {
    const auto error = glGetError();
    if (error == GL_NO_ERROR) return true;
    if (ctx().debug) metal::reportFailure(stage, ("GL error " + std::to_string(error)).c_str());
    ctx().failed = true;
    return false;
}

struct SavedBindings {
    GLint vao = es::integer(es::vaoBinding);
    GLint array = es::integer(GL_ARRAY_BUFFER_BINDING);
    GLint element = es::integer(GL_ELEMENT_ARRAY_BUFFER_BINDING);
    ~SavedBindings() {
        es::bindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, array);

        if (es::integer(GL_ELEMENT_ARRAY_BUFFER_BINDING) != element)
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, element);
        glOK("restore VAO/VBO/EBO");
    }
};
constexpr unsigned order[]{0, 1, 2, 3, 2, 1};
template<class Index>
void buildIndices(unsigned count) {
    std::vector<Index> indices(size_t(count) * 6);
    for (unsigned i = 0; i < count; ++i)
        for (unsigned j = 0; j < 6; ++j) indices[i*6+j] = Index(4*i + order[j]);
    ComputeBackend::upload(indices.size() * sizeof(Index), indices.data(), BufferUsage::Static);
}
}

ComputeBuffer ComputeBackend::createQuadIndices(uint32_t quads) {
    if (!quads || quads > 32768 || !es::hasVao()) return {};
    const auto old = uploadBinding();
    const auto b = createBuffer();
    bindUpload(b);
    if (es::wideIndices()) buildIndices<uint32_t>(quads);
    else buildIndices<uint16_t>(std::min(quads, 16383u));
    bindUpload(old);
    return b;
}

void ComputeBackend::setupDraw(ReplayBuffers& buffers, ComputeBuffer indices) {
    auto* s = ctx().find(indices);
    if (!s || !s->bytes || !s->buffer || !s->buffer.contents || !metal::finishFrame()) return;
    while (glGetError() != GL_NO_ERROR) {}
    SavedBindings saved;
    if (!glOK("capture setupDraw bindings")) return;
    Stream stream;
    stream.wide = es::wideIndices();
    stream.capacity = unsigned(s->bytes / (6 * (stream.wide ? 4 : 2)));
    if (!stream.capacity || stream.capacity > (stream.wide ? 32768u : 16383u)) return;
    es::genVertexArrays(1, &stream.vao);
    glGenBuffers(1, &stream.vbo);
    glGenBuffers(1, &stream.ebo);
    if (stream.vao && stream.vbo && stream.ebo && glOK("generate stream VAO/VBO/EBO")) {
        es::bindVertexArray(stream.vao);
        if (glOK("bind setup VAO")) {
            glBindBuffer(GL_ARRAY_BUFFER, stream.vbo);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, stream.ebo);
        }
    }
    if (stream.vao && stream.vbo && stream.ebo && metal::healthy() && glOK("bind setup VBO/EBO")) {
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, s->bytes, s->buffer.contents, GL_STATIC_DRAW);
        const auto attr = [](unsigned slot, int n, GLenum type, GLboolean normalize, size_t offset) {
            glEnableVertexAttribArray(slot);
            glVertexAttribPointer(slot, n, type, normalize, sizeof(GpuVertex), reinterpret_cast<const void*>(offset));
        };
        attr(0, 3, GL_FLOAT, GL_FALSE, offsetof(GpuVertex, x));
        attr(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(GpuVertex, rgba));
        attr(2, 2, GL_FLOAT, GL_FALSE, offsetof(GpuVertex, u));
        if (glOK("setupDraw EBO and vertex attributes")) {
            buffers.layout = buffers.stitchedLayout = stream.vao;
            ctx().streams.emplace(stream.vao, stream);
            return;
        }
    }
    glOK("setupDraw allocation");
    es::deleteVertexArrays(1, &stream.vao);
    glDeleteBuffers(1, &stream.vbo);
    glDeleteBuffers(1, &stream.ebo);
}
void ComputeBackend::destroyDraw(ReplayBuffers& buffers) {
    auto& streams = ctx().streams;
    if (auto it = streams.find(buffers.layout); it != streams.end()) {
        const auto& s = it->second;
        es::deleteVertexArrays(1, &s.vao);
        glDeleteBuffers(1, &s.vbo);
        glDeleteBuffers(1, &s.ebo);
        streams.erase(it);
    }
    buffers.layout = buffers.stitchedLayout = 0;
}

void ComputeBackend::draw(const ReplayBuffers& b, ReplayDraw range, GpuElapsedQueries*, unsigned) {

    if (!range.indexCount || range.indexCount % 6 || range.baseVertex % 4) return;
    const metal::AtlasRun run{0, range.baseVertex / 4, range.indexCount / 6};
    metal::drawAtlas(b, {&run, 1}, nullptr, 0, run.first + run.count);
}

bool metal::drawAtlas(const ReplayBuffers& b, std::span<const AtlasRun> runs,
                      const void* nativeQuads, unsigned count, unsigned visible, const ios::MetalTrace* trace) {
    @autoreleasepool {
        auto& c = ctx();
        auto it = c.streams.find(b.layout);
        if (it == c.streams.end() || c.failed || (count && !nativeQuads) ||
            ((c.pending || !c.submitted.empty()) && !c.drain())) return false;
        auto& stream = it->second;
        if (trace) {
            char line[160];
            std::snprintf(line, sizeof(line),
                "frame1: drawAtlas enter vao=%u vbo=%u ebo=%u wide=%d cap=%u count=%u vis=%u",
                stream.vao, stream.vbo, stream.ebo, int(stream.wide), stream.capacity, count, visible);
            trace->line(line);
        }
        constexpr size_t stride = 4 * sizeof(GpuVertex);
        const auto* vertices = static_cast<const unsigned char*>(ComputeBackend::mapPersistent(b.vertices, visible * stride));
        const auto* native = static_cast<const unsigned char*>(nativeQuads);
        if (!vertices || !stream.capacity || stream.capacity > (stream.wide ? 32768u : 16383u) ||
            !stream.ebo || !stream.vbo || !stream.vao) return false;

        unsigned start = 0, end = 0;
        for (auto run : runs) {
            if (run.start < start || run.start > count || run.first < end ||
                run.first > visible || run.count > visible - run.first) return false;
            start = run.start;
            end = run.first + run.count;
        }
        if (!glOK("batch material")) return false;
        {
            SavedBindings saved;
            if (!glOK("capture draw bindings")) return false;
            es::bindVertexArray(stream.vao);
            if (!glOK("bind stream VAO")) return false;
            glBindBuffer(GL_ARRAY_BUFFER, stream.vbo);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, stream.ebo);
            if (!glOK("bind stream VAO/VBO/EBO")) return false;

            auto& gathered = stream.gathered;
            gathered.resize(stream.capacity * stride);
            unsigned used = 0;

            bool tracePage = trace != nullptr;
            auto flush = [&] {
                if (!used) return true;
                const auto n = std::exchange(used, 0u);
                glBufferData(GL_ARRAY_BUFFER, n * stride, nullptr, GL_STREAM_DRAW);
                if (!glOK("orphan stream VBO")) return false;
                glBufferSubData(GL_ARRAY_BUFFER, 0, n * stride, gathered.data());
                if (!glOK("upload stream VBO")) return false;
                if (tracePage) {
                    char line[80];
                    std::snprintf(line, sizeof(line), "frame1: drawAtlas before glDrawElements quads=%u", n);
                    trace->line(line);
                }
                glDrawElements(GL_TRIANGLES, GLsizei(n * 6),
                               stream.wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, nullptr);
                if (tracePage) {
                    trace->line("frame1: drawAtlas after glDrawElements");
                    tracePage = false;
                }
                return glOK(stream.wide ? "draw GL_UNSIGNED_INT" : "draw GL_UNSIGNED_SHORT");
            };
            auto append = [&](const unsigned char* data, size_t first, unsigned n) {
                while (n) {
                    const unsigned take = std::min(n, stream.capacity - used);
                    std::memcpy(gathered.data() + used * stride, data + first * stride, take * stride);
                    used += take;
                    first += take;
                    n -= take;
                    if (used == stream.capacity && !flush()) return false;
                }
                return true;
            };
            start = 0;
            for (auto run : runs) {
                if (!append(native, start, run.start - start) || !append(vertices, run.first, run.count)) return false;
                start = run.start;
            }
            if (!append(native, start, count - start) || !flush()) return false;
        }
        if (trace && !c.failed) trace->line("frame1: drawAtlas restored");
        return !c.failed;
    }
}

void ComputeBackend::restoreDraw(uint32_t) {}
}
