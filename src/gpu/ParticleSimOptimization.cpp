#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_WINDOWS

#pragma clang fp contract(off)

#include <Geode/Geode.hpp>
#include <Geode/modify/CCParticleSystem.hpp>

#include <immintrin.h>

#include "ParticleSimOptimization.hpp"
#include <Geode/loader/GameEvent.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstdint>
#include <cstring>

using namespace geode::prelude;

namespace {

struct Particle {
    float x, y;
    float startX, startY;
    float r, g, b, a;
    float dr, dg, db, da;
    float size, deltaSize;
    float rotation, deltaRot;
    float timeToLive;
    float colorRate;
    uint32_t atlasIndex;
    float elapsed;
    float fadeIn, fadeOut;
    float rotationDir;
    uint8_t damped;
    uint8_t pad[3];
    float dampDir, dampSize, dampRot;
    float dirX, dirY;
    float radialAccel;
    float tangentialAccel;
    float angle;
    float degreesPerSecond;
    float radius, deltaRadius;
    float radiusX, radiusY;
};
static_assert(sizeof(Particle) == 0x94);
static_assert(offsetof(Particle, damped) == 0x5c && offsetof(Particle, dampDir) == 0x60);
static_assert(offsetof(Particle, dirX) == 0x6c && offsetof(Particle, radiusX) == 0x8c);

namespace field {
constexpr size_t position = 0x4c, parent = 0xd8, visible = 0x11e, elapsed = 0x168, gravity = 0x16c,
    particles = 0x1a8, emitCounter = 0x1b0, particleIdx = 0x1b4, batchNode = 0x1b8, transformDirty = 0x1c4,
    active = 0x1cc, particleCount = 0x1d0, duration = 0x1d4, ordered = 0x22c, drawCost = 0x230,
    removed = 0x234, unschedule = 0x235, hideWhenEmpty = 0x236, emissionRate = 0x298, totalParticles = 0x29c,
    opacityModifyRGB = 0x2b0, positionType = 0x2b4, autoRemove = 0x2b8, keepOnRemove = 0x2b9,
    emitterMode = 0x2bc, worldPosDirty = 0x2c0, worldPos = 0x2c4, uniformStart = 0x2cc, uniformEnd = 0x2dc,
    uniformColor = 0x2ec, quads = 0x318, quadColor = 0x340, opacity = 0x346;
}
namespace slot {
constexpr size_t removeChild = 0x218, keepsOrder = 0x4f0, updateQuad = 0x628, postStep = 0x630;
}

template <class T>
T& at(void* object, size_t offset) {
    return *reinterpret_cast<T*>(static_cast<char*>(object) + offset);
}

using Atan2Fn = float (*)(float y, float x);
using MathFn = float (*)(float);
struct Stock {
    uintptr_t base = 0;
    const float* updateSine = nullptr;
    const float* quadSine = nullptr;
    Atan2Fn atan2 = nullptr;
    MathFn cosf = nullptr;
    MathFn sinf = nullptr;
    void* updateQuad = nullptr;
};
Stock stock;
bool enabled = false;

uint64_t hashBytes(uintptr_t address, size_t size) {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ reinterpret_cast<const uint8_t*>(address)[i]) * 0x100000001b3ull;
    }
    return hash;
}

bool resolveStock() {
    const auto module = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"libcocos2d.dll"));
    if (!module) return false;
    if (hashBytes(module + 0x6b630, 0xc2a) != 0x076a6b60a4bce16full ||
        hashBytes(module + 0x6d1d0, 0x3c1) != 0x7df265397189872cull ||
        hashBytes(module + 0x67cf0, 0xcd) != 0xfe48d36d0a785db8ull) {
        return false;
    }
    stock.base = module;
    stock.updateSine = reinterpret_cast<const float*>(module + 0x105a70);
    stock.quadSine = reinterpret_cast<const float*>(module + 0x106700);
    stock.atan2 = reinterpret_cast<Atan2Fn>(module + 0x67cf0);
    stock.cosf = *reinterpret_cast<MathFn*>(module + 0xeab28);
    stock.sinf = *reinterpret_cast<MathFn*>(module + 0xeab20);
    stock.updateQuad = reinterpret_cast<void*>(module + 0x6d1c0);
    return stock.cosf && stock.sinf;
}

void refreshEnabled() {
    static const bool resolved = resolveStock();
    enabled = resolved && Mod::get()->getSettingValue<bool>("enabled");
}

int32_t truncate(float value) {
    return _mm_cvttss_si32(_mm_set_ss(value));
}

float tableSine(const float* table, int32_t degrees) {
    const auto wide = static_cast<int16_t>(degrees);
    auto index = static_cast<uint8_t>(degrees);
    if (wide > 180) index = static_cast<uint8_t>(index + 0x4c);
    const uint8_t entry = index <= 90 ? index : static_cast<uint8_t>(180 - index);
    const float value = table[entry];
    return wide > 180 ? -value : value;
}

float tableCosine(const float* table, int32_t degrees) {
    const auto wide = static_cast<int16_t>(degrees);
    return tableSine(table, static_cast<int32_t>(wide) + (wide <= 270 ? 90 : -270));
}

template <class Fn>
Fn virtualSlot(void* object, size_t offset) {
    return reinterpret_cast<Fn>((*reinterpret_cast<void***>(object))[offset / sizeof(void*)]);
}

void copyParticle(Particle* destination, const Particle* source) {

    std::memcpy(destination, source, offsetof(Particle, pad));
    std::memcpy(&destination->dampDir, &source->dampDir, sizeof(Particle) - offsetof(Particle, dampDir));
}

struct Direction { float x, y; };

Direction normalize(float x, float y) {
    const float length = _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(y * y + x * x)));
    if (length == 0.0f) return {1.0f, 0.0f};
    return {x / length, y / length};
}

void writeQuad(char* quad, uint8_t* scratch, float opacity, bool premultiply, const Particle& p, float x, float y) {
    const auto fade = [&](float value) {
        if (p.fadeIn > p.elapsed) return value * (p.elapsed / p.fadeIn);
        if (p.fadeOut > p.timeToLive) return value * (p.timeToLive / p.fadeOut);
        return value;
    };

    const float alpha = premultiply ? fade(opacity * p.a) : fade(opacity);

    const auto components = _mm_loadu_ps(&p.r);
    const auto scaled = _mm_mul_ps(_mm_set1_ps(alpha), components);
    auto rgba = _mm_cvttps_epi32(scaled);
    if (premultiply) {
        rgba = _mm_or_si128(_mm_and_si128(rgba, _mm_set_epi32(0, -1, -1, -1)),
                            _mm_set_epi32(truncate(alpha), 0, 0, 0));
    }
    rgba = _mm_and_si128(rgba, _mm_set1_epi32(255));
    const auto words = _mm_packs_epi32(rgba, rgba);
    const auto color = _mm_cvtsi128_si32(_mm_packus_epi16(words, words));
    std::memcpy(scratch, &color, 4);
    for (const size_t vertex : {0x0c, 0x24, 0x3c, 0x54}) std::memcpy(quad + vertex, &color, 4);

    const auto put = [&](size_t offset, __m128 pair) {
        _mm_storel_epi64(reinterpret_cast<__m128i*>(quad + offset), _mm_castps_si128(pair));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(quad + offset + 0x18),
                         _mm_srli_si128(_mm_castps_si128(pair), 8));
    };
    const float half = p.size * 0.5f;
    const auto center = _mm_setr_ps(x, y, x, y);
    if (p.rotation == 0.0f) {
        put(0, _mm_add_ps(_mm_setr_ps(-half, half, -half, -half), center));
        put(0x30, _mm_add_ps(_mm_setr_ps(half, half, half, -half), center));
        return;
    }
    const int32_t degrees = truncate(360.0f - p.rotation);
    const float corner = -half;
    const float a = tableCosine(stock.quadSine, degrees) * corner;
    const float b = tableSine(stock.quadSine, degrees) * corner;
    const float sum = b + a, ab = a - b, ba = b - a;
    put(0, _mm_add_ps(_mm_setr_ps(sum, ba, ab, sum), center));
    put(0x30, _mm_add_ps(_mm_setr_ps(ba, -b - a, -a - b, ab), center));
}

float wrapTurn(float delta) {
    if (delta > 180.0f) return delta + -360.0f;
    if (-180.0f > delta) return delta + 360.0f;
    return delta;
}

bool emitParticles(CCParticleSystem* system, float dt) {
    void* e = system;
    at<uint8_t>(e, field::worldPosDirty) = 1;
    at<int32_t>(e, field::drawCost) = 0;

    if (at<uint8_t>(e, field::active) && !(at<float>(e, field::emissionRate) == 0.0f)) {
        const float rate = 1.0f / at<float>(e, field::emissionRate);
        if (at<uint32_t>(e, field::particleCount) < at<uint32_t>(e, field::totalParticles)) {
            float counter = dt + at<float>(e, field::emitCounter);
            at<float>(e, field::emitCounter) = counter;
            while (counter > rate) {
                uint32_t count = at<uint32_t>(e, field::particleCount);
                if (count != at<uint32_t>(e, field::totalParticles)) {
                    auto* slot = reinterpret_cast<tCCParticle*>(at<char*>(e, field::particles) + count * sizeof(Particle));
                    system->initParticle(slot);
                    count = ++at<uint32_t>(e, field::particleCount);
                }
                counter = at<float>(e, field::emitCounter) - rate;
                at<float>(e, field::emitCounter) = counter;
                if (!(count < at<uint32_t>(e, field::totalParticles))) break;
            }
        }
        const float duration = at<float>(e, field::duration);
        const float elapsed = dt + at<float>(e, field::elapsed);
        at<float>(e, field::elapsed) = elapsed;
        if (!(duration == -1.0f) && elapsed > duration) {
            at<float>(e, field::elapsed) = duration;
            at<uint8_t>(e, field::active) = 0;
            at<int32_t>(e, field::emitCounter) = 0;
        }
        at<uint8_t>(e, field::visible) =
            at<uint8_t>(e, field::hideWhenEmpty) && at<uint32_t>(e, field::particleCount) != 0;
    }
    return at<uint8_t>(e, field::visible) != 0;
}

struct Work {
    CCParticleSystem* system;
    float dt;
    float currentX, currentY;
    uint32_t before, after;
    bool ordered, simulate, autoRemove, pendingAutoRemove;
};

void prepare(Work& job, CCParticleSystem* system, float dt) {
    job.system = system;
    job.dt = dt;
    job.pendingAutoRemove = false;
    job.before = at<uint32_t>(system, field::particleCount);
    job.simulate = emitParticles(system, dt);
    if (!job.simulate) return;
    void* e = system;
    job.autoRemove = at<uint8_t>(e, field::autoRemove) != 0;
    job.ordered = at<uint8_t>(e, field::ordered) && !virtualSlot<bool (*)(void*)>(e, slot::keepsOrder)(e);
    CCPoint current{0.0f, 0.0f};
    const int32_t positionType = at<int32_t>(e, field::positionType);
    if (positionType == 0) {
        if (at<uint8_t>(e, field::worldPosDirty)) {
            at<uint8_t>(e, field::worldPosDirty) = 0;
            at<CCPoint>(e, field::worldPos) = system->convertToWorldSpace(CCPoint{0.0f, 0.0f});
        }
        current = at<CCPoint>(e, field::worldPos);
    } else if (positionType == 1) {
        current = at<CCPoint>(e, field::position);
    }
    job.currentX = current.x;
    job.currentY = current.y;
}

void simulateParticles(Work& job) {
    void* e = job.system;
    const float dt = job.dt;
    const auto step = _mm_set1_ps(dt);
    const float turnRate = dt * 10.0f;
    float drawCost = 0.0f;
    const int32_t positionType = at<int32_t>(e, field::positionType);
    const bool gravityMode = at<int32_t>(e, field::emitterMode) == 0;
    const float gravityX = at<float>(e, field::gravity);
    const float gravityY = at<float>(e, field::gravity + 4);
    const auto gravityStep = _mm_mul_ps(_mm_setr_ps(gravityX, gravityY, 0, 0), step);
    const bool uniformColor = at<uint8_t>(e, field::uniformColor) != 0;
    const auto* uniformStart = &at<float>(e, field::uniformStart);
    const auto* uniformEnd = &at<float>(e, field::uniformEnd);
    auto* particles = at<Particle*>(e, field::particles);
    auto* quads = at<char*>(e, field::quads);
    auto* scratch = &at<uint8_t>(e, field::quadColor);
    const auto opacity = static_cast<float>(static_cast<int32_t>(at<uint8_t>(e, field::opacity)));
    const bool premultiply = at<uint8_t>(e, field::opacityModifyRGB) != 0;

    uint32_t index = 0;
    uint32_t count = at<uint32_t>(e, field::particleCount);
    while (index < count) {
        Particle& p = particles[index];
        p.timeToLive = p.timeToLive - dt;
        if (p.timeToLive > 0.0f) {
            const float rotation = dt * p.deltaRot + p.rotation;
            p.rotation = rotation;
            if (gravityMode && p.radialAccel == 0 && p.tangentialAccel == 0 && p.rotationDir == 0) {
                const auto loadXY = [](const float* src) {
                    return _mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(src)));
                };
                const auto storeXY = [](float* dst, __m128 xy) {
                    _mm_storel_epi64(reinterpret_cast<__m128i*>(dst), _mm_castps_si128(xy));
                };
                const auto dir = _mm_add_ps(gravityStep, loadXY(&p.dirX));
                storeXY(&p.dirX, dir);
                storeXY(&p.x, _mm_add_ps(_mm_mul_ps(dir, step), loadXY(&p.x)));
            } else if (gravityMode) {
                float tx = gravityX;
                float ty = gravityY;
                bool normalized = false;
                float nx = 0.0f, ny = 0.0f;

                if (!(p.radialAccel == 0.0f) && (p.x != 0.0f || p.y != 0.0f)) {
                    const auto unit = normalize(p.x, p.y);
                    nx = unit.x;
                    ny = unit.y;
                    normalized = true;
                    tx = tx + nx * p.radialAccel;
                    ty = ty + ny * p.radialAccel;
                }
                if (!(p.tangentialAccel == 0.0f)) {
                    if (!normalized && (p.x != 0.0f || p.y != 0.0f)) {
                        const auto unit = normalize(p.x, p.y);
                        nx = unit.x;
                        ny = unit.y;
                        normalized = true;
                    }
                    if (normalized) {
                        tx = tx + -ny * p.tangentialAccel;
                        ty = ty + nx * p.tangentialAccel;
                    }
                }
                const float dirX = tx * dt + p.dirX;
                p.dirX = dirX;
                const float dirY = ty * dt + p.dirY;
                p.dirY = dirY;
                const float moveX = dirX * dt;
                const float moveY = dirY * dt;
                if (!(p.rotationDir == 0.0f)) {
                    const float heading = stock.atan2(moveY, moveX) * 57.29578f;
                    p.rotation = wrapTurn((p.rotationDir - heading) - rotation) * turnRate + rotation;
                }
                p.y = moveY + p.y;
                p.x = moveX + p.x;
            } else {
                const float radius = dt * p.deltaRadius + p.radius;
                p.radius = radius;
                if (p.rotationDir == 0.0f) {
                    if (p.degreesPerSecond == 0.0f) {
                        p.y = -p.radiusY * radius;
                        p.x = -p.radiusX * radius;
                    } else {
                        float angle = p.degreesPerSecond * dt + p.angle;
                        p.angle = angle;
                        if (angle > 6.2831855f) {
                            angle = angle - 6.2831855f;
                            p.angle = angle;
                        } else if (0.0f > angle) {
                            angle = angle + 6.2831855f;
                            p.angle = angle;
                        }
                        const int32_t degrees = truncate(angle * 57.29578f);
                        p.x = -tableCosine(stock.updateSine, degrees) * radius;
                        p.y = -tableSine(stock.updateSine, degrees) * radius;
                    }
                } else {
                    const float angle = p.degreesPerSecond * dt + p.angle;
                    p.angle = angle;
                    const float x = -stock.cosf(angle) * radius;
                    const float y = -stock.sinf(angle) * radius;
                    const float heading = stock.atan2(y - p.y, x - p.x) * 57.29578f;
                    float turn = wrapTurn((p.rotationDir - heading) - rotation);
                    if (!(0.1f > p.elapsed)) turn = turn * turnRate;
                    p.rotation = turn + rotation;
                    p.y = y;
                    p.x = x;
                }
            }

            const float age = dt + p.elapsed;
            p.elapsed = age;
            if (!uniformColor) {
                const auto delta = _mm_mul_ps(step, _mm_loadu_ps(&p.dr));
                _mm_storeu_ps(&p.r, _mm_add_ps(delta, _mm_loadu_ps(&p.r)));
            } else {
                const float progress = age * p.colorRate;
                const auto remaining = static_cast<float>(1.0 - static_cast<double>(progress));
                const float a = dt * p.da + p.a;
                const auto first = _mm_mul_ps(_mm_set1_ps(remaining), _mm_loadu_ps(uniformStart));
                const auto last = _mm_mul_ps(_mm_set1_ps(progress), _mm_loadu_ps(uniformEnd));
                _mm_storeu_ps(&p.r, _mm_add_ps(first, last));
                p.a = a;
            }
            float size = dt * p.deltaSize + p.size;
            size = 0.0f > size ? 0.0f : size;
            p.size = size;
            drawCost = drawCost + size * size;
            if (p.rotation > 360.0f) p.rotation = p.rotation - 360.0f;
            else if (0.0f > p.rotation) p.rotation = p.rotation + 360.0f;

            float x = p.x;
            float y = p.y;
            if (positionType == 0 || positionType == 1) {
                x = (p.x - job.currentX) + p.startX;
                y = (p.y - job.currentY) + p.startY;
            }
            writeQuad(quads + index * 0x60, scratch, opacity, premultiply, p, x, y);

            if (p.damped) {
                if (!(p.dampDir == 0.0f)) {
                    const float keep = 1.0f - p.dampDir * dt;
                    p.dirY = keep * p.dirY;
                    p.dirX = keep * p.dirX;
                }
                if (!(p.dampSize == 0.0f)) p.deltaSize = (1.0f - p.dampSize * dt) * p.deltaSize;
                if (!(p.dampRot == 0.0f)) p.deltaRot = (1.0f - p.dampRot * dt) * p.deltaRot;
            }
            ++index;
            continue;
        }

        const uint32_t last = count - 1;
        if (index != last) {
            if (!job.ordered) {
                copyParticle(&particles[index], &particles[last]);
            } else {
                for (uint32_t i = index; i < last; ++i) {
                    copyParticle(&particles[i], &particles[i + 1]);
                }
            }
        }
        if (--count == 0 && job.autoRemove) {
            at<uint32_t>(e, field::particleIdx) = index;
            at<uint32_t>(e, field::particleCount) = 0;
            job.pendingAutoRemove = true;
            return;
        }
    }

    at<uint32_t>(e, field::particleIdx) = index;
    at<uint32_t>(e, field::particleCount) = count;
    at<float>(e, field::drawCost) = drawCost;
    at<uint8_t>(e, field::transformDirty) = 0;
    const bool visible = at<uint8_t>(e, field::hideWhenEmpty) && count != 0;
    at<uint8_t>(e, field::visible) = visible;
}

void finish(const Work& job) {
    if (!job.simulate) return;
    auto* system = job.system;
    void* e = system;
    if (job.pendingAutoRemove) {
        bool cleanup = false;
        if (!at<uint8_t>(e, field::keepOnRemove)) {
            if (at<uint8_t>(e, field::unschedule)) system->unscheduleUpdate();
            cleanup = at<uint8_t>(e, field::keepOnRemove) == 0;
        }
        auto* parent = at<CCNode*>(e, field::parent);
        virtualSlot<void (*)(CCNode*, CCNode*, bool)>(parent, slot::removeChild)(parent, system, cleanup);
        at<uint8_t>(e, field::removed) = 1;
    } else if (at<uint8_t>(e, field::visible)) {
        virtualSlot<void (*)(void*)>(e, slot::postStep)(e);
    }
}

bool replaceable(CCParticleSystem* system) {
    return enabled && !at<void*>(system, field::batchNode) && at<char*>(system, field::quads) &&
        virtualSlot<void*>(system, slot::updateQuad) == stock.updateQuad &&
        *static_cast<const uint8_t*>(stock.updateQuad) == 0x48;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(GJBaseGameLayer, m_temporaryParticles) == 0x3208);
#pragma clang diagnostic pop

constexpr unsigned parallelThreshold = 8192;
constexpr unsigned capacity = 1024;
struct Simulation {
    std::array<Work, capacity> work;
    std::array<Work*, capacity> ready;
    std::array<CCParticleSystem*, capacity * 2> seen{};
    std::array<std::thread, 2> threads;
    unsigned workers = 0;
    unsigned size = 0, cursor = 0;
    unsigned jobs = 0;
    unsigned control = 0;
    uint64_t parallelFrames = 0, parallelParticles = 0;
    alignas(64) std::atomic<unsigned> next{0};
    alignas(64) std::atomic<unsigned> epoch{0};
    alignas(64) std::atomic<unsigned> remaining{0};

    void consume() {
        for (;;) {
            const auto i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= jobs) return;
            simulateParticles(*ready[i]);
        }
    }

    void worker() {
        unsigned observed = 0;
        for (;;) {
            epoch.wait(observed, std::memory_order_acquire);
            observed = epoch.load(std::memory_order_acquire);
            if (observed == UINT_MAX) return;
            _mm_setcsr(control);
            consume();
            if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) remaining.notify_one();
        }
    }

    void start() {
        parallelFrames = parallelParticles = 0;
        if (workers || !enabled) return;
        static const bool supported = hashBytes(base::get() + 0x34b3c0, 0x204) == 0x32d5990f3e6ee6f6ull;
        if (!supported || Mod::get()->getLaunchFlag("particle-inline")) return;
        epoch.store(0);
        const auto cores = std::thread::hardware_concurrency();
        try {
            while (workers < threads.size() && workers + 2 < cores) {
                threads[workers] = std::thread([this] { worker(); });
                ++workers;
            }
        } catch (const std::system_error&) {
            stop();
        }
    }

    void stop() {
        epoch.store(UINT_MAX, std::memory_order_release);
        epoch.notify_all();
        while (workers) threads[--workers].join();
    }

    void dispatch(unsigned live) {
        if (jobs < 2 || live < parallelThreshold) {
            for (unsigned i = 0; i < jobs; ++i) simulateParticles(*ready[i]);
            return;
        }
        ++parallelFrames;
        parallelParticles += live;
        control = _mm_getcsr();
        next.store(0, std::memory_order_relaxed);
        remaining.store(workers, std::memory_order_relaxed);
        epoch.fetch_add(1, std::memory_order_release);
        epoch.notify_all();
        consume();
        for (unsigned spin = 0; spin < 256 && remaining.load(std::memory_order_acquire); ++spin) _mm_pause();
        while (auto pending = remaining.load(std::memory_order_acquire)) remaining.wait(pending);
    }

    void stage(GJBaseGameLayer* layer, float dt) {

        if (!workers || size) return;
        auto* list = layer->m_temporaryParticles;
        if (!list || list->data->num > capacity || list->data->num < 2) return;
        unsigned count = 0, live = 0;
        seen.fill(nullptr);

        for (auto* system : CCArrayExt<CCParticleSystem*>(list)) {
            if (!system || at<uint8_t>(system, field::removed) || !replaceable(system) ||
                virtualSlot<void*>(system, 0x20) != reinterpret_cast<void*>(stock.base + 0x6b610) ||
                virtualSlot<void*>(system, slot::postStep) != reinterpret_cast<void*>(stock.base + 0x6cc40)) break;

            const auto mask = seen.size() - 1;
            auto key = (reinterpret_cast<uintptr_t>(system) >> 4) & mask;
            while (seen[key] && seen[key] != system) key = (key + 1) & mask;
            if (seen[key]) break;
            seen[key] = system;
            work[count++].system = system;
            live += at<uint32_t>(system, field::particleCount);
        }
        if (count < 2 || live < parallelThreshold) return;
        jobs = live = cursor = 0;
        while (size < count) {
            auto& job = work[size++];
            auto* system = job.system;
            prepare(job, system, dt);
            if (!job.simulate) continue;
            const auto n = at<uint32_t>(system, field::particleCount);
            live += n;
            ready[jobs++] = &job;

            if (n && job.autoRemove) {
                const auto* p = at<Particle*>(system, field::particles);
                if (std::none_of(p, p + n, [dt](const Particle& x) { return x.timeToLive - dt > 0; })) break;
            }
        }
        dispatch(live);

        for (unsigned i = 0; i < size; ++i) {
            auto& job = work[i];
            job.after = std::exchange(at<uint32_t>(job.system, field::particleCount), job.before);
        }
    }
};
Simulation simulation;
thread_local bool consuming = false;
thread_local bool preparing = false;
}

void gdopti::gpu::startParticleWorkers() { simulation.start(); }
void gdopti::gpu::stopParticleWorkers() { simulation.stop(); }
void gdopti::gpu::reportParticleWorkers() {
    log::info("GPU particle workers: threads={}, parallelUpdates={}, particles={}", simulation.workers,
              simulation.parallelFrames, simulation.parallelParticles);
}

bool gdopti::gpu::stageParticles(GJBaseGameLayer* layer, float dt) {
    if (preparing || consuming || layer->m_particleCount < static_cast<int>(parallelThreshold)) return false;
    preparing = true;
    simulation.stage(layer, dt);
    preparing = false;
    consuming = simulation.size != 0;
    return consuming;
}

void gdopti::gpu::endParticleStage() {
    simulation.size = simulation.cursor = 0;
    consuming = false;
}

class $modify(FeatherParticleSim, CCParticleSystem) {
    void update(float dt) {
        if (consuming && simulation.cursor < simulation.size && simulation.work[simulation.cursor].system == this) {
            auto& job = simulation.work[simulation.cursor++];
            at<uint32_t>(this, field::particleCount) = job.after;
            finish(job);
            return;
        }
        if (!replaceable(this)) return CCParticleSystem::update(dt);
        Work job;
        prepare(job, this, dt);
        if (job.simulate) simulateParticles(job);
        finish(job);
    }
};

$execute {
    GameEvent(GameEventType::Exiting).listen([] {
        const auto start = std::chrono::steady_clock::now();
        const auto count = simulation.workers;
        simulation.stop();
        if (Mod::get()->getLaunchFlag("profile-lifecycle"))
            log::info("Lifecycle particle_workers={} join={:.3f}", count,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }).leak();
    listenForSettingChanges<bool>("enabled", [](bool) { Loader::get()->queueInMainThread(refreshEnabled); });
    Loader::get()->queueInMainThread(refreshEnabled);
}

#endif
