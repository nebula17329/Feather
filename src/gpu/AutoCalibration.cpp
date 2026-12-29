#include "AutoCalibration.hpp"
#include "GLFunctions.hpp"
#include "../Benchmark.hpp"
#include "../LevelQoL.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/utils/string.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>
#if defined(_M_X64) || defined(_M_IX86)
#include <intrin.h>
#endif

using namespace geode::prelude;

namespace gdopti::gpu {
namespace {
using Clock = std::chrono::steady_clock;
constexpr int kCalibrationVersion = 5;
constexpr unsigned kSmall = 512, kLarge = 16384;

double elapsedUs(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

std::string cpuBrand() {
#if defined(_M_X64) || defined(_M_IX86)
    int regs[4]{};
    __cpuid(regs, 0x80000000);
    if (static_cast<unsigned>(regs[0]) >= 0x80000004u) {
        char brand[49]{};
        for (int i = 0; i < 3; ++i) {
            __cpuid(regs, 0x80000002u + i);
            std::memcpy(brand + i * 16, regs, 16);
        }
        return brand;
    }
#endif
    return "unknown CPU";
}

struct LoadSnapshot {
    uint64_t total, idle, process;
};

std::optional<LoadSnapshot> systemLoad() {
    FILETIME idle, kernel, user, start, end, appKernel, appUser;
    if (!GetSystemTimes(&idle, &kernel, &user) ||
        !GetProcessTimes(GetCurrentProcess(), &start, &end, &appKernel, &appUser)) return {};
    const auto ticks = [](FILETIME t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return LoadSnapshot{ticks(kernel) + ticks(user), ticks(idle), ticks(appKernel) + ticks(appUser)};
}

double externalLoad(std::optional<LoadSnapshot> before) {
    const auto after = systemLoad();
    if (!before || !after || after->total <= before->total) return -1;
    const double total = static_cast<double>(after->total - before->total);
    const double excluded = static_cast<double>(after->idle - before->idle + after->process - before->process);
    return std::clamp(1.0 - excluded / total, 0.0, 1.0);
}

struct Bursts {
    double minimum;
    double jitter;
};

template <typename F>
Bursts measure(F run) {
    run();
    std::array<double, 7> times;
    for (auto& us : times) {
        const auto start = Clock::now();
        run();
        us = elapsedUs(start);
    }
    std::ranges::sort(times);
    return {times.front(), times[3] / times.front() - 1};
}

Bursts cpuProbe() {
    struct Sprite { float x, y, angle, scale, halfW, halfH; };
    std::array<Sprite, 2048> sprites;
    for (size_t i = 0; i < sprites.size(); ++i) {
        sprites[i] = {float(i * 71 % 1280), float(i * 47 % 800), float(i % 360) * 0.0174533f,
                      0.5f + float(i % 17) / 10, float(8 + i % 23), float(5 + i % 31)};
    }
    constexpr int laps = 16;
    volatile float checksum = 0;
    auto bursts = measure([&] {
        float sum = 0;
        for (int pass = 0; pass < laps; ++pass) {
            const float camera = float(pass * 11);
            for (auto& s : sprites) {
                if (s.x + s.halfW < camera || s.x - s.halfW > camera + 960 ||
                    s.y - s.halfH > 720) continue;
                s.angle += 0.001f;
                const float a = std::cos(s.angle) * s.scale, b = std::sin(s.angle) * s.scale;
                const float tx = s.x - camera - a * s.halfW + b * s.halfH;
                const float ty = s.y - b * s.halfW - a * s.halfH;
                for (int corner = 0; corner < 4; ++corner) {
                    const float x = (corner & 1) ? 2 * s.halfW : 0;
                    const float y = (corner & 2) ? 2 * s.halfH : 0;
                    sum += (a * x - b * y + tx) * (b * x + a * y + ty);
                }
            }
        }
        checksum = sum;
    });
    bursts.minimum *= 1000.0 / (laps * sprites.size());
    return bursts;
}

constexpr const char* kShader = R"(#version 430 core
layout(local_size_x = 128) in;
struct Sprite { vec4 local[2]; vec4 pose; vec4 scale; vec4 padding[9]; vec4 quad[2]; };
layout(std430, binding = 0) buffer Sprites { Sprite sprites[]; };
void main() {
    uint i = gl_GlobalInvocationID.x;
    vec4 pose = sprites[i].pose;
    float a = cos(pose.z), b = sin(pose.z);
    mat2 m = mat2(a, b, -b, a);
    for (int j = 0; j < 2; ++j) {
        vec4 p = sprites[i].local[j] * sprites[i].scale * pose.w;
        sprites[i].quad[j] = vec4(m * p.xy, m * p.zw) + pose.xyxy;
    }
}
)";

struct PendingProgram {
    GLuint id = 0;
    void submit() {
        if (!gl::init() || !gl::GetIntegeri_v || !glGetInteger64i_v || !glBindBufferRange ||
            !glGetBufferSubData || gl::capabilities().maxWorkGroupSizeX < 128) return;
        const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
        if (!shader) return;
        const char* source = kShader;
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);
        id = glCreateProgram();
        if (id) {
            glAttachShader(id, shader);
            glLinkProgram(id);
        }
        glDeleteShader(shader);
    }

    void reset() {
        if (id) glDeleteProgram(std::exchange(id, 0u));
    }

    void finishLink() {
        if (!id) return;
        GLint ok = 0;
        glGetProgramiv(id, GL_LINK_STATUS, &ok);
        if (!ok) reset();
    }
    ~PendingProgram() { reset(); }
};

struct ProbeResources {
    GLint previousProgram = 0, generic = 0, indexed = 0;
    GLint64 offset = 0, size = 0;
    GLuint buffer = 0;

    ProbeResources() {
        glGetIntegerv(GL_CURRENT_PROGRAM, &previousProgram);
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
        gl::GetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 0, &indexed);
        if (indexed) {
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, 0, &offset);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 0, &size);
        }
    }

    ~ProbeResources() {
        glUseProgram(previousProgram);

        if (size > 0) glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, indexed, offset, size);
        else gl::BindBufferBaseProc(GL_SHADER_STORAGE_BUFFER, 0, indexed);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, generic);
        if (buffer) glDeleteBuffers(1, &buffer);
    }

    bool prepare(GLuint program) {
        glUseProgram(program);
        glGenBuffers(1, &buffer);
        if (!buffer) return false;
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
        std::vector<float> data(kLarge * 60, 1.f);
        for (unsigned i = 0; i < kLarge; ++i) {
            float* sprite = data.data() + i * 60;
            sprite[0] = sprite[1] = sprite[3] = sprite[4] = -1;
            sprite[10] = float(i % 360) * 0.0174533f;
        }
        glBufferData(GL_SHADER_STORAGE_BUFFER, data.size() * sizeof(float), data.data(), GL_DYNAMIC_COPY);
        GLint bytes = 0;
        glGetBufferParameteriv(GL_SHADER_STORAGE_BUFFER, GL_BUFFER_SIZE, &bytes);
        if (bytes != kLarge * 240) return false;
        gl::BindBufferBaseProc(GL_SHADER_STORAGE_BUFFER, 0, buffer);
        return true;
    }
};

void dispatchBatch(unsigned n, int dispatches) {
    for (int i = 0; i < dispatches; ++i) {
        gl::DispatchCompute(n / 128, 1, 1);
        gl::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    }
    glFinish();
}

Bursts gpuProbe(unsigned n, int dispatches) {
    auto bursts = measure([=] { dispatchBatch(n, dispatches); });
    bursts.minimum /= dispatches;
    return bursts;
}

matjson::Value encode(AutoTimings t) {
    return matjson::makeObject({{"cpuUsPer1k", t.cpuUsPer1k}, {"gpuOverheadUs", t.gpuOverheadUs},
                                {"gpuUsPer1k", t.gpuUsPer1k}});
}

AutoTimings decode(const matjson::Value& v) {
    return {v["cpuUsPer1k"].asDouble().unwrapOr(0), v["gpuOverheadUs"].asDouble().unwrapOr(0),
            v["gpuUsPer1k"].asDouble().unwrapOr(0)};
}

AutoProfile readProfile(const std::string& key) {
    const auto json = Mod::get()->getSavedValue<matjson::Value>(key);
    if (!json.isObject()) return {};
    const auto sessions = json["cleanSessions"].asInt().unwrapOr(-1);
    const auto locked = json["locked"].asBool();
    if (!locked || sessions < 0 || sessions > 3 || (*locked && sessions < 2) ||
        (!*locked && sessions == 3)) return {};
    if (sessions && !json["firstClean"].isObject()) return {};
    const auto best = decode(json);
    const auto first = sessions ? decode(json["firstClean"]) : AutoTimings{};
    if (!best.valid() || (sessions && !first.valid())) return {};
    return {best, first, static_cast<int>(sessions), *locked};
}

struct Calibration {
    std::string adapter;
    std::string key;
    AutoProfile profile;
    bool done = true;
};

Calibration& calibration() {
    static Calibration state = [] {
        Calibration c;
        auto* mod = Mod::get();
        const auto* vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
        const auto* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
        const auto* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        if (!vendor || !renderer || !version) return c;
        c.adapter = utils::string::toLower(fmt::format("{} {}", vendor, renderer));

        const bool automated = benchmark::fullRun() || mod->hasLaunchArgument("level") ||
            mod->getLaunchFlag("benchmark") || mod->getLaunchFlag("profile-editor") ||
            mod->getLaunchFlag("profile-lifecycle") || mod->getLaunchFlag("frame-only");
        if (mod->getLaunchFlag("auto-calibration-off") || softwareRasterizer(c.adapter) ||
            (automated && !mod->getLaunchFlag("auto-calibration-cache"))) return c;

        uint64_t hash = 14695981039346656037ull;
        for (unsigned char ch : fmt::format("{}|{}|{}|{}", cpuBrand(), vendor, renderer, version)) {
            hash = (hash ^ ch) * 1099511628211ull;
        }
        c.key = fmt::format("auto-calibration-v{}-{:016x}", kCalibrationVersion, hash);
        c.profile = readProfile(c.key);
        if (automated && !c.profile.locked) c.profile = {};
        c.done = automated || c.profile.locked;
        return c;
    }();
    return state;
}

void runProbe(Calibration& c, GLuint program, std::optional<LoadSnapshot> before) {
    if (!program) {
        log::warn("Auto calibration unavailable (compute or shader setup)");
        return;
    }
    const auto cpuStart = Clock::now();
    const auto cpu = cpuProbe();
    const auto gpuStart = Clock::now();
    Bursts smallBatch, largeBatch;
    {
        ProbeResources resources;
        if (!resources.prepare(program)) {
            log::warn("Auto calibration failed (shader or buffer setup)");
            return;
        }

        dispatchBatch(kLarge, 1);
        const auto warm = Clock::now();
        dispatchBatch(kLarge, 8);
        const int repeats = static_cast<int>(std::clamp(12000.0 / elapsedUs(warm), 1.0, 24.0));
        smallBatch = gpuProbe(kSmall, repeats);
        largeBatch = gpuProbe(kLarge, repeats);
        gl::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        float result = 1;
        glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 52 * sizeof(float), sizeof(float), &result);
        if (std::abs(result) > 0.0001f || !std::isfinite(result)) {
            log::warn("Auto calibration failed (compute readback)");
            return;
        }
    }
    const auto gpuMs = elapsedUs(gpuStart) / 1000;
    const double load = externalLoad(before);
    const double jitter = std::max({cpu.jitter, smallBatch.jitter, largeBatch.jitter});
    const double slope = (largeBatch.minimum - smallBatch.minimum) / (kLarge - kSmall);
    const AutoTimings sample{cpu.minimum, smallBatch.minimum - kSmall * slope, 1000 * slope};
    const bool clean = sample.valid() && load >= 0 && load <= 0.35 && jitter <= 0.25;
    log::info("Auto calibration sample cpuUsPer1k={:.3f} gpuOverheadUs={:.3f} gpuUsPer1k={:.3f} "
              "cpuMs={:.2f} gpuMs={:.2f} external={:.1f}% jitter={:.1f}% clean={}",
              sample.cpuUsPer1k, sample.gpuOverheadUs, sample.gpuUsPer1k,
              std::chrono::duration<double, std::milli>(gpuStart - cpuStart).count(), gpuMs,
              load * 100, jitter * 100, clean);
    if (!sample.valid()) return;
    c.profile.observe(sample, clean);
    auto json = encode(c.profile.best);
    json["firstClean"] = encode(c.profile.firstClean);
    json["cleanSessions"] = c.profile.cleanSessions;
    json["locked"] = c.profile.locked;
    Mod::get()->setSavedValue(c.key, json);
    (void)Mod::get()->saveData();
}

void finishTest() {
    if (!Mod::get()->getLaunchFlag("auto-calibration-test")) return;
    std::array<wchar_t, MAX_PATH> path{};
    const auto n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!n || n >= path.size() || !std::wstring_view(path.data(), n).ends_with(L"\\GeometryDash-GD-Opti.exe")) return;
    log::info("{}", gdopti::buildDiagnosticsSummary());
    Loader::get()->queueInMainThread([] { utils::game::exit(false); });
}
}

std::string autoCalibrationSummary() {
    const auto& c = calibration();
    const auto& t = c.profile.best;
    const auto base = computeAutoThresholds(0, false, c.adapter, t);
    const auto heavy = computeAutoThresholds(7, false, c.adapter, t);
    return fmt::format("Auto calibration: {} cleanSessions={} cpuUsPer1k={:.3f} gpuOverheadUs={:.3f} "
                       "gpuUsPer1k={:.3f} avg={:.0f} peak={} coverage={}%/{}%",
        c.profile.locked ? "locked" : t.valid() ? "provisional" : "fallback", c.profile.cleanSessions,
        t.cpuUsPer1k, t.gpuOverheadUs, t.gpuUsPer1k, base.minimumAverageDensity, base.minimumPeakDensity,
        base.minimumCoverage, heavy.minimumCoverage);
}

AutoThresholds levelAutoThresholds(size_t shaderTypes, bool potato) {
    const auto& c = calibration();
    return computeAutoThresholds(shaderTypes, potato, c.adapter, c.profile.best);
}

class $modify(AutoCalibrationMenu, MenuLayer) {
    struct Fields {
        PendingProgram program;
        double submitMs = 0;
        double linkMs = 0;
        std::optional<LoadSnapshot> before;
    };

    bool init() {
        if (!MenuLayer::init()) return false;
        auto& c = calibration();
        if (c.done) {
            static bool logged = false;
            if (!std::exchange(logged, true)) {
                log::info("{} probeMs=0 (skipped)", autoCalibrationSummary());
                finishTest();
            }
        } else {
            scheduleOnce(schedule_selector(AutoCalibrationMenu::beginWindow), 0.75f);
        }
        return true;
    }

    void beginWindow(float) {

        if (calibration().done || benchmark::fullRun() || PlayLayer::get()) return;
        const auto start = Clock::now();
        m_fields->program.submit();
        m_fields->submitMs = elapsedUs(start) / 1000;
        scheduleOnce(schedule_selector(AutoCalibrationMenu::finishLink), 0.15f);
    }

    void finishLink(float) {
        const auto start = Clock::now();
        m_fields->program.finishLink();
        m_fields->linkMs = elapsedUs(start) / 1000;
        m_fields->before = systemLoad();
        scheduleOnce(schedule_selector(AutoCalibrationMenu::probe), 0.25f);
    }

    void probe(float) {
        auto& c = calibration();
        if (c.done || benchmark::fullRun() || PlayLayer::get()) return;
        c.done = true;
        const auto start = Clock::now();
        runProbe(c, m_fields->program.id, m_fields->before);
        m_fields->program.reset();
        const double ms = elapsedUs(start) / 1000;
        log::info("{} submitMs={:.2f} linkMs={:.2f} probeMs={:.2f} key={}",
                  autoCalibrationSummary(), m_fields->submitMs, m_fields->linkMs, ms, c.key);
        finishTest();
    }
};
}
