#include "AndroidGles.hpp"
#include "shaders/ReplayGles31.glsl.hpp"
#include "../gpu/AutoTuning.hpp"
#include "../gpu/ComputeBackend.hpp"
#include "../ios/IosHardwareProbe.hpp"
#include "../ios/IosMetalTrace.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <sstream>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gdopti::gpu {
namespace {
constexpr GLenum storage = GL_SHADER_STORAGE_BUFFER;
constexpr unsigned slotCount = 14;
constexpr std::string_view registers[]{"u_count", "u_chunkOffset", "u_firstChunk", "u_mode",
                                       "u_start", "u_firstGroup", "u_cameraEdges", "u_viewRect"};
using Constants = std::array<std::array<uint32_t, 4>, 8>;
static_assert(sizeof(Constants) == 128);

struct Program {
    GLuint name = 0;
    GLint locations[8]{};
    Constants constants{};
};
struct Store {
    size_t bytes = 0;

    std::vector<uint32_t> staging;
    size_t valid = 0;
};
struct Stream {
    GLuint vao = 0, vbo = 0, ebo = 0;
    unsigned capacity = 0;
    bool wide = false;
    std::vector<unsigned char> gathered;
};

struct Context {
    EGLContext owner = EGL_NO_CONTEXT;
    ComputeCapabilities caps;
    GLint invocations = 0, shared = 0;
    std::string failure, smoke = "not run";
    Program programs[3];
    uint32_t active = 0;
    ComputeBuffer upload, slots[slotCount]{};
    std::unordered_map<GLuint, Store> stores;
    std::unordered_map<GLuint, Stream> streams;

    bool fail(std::string reason) {
        if (failure.empty()) failure = std::move(reason);
        caps.supported = false;
        return false;
    }
    bool current() const { return owner && owner == eglGetCurrentContext(); }
    bool check(const char* stage) {
        if (!current()) return fail("EGL context lost or replaced");
        auto error = glGetError();
        if (error != GL_NO_ERROR) return fail(std::string(stage) + " GL error " + std::to_string(error));
        return failure.empty();
    }
    Store* find(ComputeBuffer b) {
        auto it = stores.find(b.id);
        return it == stores.end() ? nullptr : &it->second;
    }
    void probe();
    bool smokeTest();
    GLuint compile(const char* source, const char* label);
};

Context& ctx() {
    static Context c;
    if (!c.owner && eglGetCurrentContext()) {
        c.owner = eglGetCurrentContext();
        c.probe();
    } else if (c.owner && !c.current()) {

        c.fail("EGL context lost or replaced");
    }
    return c;
}

GLint integer(GLenum key) {
    GLint result = 0;
    glGetIntegerv(key, &result);
    return result;
}

struct Bindings {
    Context& c;
    const gles::Api& gl;
    GLint program = integer(GL_CURRENT_PROGRAM), vao = integer(GL_VERTEX_ARRAY_BINDING);
    GLint array = integer(GL_ARRAY_BUFFER_BINDING), element = integer(GL_ELEMENT_ARRAY_BUFFER_BINDING);
    GLint generic = integer(GL_SHADER_STORAGE_BUFFER_BINDING);
    struct Slot { GLint buffer; GLint64 start, size; };
    Slot previous[slotCount]{};
    unsigned mask = 0;

    explicit Bindings(Context& context) : c(context), gl(gles::api()) {}
    GLint64 rangeValue(GLenum key, unsigned i) const {

        GLint value = 0;
        gl.getIndexed(key, i, &value);
        if (value >= 0 && value < INT32_MAX) return value;
        GLint64 wide = 0;
        gl.getIndexed64(key, i, &wide);
        return wide;
    }
    void bind(unsigned i, GLuint buffer) {
        auto& s = previous[i];
        gl.getIndexed(GL_SHADER_STORAGE_BUFFER_BINDING, i, &s.buffer);
        if (s.buffer) {
            s.start = rangeValue(GL_SHADER_STORAGE_BUFFER_START, i);
            s.size = rangeValue(GL_SHADER_STORAGE_BUFFER_SIZE, i);
            if (s.start < 0 || s.size < 0 || s.start > PTRDIFF_MAX || s.size > PTRDIFF_MAX - s.start) {
                c.fail("unrepresentable indexed SSBO range");
                return;
            }
        }
        if (!c.check("save SSBO slot")) return;
        mask |= 1u << i;
        gl.bindBase(storage, i, buffer);
    }
    ~Bindings() {
        if (!c.current()) return;
        for (unsigned i = 0; i < slotCount; ++i) {
            if (!(mask & (1u << i))) continue;
            const auto& s = previous[i];
            if (s.buffer && s.size > 0) gl.bindRange(storage, i, s.buffer, s.start, s.size);
            else gl.bindBase(storage, i, s.buffer);
        }
        glBindBuffer(storage, generic);
        if (integer(GL_CURRENT_PROGRAM) != program) glUseProgram(program);
        if (integer(GL_VERTEX_ARRAY_BINDING) != vao) gl.bindVao(vao);
        if (integer(GL_ARRAY_BUFFER_BINDING) != array) glBindBuffer(GL_ARRAY_BUFFER, array);
        if (integer(GL_ELEMENT_ARRAY_BUFFER_BINDING) != element) glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, element);
        c.check("restore GL bindings");
    }
};

GLuint Context::compile(const char* source, const char* label) {
    GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    GLuint program = glCreateProgram();
    GLint ok = 0;
    char log[1024]{};
    if (shader && program) {
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);
        glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok) glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        else {
            glAttachShader(program, shader);
            glLinkProgram(program);
            glGetProgramiv(program, GL_LINK_STATUS, &ok);
            if (!ok) glGetProgramInfoLog(program, sizeof(log), nullptr, log);
        }
    }
    if (shader) glDeleteShader(shader);
    if (check(label) && ok) return program;
    if (program) glDeleteProgram(program);
    fail(std::string(label) + " compile/link failed: " + log);
    return 0;
}

bool readBound(Context& c, size_t bytes, void* dst) {
    const auto& gl = gles::api();
    gl.barrier(gl.readBarrier());
    if (!c.check("read barrier")) return false;
    auto* data = gl.map(storage, 0, bytes, GL_MAP_READ_BIT);
    if (!data) {
        c.check("glMapBufferRange");
        return c.fail("glMapBufferRange returned null");
    }
    std::memcpy(dst, data, bytes);
    if (!gl.unmap(storage)) return c.fail("glUnmapBuffer reported corrupted data");
    return c.check("SSBO readback");
}

bool Context::smokeTest() {
    constexpr char test[] = R"glsl(#version 310 es
precision highp float;
precision highp int;
layout(local_size_x = 4) in;
layout(std430, binding = 0) buffer Test { uint values[4]; };
void main() {
    uint gid = gl_GlobalInvocationID.x;
    values[gid] = 42u + gid;
}
)glsl";
    GLuint program = compile(test, "compute smoke");
    if (!program) return false;
    GLuint buffer = 0;
    uint32_t words[4]{};
    {
        Bindings saved(*this);
        glGenBuffers(1, &buffer);
        if (buffer && check("smoke setup")) {
            glBindBuffer(storage, buffer);
            if (check("smoke bind")) glBufferData(storage, sizeof(words), words, GL_DYNAMIC_READ);
            if (check("smoke allocation")) saved.bind(0, buffer);
            glUseProgram(program);
            if (check("smoke bindings")) saved.gl.dispatch(1, 1, 1);
            if (check("smoke dispatch")) readBound(*this, sizeof(words), words);
        } else fail("smoke buffer creation failed");
    }
    if (current()) {
        glDeleteBuffers(1, &buffer);
        glDeleteProgram(program);
    }
    if (!check("smoke cleanup")) return false;
    for (unsigned i = 0; i < 4; ++i) {
        if (words[i] != 42 + i)
            return fail("smoke lane " + std::to_string(i) + " read " + std::to_string(words[i]));
    }
    return true;
}

void Context::probe() {
    const auto& gl = gles::api();
    if (!gl.es31()) { fail("requires OpenGL ES 3.1+, got " + gl.version); return; }
    if (!gl.missing.empty()) { fail("missing " + gl.missing); return; }
    if (!gl.vao()) { fail("no complete core or OES VAO API"); return; }
    while (glGetError() != GL_NO_ERROR) {}
    caps.maxStorageBindings = integer(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS);
    caps.maxComputeStorageBlocks = integer(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS);
    gl.getIndexed(GL_MAX_COMPUTE_WORK_GROUP_SIZE, 0, &caps.maxWorkGroupSizeX);
    gl.getIndexed(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0, &caps.maxWorkGroupCountX);
    gl.get64(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &caps.maxStorageBlockSize);
    invocations = integer(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS);
    shared = integer(GL_MAX_COMPUTE_SHARED_MEMORY_SIZE);
    if (!check("compute limits")) return;
    const auto enough = [&](const char* name, int64_t actual, int minimum) {
        return actual >= minimum || fail(std::string(name) + "=" + std::to_string(actual) +
                                         " < " + std::to_string(minimum));
    };
    if (!enough("GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS", caps.maxComputeStorageBlocks, slotCount) ||
        !enough("GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS", caps.maxStorageBindings, slotCount) ||
        !enough("GL_MAX_COMPUTE_WORK_GROUP_SIZE[0]", caps.maxWorkGroupSizeX, 128) ||
        !enough("GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS", invocations, 128) ||
        !enough("GL_MAX_COMPUTE_WORK_GROUP_COUNT[0]", caps.maxWorkGroupCountX, 1) ||
        !enough("GL_MAX_SHADER_STORAGE_BLOCK_SIZE", caps.maxStorageBlockSize, 2000 * sizeof(float)) ||
        !enough("GL_MAX_COMPUTE_SHARED_MEMORY_SIZE", shared, 1024)) return;
    if (softwareRasterizer(ios::androidAdapter())) { fail("software rasterizer"); return; }
    caps.supported = smokeTest();
    smoke = caps.supported ? "PASS" : "FAIL";
}
}

std::string replaySummary() {
    auto& c = ctx();
    std::ostringstream out;
    out << "SSBO blocks=" << c.caps.maxComputeStorageBlocks << " bindings=" << c.caps.maxStorageBindings
        << " maxBytes=" << c.caps.maxStorageBlockSize << " groupX=" << c.caps.maxWorkGroupSizeX
        << " groupsX=" << c.caps.maxWorkGroupCountX << " invocations=" << c.invocations
        << " shared=" << c.shared << "\ncomputeSmoke=" << c.smoke << " compute="
        << (!c.owner ? "no current EGL context" : c.caps.supported ? "ready" : c.failure);
    return out.str();
}

const ComputeCapabilities& ComputeBackend::capabilities() { return ctx().caps; }
const char* ComputeBackend::vendor() { return gles::api().vendor.c_str(); }
const char* ComputeBackend::renderer() { return gles::api().renderer.c_str(); }
bool ComputeBackend::supportsBindingRestore() { return true; }
bool ComputeBackend::supportsDirectDraw() { return true; }
bool ComputeBackend::supportsReadback() { return capabilities().supported; }

bool mobile::healthy() { return ctx().caps.supported; }
void mobile::diagnostics(bool) {}
bool mobile::finishFrame() { return healthy() && ctx().check("finish frame"); }
void mobile::resetFrame() {
    auto& c = ctx();
    c.active = 0;
    c.upload = {};
    for (auto& slot : c.slots) slot = {};
}
void mobile::trimStaging() {
    for (auto& [_, s] : ctx().stores) {
        s.valid = 0;
        decltype(s.staging){}.swap(s.staging);
    }
    for (auto& [_, stream] : ctx().streams) decltype(stream.gathered){}.swap(stream.gathered);
}

ComputeBuffer ComputeBackend::createBuffer() {
    if (!mobile::healthy()) return {};
    GLuint id = 0;
    glGenBuffers(1, &id);
    if (!ctx().check("glGenBuffers") || !id) { ctx().fail("buffer creation failed"); return {}; }
    ctx().stores.try_emplace(id);
    return {id};
}
void ComputeBackend::destroyBuffer(ComputeBuffer& b) {
    auto& c = ctx();
    if (c.stores.erase(b.id)) {
        if (c.current()) glDeleteBuffers(1, &b.id);
        for (auto& slot : c.slots) if (slot.id == b.id) slot = {};
        if (c.upload.id == b.id) c.upload = {};
    }
    b = {};
}
ComputeBuffer ComputeBackend::uploadBinding() { return ctx().upload; }
void ComputeBackend::bindUpload(ComputeBuffer b) { ctx().upload = b; }
size_t ComputeBackend::allocatedSize() {
    auto* s = ctx().find(uploadBinding());
    return s ? s->bytes : 0;
}
void ComputeBackend::storeCopy(ComputeBuffer b, size_t n, const void* data, BufferUsage usage) {
    auto& c = ctx();
    if (!c.caps.supported) return;
    auto* s = c.find(b);
    if (!s || n > uint64_t(c.caps.maxStorageBlockSize) || n > PTRDIFF_MAX) {
        c.fail("missing store or oversized SSBO");
        return;
    }
    Bindings saved(c);
    glBindBuffer(storage, b.id);
    if (!c.check("bind upload")) return;
    const GLenum hint = usage == BufferUsage::Static ? GL_STATIC_DRAW :
                        usage == BufferUsage::Stream ? GL_STREAM_DRAW : GL_DYNAMIC_COPY;
    glBufferData(storage, n, data, hint);
    s->valid = 0;
    s->bytes = c.check("allocate SSBO") ? n : 0;
}
void ComputeBackend::upload(size_t n, const void* data, BufferUsage usage) {
    storeCopy(uploadBinding(), n, data, usage);
}
void ComputeBackend::resize(size_t n, BufferUsage usage) { upload(n, nullptr, usage); }
void ComputeBackend::uploadSubData(size_t offset, size_t n, const void* data) {
    if (!n || !mobile::healthy()) return;
    auto& c = ctx();
    auto* s = c.find(c.upload);
    if (!s || !data || offset > s->bytes || n > s->bytes - offset) {
        c.fail("invalid upload range");
        return;
    }
    Bindings saved(c);
    glBindBuffer(storage, c.upload.id);
    if (!c.check("bind subdata")) return;
    glBufferSubData(storage, offset, n, data);
    s->valid = 0;
    c.check("upload subdata");
}
void ComputeBackend::readCopy(ComputeBuffer b, size_t n, void* dst) {
    if (!n || !mobile::healthy()) return;
    auto& c = ctx();
    auto* s = c.find(b);
    if (!s || !dst || n > s->bytes) { c.fail("invalid read range"); return; }
    Bindings saved(c);
    glBindBuffer(storage, b.id);
    if (c.check("bind readback")) readBound(c, n, dst);
}
void ComputeBackend::read(size_t n, void* data) { readCopy(uploadBinding(), n, data); }
void ComputeBackend::copy(ComputeBuffer src, ComputeBuffer dst, size_t n, size_t offset) {
    if (!n || !mobile::healthy()) return;
    auto& c = ctx();
    auto* a = c.find(src);
    auto* b = c.find(dst);
    if (!a || !b || a == b || n > a->bytes || offset > b->bytes || n > b->bytes - offset) {
        c.fail("invalid buffer copy");
        return;
    }
    Bindings saved(c);
    const GLint old = integer(GL_COPY_READ_BUFFER_BINDING);
    glBindBuffer(GL_COPY_READ_BUFFER, src.id);
    glBindBuffer(storage, dst.id);
    saved.gl.barrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    if (c.check("bind copy")) saved.gl.copy(GL_COPY_READ_BUFFER, storage, 0, offset, n);
    glBindBuffer(GL_COPY_READ_BUFFER, old);
    b->valid = 0;
    c.check("buffer copy");
}
const void* ComputeBackend::mapPersistent(ComputeBuffer b, size_t n) {
    if (!n || !mobile::healthy()) return nullptr;
    auto* s = ctx().find(b);
    if (!s || n > s->bytes) { ctx().fail("invalid staging length"); return nullptr; }
    if (s->valid < n) {
        s->staging.resize((n + 3) / 4);
        readCopy(b, n, s->staging.data());
        if (!mobile::healthy()) return nullptr;
        s->valid = n;
    }
    return s->staging.data();
}
void ComputeBackend::unmap(ComputeBuffer b) {
    if (auto* s = ctx().find(b)) s->valid = 0;
}
ComputeFence ComputeBackend::fence() {
    return mobile::healthy() ? gles::api().fence(GL_SYNC_GPU_COMMANDS_COMPLETE, 0) : nullptr;
}
FenceStatus ComputeBackend::wait(ComputeFence f, uint64_t ns) {
    if (!f || !mobile::healthy()) return FenceStatus::Failed;
    auto result = gles::api().wait(static_cast<GLsync>(f), GL_SYNC_FLUSH_COMMANDS_BIT, ns);
    if (result == GL_TIMEOUT_EXPIRED) return FenceStatus::Pending;
    return result == GL_ALREADY_SIGNALED || result == GL_CONDITION_SATISFIED ? FenceStatus::Ready : FenceStatus::Failed;
}
void ComputeBackend::destroyFence(ComputeFence& f) {
    if (f && ctx().current()) gles::api().deleteSync(static_cast<GLsync>(f));
    f = nullptr;
}

void ComputeBackend::bindStorageBuffer(uint32_t i, ComputeBuffer b) {
    if (i < slotCount) ctx().slots[i] = b;
    else ctx().fail("SSBO slot out of range");
}
ComputeBuffer ComputeBackend::boundStorageBuffer(uint32_t i) {
    return i < slotCount ? ctx().slots[i] : ComputeBuffer{};
}

void ComputeBackend::dispatchCompute(uint32_t x, uint32_t y, uint32_t z) {
    auto& c = ctx();
    if (!c.caps.supported) return;
    if (!finishProgram(c.active)) { c.fail("no active compute program"); return; }
    auto& p = c.programs[c.active];
    const bool stitch = c.active == 2;
    const auto& limits = p.constants[0];
    const size_t slots = limits[0], capacity = limits[1];
    if (!slots || slots > (60u << 20) / 240 || !capacity || !limits[2] || !limits[3] ||
        capacity > 65536 || capacity > slots || p.constants[3][3] > slots ||
        p.constants[5][1] > std::min(limits[1], p.constants[3][3]) ||
        x != (slots + 127) / 128 || x > unsigned(c.caps.maxWorkGroupCountX) || y != 1 || z != 1) {
        c.fail("invalid compute extent");
        return;
    }

    const uint64_t vertices = capacity * 4 * sizeof(GpuVertex);
    constexpr uint64_t cmd = sizeof(DrawElementsIndirectCommand);
    const uint64_t required[slotCount]{
        stitch ? vertices : slots * 240, vertices, cmd * x,
        stitch ? 0 : limits[2] * 16ull, stitch ? 0 : limits[3] * 32ull,
        4, capacity * 4, stitch ? capacity * 4 : std::max(1u, p.constants[5][1]) * 32ull,
        stitch ? cmd : 0, stitch ? 0 : std::max(1u, p.constants[3][1]) * 16ull,
        stitch ? 0 : std::max(1u, p.constants[5][0]) * 4ull,
        stitch ? 0ull : 2000 * sizeof(float), stitch ? 0 : limits[2] * 4ull,
        stitch ? 0 : std::max(1u, p.constants[3][3]) * 4ull
    };
    Bindings saved(c);
    for (unsigned i = 0; i < slotCount; ++i) {
        if (!required[i]) continue;
        auto* s = c.find(c.slots[i]);
        if (!s || s->bytes < required[i]) {
            c.fail("undersized SSBO " + std::to_string(i));
            return;
        }
        s->valid = 0;
        saved.bind(i, c.slots[i].id);
        if (!c.check("bind compute SSBO")) return;
    }
    glUseProgram(p.name);
    if (!c.check("bind compute program")) return;
    for (unsigned i = 0; i < p.constants.size(); ++i) {
        if (p.locations[i] < 0) continue;
        if (i == 0 || i == 3 || i == 5)
            saved.gl.uniform4ui(p.locations[i], 1, p.constants[i].data());
        else {
            GLfloat floats[4];
            std::memcpy(floats, p.constants[i].data(), sizeof(floats));
            glUniform4fv(p.locations[i], 1, floats);
        }
    }
    if (!c.check("compute uniforms")) return;
    saved.gl.dispatch(x, y, z);
    c.check(stitch ? "stitch_commands" : "quad_main");
}

void ComputeBackend::barrier(BarrierKind consumers) {
    if (!mobile::healthy() || consumers == BarrierKind::None) return;
    auto& gl = gles::api();
    if (consumers == BarrierKind::Storage) gl.barrier(GL_SHADER_STORAGE_BARRIER_BIT);
    else gl.barrier(GL_ALL_BARRIER_BITS);
    ctx().check("compute memory barrier");
}

uint32_t ComputeBackend::submitProgram(std::string, const char* label) {
    auto& c = ctx();
    if (!c.caps.supported || !label) return 0;
    const std::string_view kernel(label);
    unsigned id = kernel == "quad_main" ? 1 : kernel == "stitch_commands" ? 2 : 0;
    if (!id) return 0;
    auto& p = c.programs[id];
    if (p.name) return id;
    p.name = c.compile(id == 1 ? gles::quad_main : gles::stitch_commands, label);
    if (!p.name) return 0;
    for (size_t i = 0; i < std::size(registers); ++i) {
        p.locations[i] = glGetUniformLocation(p.name, registers[i].data());
        if (p.locations[i] < 0 && (id == 1 || i == 0)) {
            c.fail("missing uniform " + std::string(registers[i]));
            return 0;
        }
    }
    return c.check("uniform locations") ? id : 0;
}
uint32_t ComputeBackend::finishProgram(uint32_t p) {
    return p && p < 3 && ctx().programs[p].name && mobile::healthy() ? p : 0;
}
void ComputeBackend::submitBlocker() {}
uint32_t ComputeBackend::finishBlocker() { return 0; }
bool ComputeBackend::programsReady(std::initializer_list<uint32_t> programs, bool blocker) {
    return !blocker && std::all_of(programs.begin(), programs.end(), [](auto p) { return !p || finishProgram(p); });
}
uint32_t ComputeBackend::currentProgram() { return ctx().active; }
void ComputeBackend::useProgram(uint32_t p, bool) { ctx().active = p; }
int ComputeBackend::location(uint32_t p, const char* name) {
    if (finishProgram(p) && name)
        for (int i = 0; i < 8; ++i) if (name == registers[i]) return i;
    return -1;
}

namespace {
template<class T, size_t N>
void writeConstant(uint32_t p, int loc, const std::array<T, N>& values) {
    static_assert(sizeof(T) == 4 && N <= 4);
    if (p && p < 3 && loc >= 0 && loc < 8)
        std::memcpy(ctx().programs[p].constants[loc].data(), values.data(), sizeof(values));
}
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
template<class Index>
void makeIndices(unsigned count) {
    constexpr unsigned order[]{0, 1, 2, 3, 2, 1};
    std::vector<Index> indices(count * 6);
    for (unsigned i = 0; i < count; ++i)
        for (unsigned j = 0; j < 6; ++j) indices[i*6+j] = Index(4*i + order[j]);
    ComputeBackend::upload(indices.size() * sizeof(Index), indices.data(), BufferUsage::Static);
}
void release(Stream& s) {
    if (!ctx().current()) return;
    gles::api().deleteVao(1, &s.vao);
    glDeleteBuffers(1, &s.vbo);
    glDeleteBuffers(1, &s.ebo);
}
}

ComputeBuffer ComputeBackend::createQuadIndices(uint32_t quads) {
    if (!quads || quads > 32768 || !mobile::healthy()) return {};
    auto old = uploadBinding(), b = createBuffer();
    bindUpload(b);
    if (gles::api().wide) makeIndices<uint32_t>(quads);
    else makeIndices<uint16_t>(std::min(quads, 16383u));
    bindUpload(old);
    return b;
}

void ComputeBackend::setupDraw(ReplayBuffers& buffers, ComputeBuffer indices) {
    auto& c = ctx();
    auto* s = c.find(indices);
    if (!c.caps.supported || !s || !s->bytes) return;
    while (glGetError() != GL_NO_ERROR) {}
    Bindings saved(c);
    Stream stream;
    stream.wide = saved.gl.wide;
    stream.capacity = unsigned(s->bytes / (6 * (stream.wide ? 4 : 2)));
    if (!stream.capacity || stream.capacity > (stream.wide ? 32768u : 16383u)) return;
    saved.gl.genVao(1, &stream.vao);
    glGenBuffers(1, &stream.vbo);
    if (stream.vao && stream.vbo && c.check("create stream")) {
        saved.gl.bindVao(stream.vao);
        if (c.check("bind stream VAO")) {
            glBindBuffer(GL_ARRAY_BUFFER, stream.vbo);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indices.id);
            if (c.check("bind stream buffers")) {
                const auto attr = [](unsigned slot, int n, GLenum type, GLboolean normalize, size_t offset) {
                    glEnableVertexAttribArray(slot);
                    glVertexAttribPointer(slot, n, type, normalize, sizeof(GpuVertex),
                                          reinterpret_cast<const void*>(offset));
                };
                attr(0, 3, GL_FLOAT, GL_FALSE, offsetof(GpuVertex, x));
                attr(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(GpuVertex, rgba));
                attr(2, 2, GL_FLOAT, GL_FALSE, offsetof(GpuVertex, u));
                if (c.check("stream attributes")) {

                    stream.ebo = indices.id;
                    c.stores.erase(indices.id);
                    buffers.layout = buffers.stitchedLayout = stream.vao;
                    c.streams.emplace(stream.vao, std::move(stream));
                    return;
                }
            }
        }
    }
    c.fail("stream setup failed");
    release(stream);
}
void ComputeBackend::destroyDraw(ReplayBuffers& b) {
    auto& streams = ctx().streams;
    if (auto it = streams.find(b.layout); it != streams.end()) {
        release(it->second);
        streams.erase(it);
    }
    b.layout = b.stitchedLayout = 0;
}
void ComputeBackend::draw(const ReplayBuffers& b, ReplayDraw range, GpuElapsedQueries*, unsigned) {
    if (!range.indexCount || range.indexCount % 6 || range.baseVertex % 4) return;
    const mobile::AtlasRun run{0, range.baseVertex / 4, range.indexCount / 6};
    mobile::drawAtlas(b, {&run, 1}, nullptr, 0, run.first + run.count);
}
void ComputeBackend::restoreDraw(uint32_t) {}

bool mobile::drawAtlas(const ReplayBuffers& b, std::span<const AtlasRun> runs,
                       const void* nativeQuads, unsigned count, unsigned visible, const ios::MetalTrace* trace) {
    auto& c = ctx();
    constexpr size_t stride = 4 * sizeof(GpuVertex);
    auto it = c.streams.find(b.layout);
    if (!healthy() || it == c.streams.end() || (count && !nativeQuads) ||
        uint64_t(count) * stride > SIZE_MAX || visible > 65536) return false;
    auto& stream = it->second;
    auto* vertices = static_cast<const unsigned char*>(ComputeBackend::mapPersistent(b.vertices, visible * stride));
    auto* native = static_cast<const unsigned char*>(nativeQuads);
    if (!vertices || !stream.capacity) return false;
    unsigned start = 0, end = 0;
    for (auto run : runs) {
        if (run.start < start || run.start > count || run.first < end ||
            run.first > visible || run.count > visible - run.first) return false;
        start = run.start;
        end = run.first + run.count;
    }
    {
        while (glGetError() != GL_NO_ERROR) {}
        Bindings saved(c);
        saved.gl.bindVao(stream.vao);
        if (!c.check("bind atlas VAO")) return false;
        glBindBuffer(GL_ARRAY_BUFFER, stream.vbo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, stream.ebo);
        if (!c.check("bind atlas buffers")) return false;
        auto& gathered = stream.gathered;
        gathered.resize(stream.capacity * stride);
        unsigned used = 0;
        auto flush = [&] {
            if (!used) return true;
            const auto n = std::exchange(used, 0u);
            glBufferData(GL_ARRAY_BUFFER, n * stride, nullptr, GL_STREAM_DRAW);
            if (!c.check("orphan atlas VBO")) return false;
            glBufferSubData(GL_ARRAY_BUFFER, 0, n * stride, gathered.data());
            if (!c.check("upload atlas VBO")) return false;
            glDrawElements(GL_TRIANGLES, GLsizei(n * 6), stream.wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, nullptr);
            return c.check("draw atlas");
        };
        auto append = [&](const unsigned char* data, size_t first, unsigned n) {
            while (n) {
                auto take = std::min(n, stream.capacity - used);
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
    if (trace && healthy()) trace->line("frame1: drawAtlas restored");
    return healthy();
}
}

std::string gdopti::gles::computeSummary() { return gpu::replaySummary(); }
