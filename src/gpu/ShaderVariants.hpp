#pragma once

#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_WINDOWS
#include "Prefetch.hpp"
#include <Geode/Geode.hpp>
#include <Geode/binding/ShaderLayer.hpp>
#include <Geode/utils/crypto.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace gdopti::gpu {

class ShaderVariants {
    using Program = cocos2d::CCGLProgram;
    using Clock = std::chrono::steady_clock;

    static constexpr size_t capacity = 256;
    static constexpr size_t maxLocations = 256;
    static constexpr std::array guards{
        "_shockWaveTime", "_shockLineTime", "_bulgeValue", "_pinchValue",
        "_glitchTop", "_colmod", "_rowmod", "_cGRGBOffset", "_chromaticXOff",
        "_chromaticYOff", "_radialBlurValue", "_motionBlurValue", "_grayscaleValue",
        "_sepiaValue", "_invertColorValue", "_hueShiftCosA", "_colorChangeC", "_lensCircleStrength"
    };

    struct Entry {
        const void* bytes;
        GLint location;
        const void* table;
        const void* previous;
        const void* next;
    };
    static_assert(offsetof(Entry, next) == 0x20);
    struct Field {
        std::string name;
        GLenum type;
        GLint location;
    };
    struct Input {
        const float* value = nullptr;
        uint16_t from, to;
        GLenum type;
        std::array<float, 4> last{};

        template<size_t N>
        bool changed() {
            if (!std::memcmp(last.data(), value, N * sizeof(float))) return false;
            std::memcpy(last.data(), value, N * sizeof(float));
            return true;
        }
    };
    enum class State : unsigned char { pending, ready, rejected };
    struct Variant {
        std::atomic<State> state{State::pending};
        unsigned mask = 0;
        GLuint linked = 0;
        GLint mvp = -1;
        Program* program = nullptr;
        unsigned generation = 0;
        std::vector<Input> inputs;
    };

    Program* original_ = nullptr;
    GLuint stock_ = 0;
    HGLRC context_ = nullptr;
    std::array<const float*, guards.size()> guardData_{};
    static constexpr float zero_[4]{};
    Variant* last_ = nullptr;
    unsigned generation_ = 0;
    const void* head_ = nullptr;
    const void* tail_ = nullptr;
    unsigned indexed_ = 0;

    uint64_t hits_ = 0, misses_ = 0, pending_ = 0, rejected_ = 0;
    double maxQueueUs_ = 0, maxAdoptUs_ = 0;
    bool profile_ = false;
    uint64_t samples_ = 0;
    double lookupUs_ = 0;
    std::atomic<bool> failed_{false};
    HDC dc_ = nullptr;
    HGLRC worker_ = nullptr;
    std::string source_, vertexSource_;
    std::array<GLint, 3> attributes_{};
    static constexpr std::array names{"a_position", "a_texCoord", "a_color"};
    std::vector<Field> fields_;
    std::array<GLint, guards.size()> locations_{};
    std::array<const float*, maxLocations> values_{};

    std::array<uint16_t, 65536> lookup_{};
    std::array<Variant, capacity> slots_{};
    std::atomic<unsigned> requested_{0};
    static constexpr unsigned stop = capacity + 1;
    std::thread thread_;
    unsigned coldRun_ = 0;
    std::atomic<unsigned> maxWorkerUs_{0};
    std::atomic<unsigned> maxMainCompileUs_{0};
    std::thread::id owner_ = std::this_thread::get_id();

    static double elapsed(Clock::time_point start) {
        return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
    }

    bool indexValues() {
        const void* first = original_->m_pHashForUniforms;
        if (first != head_) {
            head_ = first;
            tail_ = nullptr;
            indexed_ = 0;
            values_.fill(zero_);
        }
        const void* next = first;
        if (tail_) std::memcpy(&next, static_cast<const std::byte*>(tail_) + offsetof(Entry, next), sizeof(next));
        if (!next) return first != nullptr;
        while (next) {
            Entry e;
            std::memcpy(&e, next, sizeof(e));
            if (!e.bytes || !e.table || e.previous != tail_ || static_cast<size_t>(e.location) >= maxLocations ||
                ++indexed_ > maxLocations) return false;
            values_[e.location] = static_cast<const float*>(e.bytes);
            tail_ = next;
            next = e.next;
        }
        ++generation_;
        for (size_t i = 0; i < locations_.size(); ++i) guardData_[i] = values_[locations_[i]];
        return true;
    }

    bool inspect(GLuint id) {
        GLint count = 0;
        glGetProgramiv(id, GL_ATTACHED_SHADERS, &count);
        if (count != 2) return false;
        GLuint attached[2]{};
        glGetAttachedShaders(id, 2, &count, attached);
        if (count != 2) return false;
        for (auto shader : attached) {
            GLint type = 0, length = 0;
            glGetShaderiv(shader, GL_SHADER_TYPE, &type);
            glGetShaderiv(shader, GL_SHADER_SOURCE_LENGTH, &length);
            if (length < 2 || length > 65536) return false;
            std::string text(length, '\0');
            glGetShaderSource(shader, length, &length, text.data());
            text.resize(length);
            const auto hash = geode::sha256(std::string_view(text)).toString();
            if (type == GL_VERTEX_SHADER && hash == "dfe1d899550e2d8aee27db536adc75fd841dbd0df82e64568bd5c8ec9bca4f6f") {
                vertexSource_ = std::move(text);
            } else if (type == GL_FRAGMENT_SHADER && hash == "d586cd1e4d7323e5f953a5ff18c4e287c9a8e5bb69ab77f5ece031533bb2dfbb") {
                source_ = std::move(text);
            } else return false;
        }
        if (vertexSource_.empty() || source_.empty()) return false;
        for (size_t i = 0; i < names.size(); ++i) attributes_[i] = glGetAttribLocation(id, names[i]);
        glGetProgramiv(id, GL_ACTIVE_UNIFORMS, &count);
        for (GLint i = 0; i < count; ++i) {
            char name[128]{};
            GLint size = 0;
            GLenum type = 0;
            glGetActiveUniform(id, i, sizeof(name), nullptr, &size, &type, name);
            if (std::string_view(name) == "CC_MVPMatrix") continue;
            const auto loc = glGetUniformLocation(id, name);
            if (size != 1 || static_cast<size_t>(loc) >= maxLocations) return false;
            switch (type) {
                case GL_FLOAT: case GL_BOOL: case GL_SAMPLER_2D:
                case GL_FLOAT_VEC2: case GL_FLOAT_VEC3: case GL_FLOAT_VEC4: break;
                default: return false;
            }
            fields_.push_back({name, type, loc});
        }
        for (size_t i = 0; i < guards.size(); ++i) {
            locations_[i] = glGetUniformLocation(id, guards[i]);
            if (static_cast<size_t>(locations_[i]) >= maxLocations) return false;
        }
        return true;
    }

    unsigned mask() const {
        const auto& v = guardData_;
        const auto bit = [](bool enabled, unsigned i) { return static_cast<unsigned>(enabled) << i; };
        const bool radial = v[10][0] != 0;
        return bit(v[0][0] > 0, 0) | bit(v[1][0] != 0, 1) | bit(v[2][0] > 0, 2) |
            bit(v[3][0] != 0 || v[3][1] != 0, 3) | bit(v[4][0] > 0, 4) |
            bit(v[5][0] != 1 || v[6][0] != 1, 5) | bit(v[7][0] != 0, 6) |
            bit(v[8][0] != 0 || v[9][0] != 0, 7) | bit(radial, 8) |
            bit(!radial && (v[11][0] != 0 || v[11][1] != 0), 9) |
            bit(v[12][0] > 0, 10) | bit(v[13][0] > 0, 11) | bit(v[14][3] > 0, 12) |
            bit(v[15][0] != 0, 13) | bit(v[16][0] > 0, 14) | bit(v[17][0] > 0, 15);
    }

    std::string specialize(unsigned bits) const {

        constexpr unsigned order[] = {0,1,2,3,4,5,6,4,7,8,9,10,11,12,13,14,15};
        std::string text = source_;
        size_t pos = text.find("void main()");
        for (auto index : order) {
            const auto start = text.find(index == 9 ? "\n\telse if (" : "\n\tif (", pos);
            if (start == std::string::npos) return {};
            const auto first = text.find('(', start) + 1;
            const auto last = text.find(')', first);
            if (!first || last == std::string::npos) return {};
            text.replace(first, last - first, bits & (1u << index) ? "true" : "false");
            pos = first;
        }

        if (coldRun_) text.insert(0, "#line " + std::to_string(coldRun_) + "\n");
        return text;
    }

    static GLuint shader(GLenum type, const std::string& text) {
        const auto id = glCreateShader(type);
        if (!id) return 0;
        const auto* bytes = text.c_str();
        glShaderSource(id, 1, &bytes, nullptr);
        glCompileShader(id);
        GLint ok = GL_FALSE;
        glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
        if (ok) return id;
        glDeleteShader(id);
        return 0;
    }

    bool compile(GLuint vertex, Variant& v) const {
        const auto text = specialize(v.mask);
        if (text.empty()) return false;
        const auto fragment = shader(GL_FRAGMENT_SHADER, text);
        if (!fragment) return false;
        const auto id = glCreateProgram();
        if (!id) {
            glDeleteShader(fragment);
            return false;
        }
        glAttachShader(id, vertex);
        glAttachShader(id, fragment);
        glDeleteShader(fragment);
        for (size_t i = 0; i < names.size(); ++i)
            if (attributes_[i] >= 0) glBindAttribLocation(id, attributes_[i], names[i]);
        glLinkProgram(id);
        GLint ok = GL_FALSE;
        glGetProgramiv(id, GL_LINK_STATUS, &ok);
        if (ok) v.mvp = glGetUniformLocation(id, "CC_MVPMatrix");
        if (!ok || v.mvp < 0) {
            glDeleteProgram(id);
            return false;
        }
        for (const auto& f : fields_) {
            const auto to = glGetUniformLocation(id, f.name.c_str());
            if (to > UINT16_MAX) {
                glDeleteProgram(id);
                return false;
            }
            if (to >= 0) v.inputs.push_back({nullptr, static_cast<uint16_t>(f.location),
                                            static_cast<uint16_t>(to), f.type});
        }
        std::sort(v.inputs.begin(), v.inputs.end(), [](const Input& a, const Input& b) {
            return a.type < b.type;
        });
        v.linked = id;

        glFinish();
        return true;
    }

    void run() {
        if (!wglMakeCurrent(dc_, worker_)) {
            failed_.store(true, std::memory_order_release);
            return;
        }
        GLuint vertex = 0;
        for (unsigned i = 0; ; ) {
            const auto count = requested_.load(std::memory_order_acquire);
            if (count == stop) break;
            if (i == count) {
                requested_.wait(count, std::memory_order_relaxed);
                continue;
            }
            auto& v = slots_[i++];
            const auto begin = Clock::now();
            if (!vertex) vertex = shader(GL_VERTEX_SHADER, vertexSource_);
            const auto result = vertex && compile(vertex, v);
            auto& peak = std::this_thread::get_id() == owner_ ? maxMainCompileUs_ : maxWorkerUs_;
            peak.store(std::max(peak.load(std::memory_order_relaxed), static_cast<unsigned>(elapsed(begin))),
                       std::memory_order_relaxed);
            v.state.store(result ? State::ready : State::rejected, std::memory_order_release);
        }
        if (vertex) glDeleteShader(vertex);
        wglMakeCurrent(nullptr, nullptr);
    }

    void adopt(Variant& v) {

        v.program = new Program;
        v.program->m_uProgram = v.linked;
        std::fill_n(v.program->m_uUniforms, cocos2d::kCCUniform_MAX, -1);
        v.program->m_uUniforms[cocos2d::kCCUniformMVPMatrix] = v.mvp;
        v.program->m_bUsesTime = false;
    }

    void upload(Variant& v) {
        if (v.generation != generation_) {
            for (auto& u : v.inputs) u.value = values_[u.from];
            v.generation = generation_;
        }
        for (auto& u : v.inputs) {
            const auto* f = u.value;
            switch (u.type) {
                case GL_BOOL:
                    if (u.changed<1>()) glProgramUniform1i(v.linked, u.to, *f != 0);
                    break;
                case GL_SAMPLER_2D:
                    if (u.changed<1>()) {
                        GLint unit;
                        std::memcpy(&unit, f, sizeof(unit));
                        glProgramUniform1i(v.linked, u.to, unit);
                    }
                    break;
                case GL_FLOAT:
                    if (u.changed<1>()) glProgramUniform1f(v.linked, u.to, *f);
                    break;
                case GL_FLOAT_VEC2:
                    if (u.changed<2>()) glProgramUniform2fv(v.linked, u.to, 1, f);
                    break;
                case GL_FLOAT_VEC3:
                    if (u.changed<3>()) glProgramUniform3fv(v.linked, u.to, 1, f);
                    break;
                case GL_FLOAT_VEC4:
                    if (u.changed<4>()) glProgramUniform4fv(v.linked, u.to, 1, f);
                    break;
            }
        }
    }

public:
    bool start(ShaderLayer& layer, bool profile) {

        static const bool supported = [] {
            auto digest = geode::sha256File(geode::dirs::getGameDir() / "libcocos2d.dll");
            return digest.isOk() && digest.unwrap().toString() ==
                "79c2f6567e5851225520803f460c6c5f6f49a2eac9afb8f3bd88d4c5697bef4e";
        }();
        if (!supported) return false;
        profile_ = profile;
        if (profile && geode::Mod::get()->getLaunchFlag("shader-cold"))
            coldRun_ = GetCurrentProcessId();
        original_ = layer.m_shader;
        if (!original_ || !layer.m_sprite || original_ != layer.m_sprite->getShaderProgram()) return false;
        if (!glProgramUniform1i || !glProgramUniform1f || !glProgramUniform2fv ||
            !glProgramUniform3fv || !glProgramUniform4fv) return false;
        context_ = wglGetCurrentContext();
        dc_ = wglGetCurrentDC();
        stock_ = original_->getProgram();
        if (!context_ || !dc_ || !stock_ || !glIsProgram(stock_) || !inspect(stock_)) return false;
        values_.fill(zero_);
        guardData_.fill(zero_);
        using Create = HGLRC(WINAPI*)(HDC, HGLRC, const int*);
        auto create = reinterpret_cast<Create>(wglGetProcAddress("wglCreateContextAttribsARB"));
        if (!create || reinterpret_cast<uintptr_t>(create) <= 3 ||
            reinterpret_cast<uintptr_t>(create) == UINTPTR_MAX) return false;
        worker_ = create(dc_, context_, nullptr);
        if (!worker_) return false;
        try {
            thread_ = std::thread([this] { run(); });
        } catch (const std::system_error&) {
            return false;
        }
        return true;
    }

    ~ShaderVariants() {
        const auto start = Clock::now();
        const auto count = requested_.exchange(stop, std::memory_order_release);
        requested_.notify_one();
        if (thread_.joinable()) thread_.join();
        if (geode::Mod::get()->getLaunchFlag("profile-lifecycle"))
            geode::log::info("Lifecycle shader_variants={} join={:.3f}", count,
                std::chrono::duration<double, std::milli>(Clock::now() - start).count());
        if (worker_) wglDeleteContext(worker_);
        const bool same = context_ && context_ == wglGetCurrentContext();
        for (unsigned i = 0; i < count; ++i) {
            auto& v = slots_[i];
            if (v.program) {
                if (!same) v.program->m_uProgram = 0;
                v.program->release();
            } else if (same && v.linked) glDeleteProgram(v.linked);
        }
    }

    Program* bind(ShaderLayer& layer, Program* program) {
        const auto started = profile_ ? Clock::now() : Clock::time_point{};

        if (last_) prefetchRead(last_);
        if (tail_) prefetchRead(tail_);
        for (const auto* ptr : guardData_) prefetchRead(ptr);
        if (last_) {
            for (auto& input : last_->inputs)
                prefetchRead(input.value);
        }
        if (layer.m_shader != original_ || program != original_ || stock_ != program->getProgram() ||
            wglGetCurrentContext() != context_ || failed_.load(std::memory_order_acquire) || !indexValues()) {
            ++rejected_;
            return nullptr;
        }
        const auto bits = mask();
        if (last_ && last_->mask == bits) {
            ++hits_;
            upload(*last_);
            if (profile_) {
                lookupUs_ += elapsed(started);
                ++samples_;
            }
            return last_->program;
        }
        auto& index = lookup_[bits];
        if (!index) {
            const auto count = requested_.load(std::memory_order_relaxed);
            if (count >= capacity) {
                ++rejected_;
                return nullptr;
            }
            ++misses_;
            slots_[count].mask = bits;
            index = static_cast<uint16_t>(count + 1);
            requested_.store(index, std::memory_order_release);
            requested_.notify_one();
            if (profile_) maxQueueUs_ = std::max(maxQueueUs_, elapsed(started));
            return nullptr;
        }
        auto& v = slots_[index - 1];
        const bool first = !v.program;
        if (first) {
            const auto state = v.state.load(std::memory_order_acquire);
            if (state == State::pending) { ++pending_; return nullptr; }
            if (state == State::rejected) { ++rejected_; return nullptr; }
            adopt(v);
        }
        ++hits_;
        last_ = &v;
        upload(v);
        if (profile_) {
            const auto bindUs = elapsed(started);
            if (first) maxAdoptUs_ = std::max(maxAdoptUs_, bindUs);
            lookupUs_ += bindUs;
            ++samples_;
        }
        return v.program;
    }

    uint64_t misses() const { return misses_; }

    void report() const {
        geode::log::info("GPU shader cache hits={} misses={} pending={} rejected={} queueMaxUs={:.3f} adoptMaxUs={:.3f} bindUs={:.3f}",
            hits_, misses_, pending_, rejected_, maxQueueUs_, maxAdoptUs_, samples_ ? lookupUs_ / samples_ : 0.);
        if (profile_) geode::log::info("GPU shader timing maxCompileMs={:.3f} workerMaxMs={:.3f}",
            maxMainCompileUs_.load() / 1000., maxWorkerUs_.load() / 1000.);
    }
};

}

#endif
