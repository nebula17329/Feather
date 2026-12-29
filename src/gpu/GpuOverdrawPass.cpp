#include "GpuOverdrawPass.hpp"
#include "DirtyRedraw.hpp"
#include "GLFunctions.hpp"
#include "GpuStaticRendererInternal.hpp"
#include "OverdrawHeatmap.hpp"
#include "ParticleDrawBarriers.hpp"
#include "PotatoShader.hpp"
#include "TextureAlphaAnalysis.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/binding/ShaderLayer.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <unordered_map>

using namespace geode::prelude;

namespace gdopti::gpu {
namespace {

constexpr uint32_t kMaxDepthOrders = (1u << 20) - 2u;

constexpr float kTexelInset = 1.25f;
constexpr float kMinInteriorTexels = 2.0f;
constexpr float kEdgeMarginPixels = 0.5f;
constexpr float kMinBlockerPixels = 4.0f;

constexpr float kScaleTolerance = 0.98f;

constexpr uint64_t kPassInfoFrames = 240;
constexpr size_t kHeaderBytes = 32;

constexpr double kCoverageUnits = 4096.0;

constexpr double kMinBlockerCoverage = 0.25;
constexpr uint64_t kCoverageProbeFrames = 30;
constexpr uint64_t kCoverageSampleFrames = 8;

constexpr const char* kBlockerVertex = R"GLSL(
#version 430 core
layout(std430, binding = 15) readonly buffer Blockers {
    uint b_command[8];
    vec4 b_blockers[];
};
uniform mat4 u_mvp;
uniform uint u_capacity;
// Vertex Z range of the blockers that belong to this target pass.
uniform vec2 u_zRange;
void main() {
    uint blocker = uint(gl_InstanceID);
    vec4 first = blocker < u_capacity ? b_blockers[2u * blocker] : vec4(0.0);
    vec4 second = blocker < u_capacity ? b_blockers[2u * blocker + 1u] : vec4(0.0);
    if (blocker >= u_capacity || !(second.z > u_zRange.x && second.z < u_zRange.y)) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        return;
    }
    vec2 corner = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
    vec2 position = first.xy + corner.x * first.zw + corner.y * second.xy;
    gl_Position = u_mvp * vec4(position, second.z, 1.0);
}
)GLSL";

constexpr const char* kBlockerFragment = R"GLSL(
#version 430 core
void main() {}
)GLSL";

GLuint compileStage(GLenum type, const char* source) {
    const GLuint shader = glCreateShader(type);
    if (!shader) return 0;
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    return shader;
}

}

GLuint GpuOverdrawPass::submitBlockerProgram() {
    const auto vertex = compileStage(GL_VERTEX_SHADER, kBlockerVertex);
    const auto fragment = compileStage(GL_FRAGMENT_SHADER, kBlockerFragment);
    const auto program = vertex && fragment ? glCreateProgram() : 0u;
    if (program) {
        glAttachShader(program, vertex);
        glAttachShader(program, fragment);
        glLinkProgram(program);
    }

    if (vertex) glDeleteShader(vertex);
    if (fragment) glDeleteShader(fragment);
    return program;
}

bool GpuOverdrawPass::checkBlockerProgram(GLuint program) {
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        std::array<GLchar, 1024> error{};
        glGetProgramInfoLog(program, static_cast<GLsizei>(error.size() - 1), nullptr, error.data());
        log::error("GPU depth pre-pass link failed: {}", error.data());
    }
    return linked != GL_FALSE;
}

namespace {

bool normalBlend(const ccBlendFunc& blend) {

    return blend.dst == GL_ONE_MINUS_SRC_ALPHA && (blend.src == GL_ONE || blend.src == GL_SRC_ALPHA);
}

bool packTightHullForSprite(const TightHull& hull, const TexelRect& area, int texW, int texH,
                            const float uv[8], std::array<uint32_t, 4>& outWords, uint8_t& outQuads) {
    if (hull.count < 3 || hull.count > 8) return false;
    const float duX = uv[2] - uv[0], duY = uv[3] - uv[1];
    const float dvX = uv[6] - uv[0], dvY = uv[7] - uv[1];
    const bool upright = duY == 0.0f && dvX == 0.0f && duX != 0.0f && dvY != 0.0f;
    const bool turned = duX == 0.0f && dvY == 0.0f && duY != 0.0f && dvX != 0.0f;
    if (!upright && !turned) return false;
    if (std::abs(uv[4] - (uv[2] + dvX)) > 1e-4f || std::abs(uv[5] - (uv[3] + dvY)) > 1e-4f) return false;

    const float aw = static_cast<float>(area.x1 - area.x0);
    const float ah = static_cast<float>(area.y1 - area.y0);
    const float invW = 1.0f / static_cast<float>(texW);
    const float invH = 1.0f / static_cast<float>(texH);

    struct QPt { uint8_t a, b; };
    std::array<QPt, 8> qpts{};
    size_t n = 0;
    for (uint8_t k = 0; k < hull.count; ++k) {
        const float u = (static_cast<float>(area.x0) + hull.pts[k][0] * aw) * invW;
        const float v = (static_cast<float>(area.y0) + hull.pts[k][1] * ah) * invH;
        const float a = std::clamp(upright ? (u - uv[0]) / duX : (v - uv[1]) / duY, 0.0f, 1.0f);
        const float b = std::clamp(upright ? (v - uv[1]) / dvY : (u - uv[0]) / dvX, 0.0f, 1.0f);
        const QPt qp{
            static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(a * 255.0f)), 0, 255)),
            static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(b * 255.0f)), 0, 255))
        };
        if (n == 0 || qp.a != qpts[n - 1].a || qp.b != qpts[n - 1].b) qpts[n++] = qp;
    }
    while (n > 1 && qpts[n - 1].a == qpts[0].a && qpts[n - 1].b == qpts[0].b) --n;
    if (n < 3) return false;

    int64_t area2 = 0;
    for (size_t i = 0; i < n; ++i) {
        const auto& p = qpts[i];
        const auto& q = qpts[(i + 1) % n];
        area2 += static_cast<int64_t>(p.a) * q.b - static_cast<int64_t>(q.a) * p.b;
    }
    if (area2 == 0) return false;
    if (area2 < 0) std::reverse(qpts.begin(), qpts.begin() + static_cast<ptrdiff_t>(n));

    std::array<QPt, 8> clean{};
    size_t m = 0;
    for (size_t i = 0; i < n; ++i) {
        const auto& prev = qpts[(i + n - 1) % n];
        const auto& cur = qpts[i];
        const auto& next = qpts[(i + 1) % n];
        const int64_t cr = static_cast<int64_t>(cur.a - prev.a) * (next.b - cur.b) -
                           static_cast<int64_t>(cur.b - prev.b) * (next.a - cur.a);
        if (cr < 0) return false;
        if (cr > 0) clean[m++] = cur;
    }
    if (m < 3 || m > 8) return false;

    const auto packPair = [](QPt p0, QPt p1) -> uint32_t {
        return static_cast<uint32_t>(p0.a) |
               (static_cast<uint32_t>(p0.b) << 8u) |
               (static_cast<uint32_t>(p1.a) << 16u) |
               (static_cast<uint32_t>(p1.b) << 24u);
    };
    outWords = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
    if (m <= 4) {
        outQuads = 1u;
        outWords[0] = packPair(clean[0], clean[1]);
        outWords[1] = packPair(clean[2], m == 3 ? clean[2] : clean[3]);
    } else if (m <= 6) {
        outQuads = 2u;
        outWords[0] = packPair(clean[0], clean[1]);
        outWords[1] = packPair(clean[2], clean[3]);
        outWords[2] = packPair(clean[4], m == 5 ? clean[0] : clean[5]);
    } else {
        outQuads = 3u;
        outWords[0] = packPair(clean[0], clean[1]);
        outWords[1] = packPair(clean[2], clean[3]);
        outWords[2] = packPair(clean[4], clean[5]);
        outWords[3] = packPair(clean[6], m == 7 ? clean[0] : clean[7]);
    }
    if (outWords[0] == 0xffffffffu) return false;
    if (outQuads >= 2u && outWords[2] == 0xffffffffu) return false;
    if (outQuads >= 3u && outWords[3] == 0xffffffffu) return false;
    return true;
}

std::optional<TexelRect> spriteTexels(const float* uv, int width, int height) {
    const float uMin = std::min({uv[0], uv[2], uv[4], uv[6]});
    const float uMax = std::max({uv[0], uv[2], uv[4], uv[6]});
    const float vMin = std::min({uv[1], uv[3], uv[5], uv[7]});
    const float vMax = std::max({uv[1], uv[3], uv[5], uv[7]});
    if (!(uMin >= 0.0f && vMin >= 0.0f && uMax <= 1.0f && vMax <= 1.0f)) return std::nullopt;
    const TexelRect rect{
        std::clamp(static_cast<int>(std::floor(uMin * width)), 0, width),
        std::clamp(static_cast<int>(std::floor(vMin * height)), 0, height),
        std::clamp(static_cast<int>(std::ceil(uMax * width)), 0, width),
        std::clamp(static_cast<int>(std::ceil(vMax * height)), 0, height),
    };
    if (rect.x1 - rect.x0 < 5 || rect.y1 - rect.y0 < 5) return std::nullopt;
    return rect;
}

kmMat4 currentMvp() {
    kmMat4 projection{}, modelView{}, mvp{};
    kmGLGetMatrix(KM_GL_PROJECTION, &projection);
    kmGLGetMatrix(KM_GL_MODELVIEW, &modelView);

    kmMat4Multiply(&mvp, &projection, &modelView);
    return mvp;
}

float occlusionZ(uint32_t order, uint32_t blocker) {
    return -1024.0f + static_cast<float>(2u * order + 2u - blocker) * (1.0f / 2048.0f);
}

int depthRowSign(const float* m) {
    if (m[2] != 0.0f || m[6] != 0.0f || m[14] != 0.0f || m[3] != 0.0f || m[7] != 0.0f || m[11] != 0.0f ||
        m[15] != 1.0f) return 0;
    if (m[10] == -1.0f / 1024.0f) return 1;
    if (m[10] == 1.0f / 1024.0f) return -1;
    return 0;
}

float pixelsPerUnit(const float* m, float viewportWidth, float viewportHeight) {
    return std::min(std::hypot(m[0] * viewportWidth, m[1] * viewportHeight),
                    std::hypot(m[4] * viewportWidth, m[5] * viewportHeight)) * 0.5f;
}

bool visibleInScene(CCNode* node) {
    const auto* scene = CCDirector::get()->getRunningScene();
    for (; node; node = node->getParent()) {
        if (!node->isVisible()) return false;
        if (node == scene) return true;
    }
    return false;
}

}

void logEmptyAlphaAudit(std::span<const GpuSprite> sprites, std::span<const NodeBatchGroup> groups) {
    const auto started = std::chrono::steady_clock::now();
    auto& analysis = TextureAlphaAnalysis::shared();
    TextureAlphaAnalysis::Stats alphaStats;

    std::array<long long, 3> total{}, trimmable{};
    size_t measured = 0, overTenPercent = 0;
    for (const auto& group : groups) {
        if (!group.spriteCount || !group.textureId || !group.targetBatch) continue;
        auto* source = group.targetBatch->getTexture();
        if (!source || source->getName() != group.textureId) continue;
        auto* texture = analysis.texture(source, alphaStats);
        if (!texture) continue;
        const size_t kind = normalBlend(group.blend) ? 1 : 2;
        for (uint32_t i = group.spriteOffset; i < group.spriteOffset + group.spriteCount; ++i) {
            const auto texels = spriteTexels(sprites[i].uv, texture->width(), texture->height());
            const auto* alpha = texels ? texture->rect(*texels, alphaStats) : nullptr;
            if (!alpha) continue;

            TexelRect kept;
            if (!alpha->content.empty()) {
                kept = {std::max(alpha->content.x0 - 1, texels->x0), std::max(alpha->content.y0 - 1, texels->y0),
                        std::min(alpha->content.x1 + 1, texels->x1), std::min(alpha->content.y1 + 1, texels->y1)};
            }
            const long long area = texels->area(), cut = area - kept.area();
            ++measured;
            overTenPercent += cut * 10 >= area;
            for (const size_t slot : {size_t{0}, kind}) {
                total[slot] += area;
                trimmable[slot] += cut;
            }
        }
    }
    analysis.releasePixels();
    const auto percent = [&](size_t slot) {
        return total[slot] ? 100.0 * static_cast<double>(trimmable[slot]) / static_cast<double>(total[slot]) : 0.0;
    };
    log::info("GPU empty-alpha trim audit: sprites={}, trimmable={:.3f}% (normal blend {:.3f}%, other blends {:.3f}%), "
              "spritesOver10pct={}, textures={}, readbacks={}, rects={}, cachedRects={}, auditMs={:.1f}",
              measured, percent(0), percent(1), percent(2), overTenPercent, alphaStats.textures, alphaStats.readbacks,
              alphaStats.analyzedRects, alphaStats.cachedRects,
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
}

bool GpuOverdrawPass::available(GLint storageBindings, GLint computeStorageBlocks) {

    return storageBindings > static_cast<GLint>(kBlockerBinding) && computeStorageBlocks >= 15 &&
        glDrawArraysIndirect && glGenVertexArrays && !Mod::get()->getLaunchFlag("depth-occlusion-off");
}

std::generator<float> GpuOverdrawPass::prepare(std::span<const GpuSprite> sprites,
                                               std::span<const NodeBatchGroup> groups, const CCNode* uiLayer,
                                               bool buildTightHulls,
                                               std::span<const std::array<uint32_t, 2>> skipTightRanges) {
    reset();
    const auto started = std::chrono::steady_clock::now();
    standardProgram_ = CCShaderCache::sharedShaderCache()->programForKey(kCCShader_PositionTextureColor);
    if (!standardProgram_ || sprites.empty()) co_return;
    groups_.assign(groups.size(), {});

    auto& analysis = TextureAlphaAnalysis::shared();
    TextureAlphaAnalysis::Stats alphaStats;
    std::vector<uint32_t> spriteBlockerRefs(sprites.size(), 0u);
    std::vector<std::array<float, 4>> frameRectTable;
    std::vector<std::array<uint32_t, 4>> tightWords;
    std::vector<uint8_t> spriteQuads;
    std::vector<uint8_t> skipTight;
    if (buildTightHulls) {
        tightWords.assign(sprites.size(), {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu});
        spriteQuads.assign(sprites.size(), 1u);
        if (!skipTightRanges.empty()) {
            skipTight.assign(sprites.size(), 0u);
            for (const auto& r : skipTightRanges) {
                const uint32_t end = std::min<uint32_t>(r[1], static_cast<uint32_t>(sprites.size()));
                for (uint32_t i = r[0]; i < end; ++i) skipTight[i] = 1u;
            }
        }
    }
    double tightAreaSum = 0.0;
    size_t tightAreaCount = 0;

    struct Sheet {
        CCTexture2D* source;
        std::vector<size_t> batches;
    };
    std::vector<Sheet> sheets;
    for (size_t index = 0; index < groups.size(); ++index) {
        const auto& group = groups[index];
        groups_[index].uiBatch = uiLayer && group.targetBatch->getParent() == uiLayer;
        if (!group.spriteCount || !group.textureId) continue;
        const bool normalBlocking = normalBlend(group.blend) &&
            group.targetBatch->getShaderProgram() == standardProgram_;
        if (!normalBlocking && !buildTightHulls) continue;
        auto* source = group.targetBatch->getTexture();
        if (!source || source->getName() != group.textureId) continue;
        auto sheet = std::ranges::find(sheets, source, &Sheet::source);
        if (sheet == sheets.end()) sheets.push_back({source, {index}});
        else sheet->batches.push_back(index);
    }

    constexpr uint32_t kCollapseCornerFlags = (1u << 25u) | (1u << 26u) | (1u << 27u) | (1u << 28u);
    std::vector<uint32_t> frameIds(sprites.size());
    co_yield 0.01f;
    for (size_t n = 0; n < sheets.size(); ++n) {
        const auto& sheet = sheets[n];
        auto* source = groups[sheet.batches.front()].targetBatch->getTexture();
        if (source != sheet.source || source->getName() != groups[sheet.batches.front()].textureId) continue;
        auto* texture = analysis.texture(source, alphaStats);
        if (!texture) continue;
        const int width = texture->width(), height = texture->height();
        struct Frame {
            std::array<float, 8> uv;
            uint32_t id = 0;
            bool valid = false;
        };
        std::array<Frame, 256> frames{};
        std::unordered_map<TexelRect, uint32_t, TextureAlphaAnalysis::Texture::RectHash> ids;
        std::vector<TexelRect> areas;
        uint32_t last = 0;
        size_t lookups = 0;
        for (auto index : sheet.batches) {
            const auto& group = groups[index];
            for (uint32_t i = group.spriteOffset; i < group.spriteOffset + group.spriteCount; ++i) {
                const auto& uv = sprites[i].uv;
                uint32_t u, v;
                std::memcpy(&u, uv, sizeof(u));
                std::memcpy(&v, uv + 1, sizeof(v));
                auto& frame = frames[(u * 2654435761u + v * 2246822519u) >> 24];
                if (!frame.valid || std::memcmp(uv, frame.uv.data(), sizeof(uv)) != 0) {
                    std::memcpy(frame.uv.data(), uv, sizeof(uv));
                    frame.valid = true;
                    frame.id = 0;
                    if (const auto area = spriteTexels(uv, width, height)) {
                        auto [it, inserted] = ids.try_emplace(*area, static_cast<uint32_t>(areas.size() + 1));
                        if (inserted) areas.push_back(*area);
                        frame.id = it->second;
                    }
                }
                if (frame.id && frame.id != last) ++lookups;
                frameIds[i] = last = frame.id;
            }
        }

        alphaStats.cachedRects += lookups - areas.size();
        auto summaries = texture->analyzeFrames(areas, alphaStats);
        std::vector<TightHull> tightHulls;
        if (buildTightHulls) tightHulls = texture->analyzeTightHulls(areas, alphaStats);
        analysis.releasePixels();
        co_yield 0.01f + 0.99f * (static_cast<float>(n) + 0.8f) / sheets.size();

        std::vector<uint32_t> frameBlockerRef(areas.size() + 1, 0u);
        for (size_t i = 0; i < summaries.size(); ++i) {
            const auto& op = summaries[i].opaque;
            const float x0 = op.x0 + kTexelInset, y0 = op.y0 + kTexelInset;
            const float x1 = op.x1 - kTexelInset, y1 = op.y1 - kTexelInset;
            if (op.empty() || x1 - x0 < kMinInteriorTexels || y1 - y0 < kMinInteriorTexels) continue;
            const uint32_t tableOffset = static_cast<uint32_t>(frameRectTable.size());
            frameRectTable.push_back({x0 / width, y0 / height, x1 / width, y1 / height});
            frameBlockerRef[i + 1] = (tableOffset << 3u) | 1u;
        }
        for (auto index : sheet.batches) {
            const auto& group = groups[index];
            const bool normalBlocking = normalBlend(group.blend) &&
                group.targetBatch->getShaderProgram() == standardProgram_;
            size_t groupBlockers = 0;
            for (uint32_t i = group.spriteOffset; i < group.spriteOffset + group.spriteCount; ++i) {
                const uint32_t fid = frameIds[i];
                if (!fid) continue;
                if (normalBlocking) {
                    const uint32_t ref = frameBlockerRef[fid];
                    if (ref != 0u) {
                        spriteBlockerRefs[i] = ref;
                        ++groupBlockers;
                    }
                }
                if (buildTightHulls) {
                    const auto& hull = tightHulls[fid - 1];
                    const auto& sp = sprites[i];
                    const bool skip = (!skipTight.empty() && skipTight[i]) ||
                        (sp.flags & kCollapseCornerFlags) != 0u ||
                        sp.radius == -10.0f || sp.radius == -12.0f;
                    if (!skip && hull.count >= 3) {
                        std::array<uint32_t, 4> packed{};
                        uint8_t quads = 1u;
                        if (packTightHullForSprite(hull, areas[fid - 1], width, height, sp.uv, packed, quads)) {
                            tightWords[i] = packed;
                            spriteQuads[i] = quads;
                            ++stats_.tightHullSprites;
                            stats_.tightHullExtraQuads += quads - 1u;
                            tightAreaSum += hull.areaRatio;
                            ++tightAreaCount;
                        }
                    }
                }
            }
            if (groupBlockers != 0) {
                groups_[index].mayBlock = true;
                ++stats_.eligibleGroups;
                stats_.blockerSprites += groupBlockers;
            }
        }
        co_yield 0.01f + 0.99f * static_cast<float>(n + 1) / sheets.size();
    }
    stats_.uniqueBlockerRects = frameRectTable.size();
    stats_.analyzedTextures = alphaStats.readbacks;
    stats_.analyzedRects = alphaStats.analyzedRects;
    stats_.cachedRects = alphaStats.cachedRects;
    if (tightAreaCount) stats_.tightHullMeanArea = tightAreaSum / static_cast<double>(tightAreaCount);
    stats_.analysisMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();

    const bool useTight = buildTightHulls && stats_.tightHullSprites != 0;
    if (!stats_.blockerSprites && !useTight) co_return;

    const uint32_t spriteCount = static_cast<uint32_t>(sprites.size());
    const uint32_t refVec4s = (spriteCount + 3u) / 4u;
    blockerRectBase_ = refVec4s;
    const size_t tableVec4s = frameRectTable.size();
    size_t totalVec4s = static_cast<size_t>(blockerRectBase_) + tableVec4s;

    if (useTight) {
        spriteQuadOffsets_.resize(sprites.size() + 1);
        uint32_t running = 0;
        for (size_t i = 0; i < sprites.size(); ++i) {
            spriteQuadOffsets_[i] = running;
            running += spriteQuads[i];
        }
        spriteQuadOffsets_[sprites.size()] = running;
        totalPromotedQuads_ = running;
        tightHullOffset_ = static_cast<uint32_t>(totalVec4s);
        quadOffsetBase_ = tightHullOffset_ + spriteCount;
        totalVec4s = static_cast<size_t>(quadOffsetBase_) + refVec4s;
    }

    std::vector<std::array<uint32_t, 4>> packedBuf(totalVec4s, {0u, 0u, 0u, 0u});
    for (size_t i = 0; i < sprites.size(); ++i) {
        packedBuf[i >> 2u][i & 3u] = spriteBlockerRefs[i];
    }
    if (!frameRectTable.empty()) {
        std::memcpy(packedBuf.data() + blockerRectBase_, frameRectTable.data(),
                    frameRectTable.size() * sizeof(frameRectTable.front()));
    }
    if (useTight) {
        std::memcpy(packedBuf.data() + tightHullOffset_, tightWords.data(),
                    tightWords.size() * sizeof(tightWords.front()));
        for (size_t i = 0; i < sprites.size(); ++i) {
            packedBuf[quadOffsetBase_ + (i >> 2u)][i & 3u] = spriteQuadOffsets_[i];
        }
    }
    rectBuffer_ = ComputeBackend::createBuffer();
    ComputeBackend::bindUpload(rectBuffer_);
    ComputeBackend::upload(packedBuf.size() * sizeof(packedBuf.front()), packedBuf.data(), BufferUsage::Static);
    ComputeBackend::bindUpload({});

    if (!stats_.blockerSprites) co_return;

    capacity_ = static_cast<uint32_t>(stats_.blockerSprites);
    blockerBuffer_ = ComputeBackend::createBuffer();
    ComputeBackend::bindUpload(blockerBuffer_);

    ComputeBackend::resize(kHeaderBytes + static_cast<size_t>(capacity_) * 32, BufferUsage::DeviceCopy);
    constexpr std::array<uint32_t, 4> command{4u, 0u, 0u, 0u};
    ComputeBackend::uploadSubData(0, sizeof(command), command.data());
    ComputeBackend::bindUpload({});

    if (ComputeBackend::capabilities().supportsPersistentMap) {
        constexpr auto bytes = std::tuple_size_v<decltype(coverageSamples_)> * kHeaderBytes;
        coverageBuffer_ = ComputeBackend::createBuffer();
        ComputeBackend::storeCopy(coverageBuffer_, bytes, nullptr, BufferUsage::PersistentRead);
        coverageHeaders_ = static_cast<const uint32_t*>(ComputeBackend::mapPersistent(coverageBuffer_, bytes));
    }

    GLint depthFunc = GL_LESS;
    glGetIntegerv(GL_DEPTH_FUNC, &depthFunc);
    native_.depthFunc = static_cast<GLenum>(depthFunc);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &native_.depthMask);
    glGetFloatv(GL_DEPTH_CLEAR_VALUE, &native_.clearDepth);
    GLint previousVao = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousVao);
    glGenVertexArrays(1, &emptyVao_);
    glBindVertexArray(static_cast<GLuint>(previousVao));
}

void GpuOverdrawPass::enable(GLuint program) {
    program_ = program;
    mvpLoc_ = glGetUniformLocation(program_, "u_mvp");
    capacityLoc_ = glGetUniformLocation(program_, "u_capacity");
    zRangeLoc_ = glGetUniformLocation(program_, "u_zRange");
    enabled_ = true;
}

void GpuOverdrawPass::reset() {
    releaseTargetDepth();
    ComputeBackend::destroyBuffer(rectBuffer_);
    for (auto& sample : coverageSamples_) {
        ComputeBackend::destroyFence(sample.fence);
    }
    if (coverageBuffer_) {
        if (coverageHeaders_) ComputeBackend::unmap(coverageBuffer_);
        ComputeBackend::destroyBuffer(coverageBuffer_);
    }
    ComputeBackend::destroyBuffer(blockerBuffer_);
    if (emptyVao_) glDeleteVertexArrays(1, &emptyVao_);
    *this = GpuOverdrawPass{};
}

GpuOverdrawPass::Routing GpuOverdrawPass::liveRouting() {

    Routing routing;
    auto* play = PlayLayer::get();
    auto* shader = play ? play->m_shaderLayer : nullptr;
    if (!shader || !shader->getParent() || !shader->m_state.m_usesShaders || !shader->m_renderTexture) return routing;
    routing.active = true;
    routing.innerFramebuffer = static_cast<GLint>(shader->m_renderTexture->m_uFBO);
    if (auto* texture = shader->m_renderTexture->m_pTexture) {
        routing.innerTexture = texture->getName();
        routing.scaled = reducedShaderStorage(*shader->m_renderTexture, routing.innerWidth, routing.innerHeight);
        if (!routing.scaled) {
            routing.innerWidth = static_cast<int>(texture->getPixelsWide());
            routing.innerHeight = static_cast<int>(texture->getPixelsHigh());
        }
    }
    const auto& state = shader->m_state;
    const int first = state.m_minBlendingLayer;
    const int last = state.m_maxBlendingLayer;
    routing.uiInside = first <= 14 && last >= 14;

    routing.minZOrder = state.m_noPlayerParticles && first == 8 ? 40 : play->minZOrderForShaderZ(first);
    routing.maxZOrder = state.m_noPlayerParticles && last == 8 ? 60 : play->maxZOrderForShaderZ(last);
    return routing;
}

void GpuOverdrawPass::beginFrame(std::span<const NodeBatchGroup> groups, float viewportWidth, float viewportHeight,
                                 const float* precomputedMvp, bool allowLowCoverageProbe) {
    if (!enabled_) return;
    ++frameNumber_;

    for (const auto& group : groups_) {
        if (group.pendingBlockers && segments_[group.segment].depth) frameUnsafe_ = true;
    }
    stats_.unsafeFrames += frameUnsafe_;
    frameUnsafe_ = false;
    older_.swap(previous_);
    previous_.swap(drawn_);
    drawn_.clear();
    olderSameMatrix_.swap(previousSameMatrix_);
    previousSameMatrix_.swap(drawnSameMatrix_);
    drawnSameMatrix_.clear();
    olderFramebuffer_.swap(previousFramebuffer_);
    previousFramebuffer_.swap(drawnFramebuffer_);
    drawnFramebuffer_.clear();
    olderRouting_ = previousRouting_;
    previousRouting_ = routing_;
    routing_ = liveRouting();
    if (frameMinPixelsPerUnit_ < std::numeric_limits<float>::infinity()) lastMinPixelsPerUnit_ = frameMinPixelsPerUnit_;
    frameMinPixelsPerUnit_ = std::numeric_limits<float>::infinity();
    lastDrawnRank_ = -1;
    runFramebuffer_ = -1;
    segments_.clear();

    viewportWidth_ = viewportWidth;
    viewportHeight_ = viewportHeight;
    if (coverageHeaders_) readCoverage();
    kmMat4 localMvp{};
    const float* mvpMat = precomputedMvp;
    if (!mvpMat) {
        localMvp = currentMvp();
        mvpMat = localMvp.mat;
    }

    const float viewScale = pixelsPerUnit(mvpMat, viewportWidth, viewportHeight);
    const float scale = std::min(viewScale, lastMinPixelsPerUnit_);

    const bool sameRouting = routing_ == previousRouting_ && previousRouting_ == olderRouting_;
    if (!sameRouting) ++stats_.routingChanges;

    frameActive_ = std::isfinite(scale) && scale > 0.0f && sameRouting &&
        !previous_.empty() && previous_ == older_ && previousSameMatrix_ == olderSameMatrix_ &&
        previousFramebuffer_ == olderFramebuffer_;
    for (auto& group : groups_) {
        group.rank = -1;
        group.segment = 0;
        group.frameBlocks = group.pendingBlockers = false;
    }
    if (frameActive_) {
        marginScale_ = scale;

        viewArea_ = static_cast<double>(viewportWidth) * viewportHeight / (viewScale * viewScale);
    }

    if (frameActive_ && coverageHeaders_ && coverage_ < kMinBlockerCoverage &&
        (!allowLowCoverageProbe || frameNumber_ % kCoverageProbeFrames != 0)) {
        frameActive_ = false;
        ++stats_.lowCoverageFrames;
    }
    if (frameActive_) {
        margins_[0] = kEdgeMarginPixels / scale;
        margins_[1] = kMinBlockerPixels / scale;
        margins_[2] = viewArea_ > 0.0 ? static_cast<float>(1.0 / viewArea_) : 0.0f;
        uint32_t total = 0;
        for (size_t rank = 0; rank < previous_.size(); ++rank) {
            const auto index = previous_[rank];
            auto& state = groups_[index];
            const auto& group = groups[index];
            const GLint framebuffer = previousFramebuffer_[rank];

            const int zOrder = group.targetBatch->getZOrder();
            const bool inner = state.uiBatch ? routing_.uiInside :
                routing_.active && zOrder >= routing_.minZOrder && zOrder <= routing_.maxZOrder;
            if (state.rank >= 0 || inner != (routing_.active && framebuffer == routing_.innerFramebuffer)) {

                frameActive_ = false;
                break;
            }

            if (segments_.empty() || segments_.back().framebuffer != framebuffer) {
                segments_.push_back({framebuffer, total, total});
            }
            state.rank = static_cast<int32_t>(rank);
            state.segment = static_cast<uint32_t>(segments_.size() - 1);
            state.depthBase = total;
            total += group.spriteCount;
            segments_.back().endOrder = total;
            state.frameBlocks = state.mayBlock && previousSameMatrix_[rank] && visibleInScene(group.targetBatch);
        }
    }
    if (!frameActive_) segments_.clear();
    ++(frameActive_ ? stats_.activeFrames : stats_.inactiveFrames);
}

bool GpuOverdrawPass::compactDepthOrders(std::span<const NodeBatchGroup> groups) {
    uint32_t total = 0;
    for (auto& pass : segments_) pass.endOrder = 0;
    for (auto index : previous_) {
        auto& state = groups_[index];
        auto& pass = segments_[state.segment];
        if (!pass.endOrder) pass.firstOrder = total;
        state.depthBase = total;
        const auto count = groups[index].orderedChunkCount;
        if (count > (kMaxDepthOrders - total) / kChunkSize) {
            frameActive_ = false;
            --stats_.activeFrames;
            ++stats_.inactiveFrames;
            return false;
        }
        total += count * kChunkSize;
        pass.endOrder = total;
    }
    return true;
}

void GpuOverdrawPass::appendChunkTable(std::span<const NodeBatchGroup> groups, std::span<const OrderedChunk> chunks,
                                      std::vector<OrderedChunk>& upload) {
    upload.assign(chunks.begin(), chunks.end());
    const bool compact = segments_.back().endOrder > kMaxDepthOrders;
    if (compact && !compactDepthOrders(groups)) return;
    upload.resize(chunks.size() * 2, OrderedChunk{0u, 0u});
    for (auto& seg : segments_) seg.hasPossibleBlocker = false;
    cachedFrameBlocks_.resize(groups.size());
    for (size_t i = 0; i < groups.size(); ++i) {
        auto& state = groups_[i];
        const auto& group = groups[i];
        cachedFrameBlocks_[i] = state.frameBlocks ? 1u : 0u;
        if (state.rank < 0 || group.nativeOnly) continue;
        state.pendingBlockers = state.frameBlocks && group.orderedChunkCount != 0;
        if (state.pendingBlockers) segments_[state.segment].hasPossibleBlocker = true;
        const OrderedChunk entry{state.depthBase - group.spriteOffset,
                                 kOrderedDepth | (state.frameBlocks ? kMayBlock : 0u)};
        const auto first = chunks.size() + group.firstOrderedChunk;
        if (compact) {
            for (uint32_t c = 0; c < group.orderedChunkCount; ++c) {
                const auto start = chunks[group.firstOrderedChunk + c].first & ~kChunkFlagMask;
                upload[first + c] = {state.depthBase + c * kChunkSize - start, entry.endOrVertexCount};
            }
        } else {
            std::fill_n(upload.begin() + first, group.orderedChunkCount, entry);
        }
    }
    cachedBlockersValid_ = true;
    cachedFrameActive_ = frameActive_;
    cachedRouting_ = routing_;
    cachedMarginScale_ = marginScale_;
    cachedMargins_[0] = margins_[0];
    cachedMargins_[1] = margins_[1];
    cachedMargins_[2] = margins_[2];
    cachedOrder_ = previous_;
    cachedSameMatrix_ = previousSameMatrix_;
    cachedFramebuffer_ = previousFramebuffer_;
}

void GpuOverdrawPass::recordInactiveDispatch() {
    if (!enabled_) return;
    cachedBlockersValid_ = true;
    cachedFrameActive_ = false;
}

bool GpuOverdrawPass::canReuseBlockers() const {
    if (!enabled_) return true;
    if (!cachedBlockersValid_ || frameActive_ != cachedFrameActive_) return false;
    if (!frameActive_) return true;
    if (routing_ != cachedRouting_) return false;

    if (!(cachedMarginScale_ > 0.0f && cachedMarginScale_ <= marginScale_ &&
          cachedMarginScale_ >= marginScale_ * kScaleTolerance)) {
        return false;
    }
    if (previous_ != cachedOrder_ || previousSameMatrix_ != cachedSameMatrix_ ||
        previousFramebuffer_ != cachedFramebuffer_ || cachedFrameBlocks_.size() != groups_.size()) {
        return false;
    }
    for (size_t i = 0; i < groups_.size(); ++i) {
        if ((groups_[i].frameBlocks ? 1u : 0u) != cachedFrameBlocks_[i]) return false;
    }
    return true;
}

void GpuOverdrawPass::reuseBlockers(std::span<const NodeBatchGroup> groups) {
    if (!enabled_ || !frameActive_) return;
    if (segments_.back().endOrder > kMaxDepthOrders && !compactDepthOrders(groups)) return;
    marginScale_ = cachedMarginScale_;
    margins_[0] = cachedMargins_[0];
    margins_[1] = cachedMargins_[1];
    margins_[2] = cachedMargins_[2];
    for (auto& seg : segments_) seg.hasPossibleBlocker = false;
    for (size_t i = 0; i < groups.size(); ++i) {
        auto& state = groups_[i];
        const auto& group = groups[i];
        if (state.rank < 0 || group.nativeOnly) continue;
        state.pendingBlockers = state.frameBlocks && group.orderedChunkCount != 0;
        if (state.pendingBlockers) segments_[state.segment].hasPossibleBlocker = true;
    }
}

void GpuOverdrawPass::bindCompute(GLint capacityLoc, GLint rectBaseLoc, GLint marginsLoc, bool table) {
    if (!enabled_) return;
    glUniform1ui(capacityLoc, capacity_);
    if (rectBaseLoc >= 0) glUniform1ui(rectBaseLoc, blockerRectBase_);
    glUniform3f(marginsLoc, margins_[0], margins_[1], margins_[2]);
    ComputeBackend::bindStorageBuffer(kRectBinding, rectBuffer_);
    ComputeBackend::bindStorageBuffer(kBlockerBinding, blockerBuffer_);
    if (table) {

        constexpr std::array<uint32_t, 4> header{};
        ComputeBackend::bindUpload(blockerBuffer_);
        ComputeBackend::uploadSubData(4, sizeof(header), header.data());
    }
}

void GpuOverdrawPass::bindTightHulls(GLint tightOffsetLoc, GLint quadOffsetLoc) {
    if (tightOffsetLoc < 0) return;
    glUniform1ui(tightOffsetLoc, tightHullOffset_);
    if (quadOffsetLoc >= 0) glUniform1ui(quadOffsetLoc, quadOffsetBase_);
    if (tightHullOffset_ != UINT32_MAX && !enabled_) {
        ComputeBackend::bindStorageBuffer(kRectBinding, rectBuffer_);
    }
}

void GpuOverdrawPass::afterDispatch(bool table) {
    if (!enabled_ || !table || !coverageHeaders_) return;

    if (coverage_ >= kMinBlockerCoverage && frameNumber_ - coverageFrame_ < kCoverageSampleFrames) return;
    const auto slot = frameNumber_ % coverageSamples_.size();
    auto& sample = coverageSamples_[slot];
    if (sample.fence) return;
    ComputeBackend::copy(blockerBuffer_, coverageBuffer_, kHeaderBytes, slot * kHeaderBytes);
    sample.fence = ComputeBackend::fence();
    sample.frame = frameNumber_;
    sample.viewArea = viewArea_;
}

void GpuOverdrawPass::readCoverage() {
    const auto previous = coverageFrame_;
    for (size_t slot = 0; slot < coverageSamples_.size(); ++slot) {
        auto& sample = coverageSamples_[slot];
        if (!sample.fence) continue;
        const auto status = ComputeBackend::wait(sample.fence);
        if (status == FenceStatus::Pending) continue;
        ComputeBackend::destroyFence(sample.fence);
        if (status == FenceStatus::Failed || sample.frame <= coverageFrame_) continue;
        const auto* header = coverageHeaders_ + slot * (kHeaderBytes / 4);
        coverageFrame_ = sample.frame;
        coverage_ = static_cast<double>(header[4]) / kCoverageUnits;
    }
    if (previous == coverageFrame_) return;
    stats_.coverageSum += coverage_;
    ++stats_.coverageSamples;
}

void GpuOverdrawPass::unbindCompute() {
    if (!enabled_) return;
    ComputeBackend::bindStorageBuffer(kRectBinding, {});
    ComputeBackend::bindStorageBuffer(kBlockerBinding, {});
}

bool GpuOverdrawPass::beginGroupDraw(size_t group, const CCGLProgram* program, GLuint restoreVao,
                                     const float* precomputedMvp, bool skipDepthEnable) {
    if (!enabled_) return false;
    kmMat4 localMvp{};
    const float* mvpMat = precomputedMvp;
    if (!mvpMat) {
        localMvp = currentMvp();
        mvpMat = localMvp.mat;
    }

    const auto framebuffer = static_cast<GLint>(particleDrawFramebuffer());

    if (framebuffer != runFramebuffer_) {
        runFramebuffer_ = framebuffer;
        std::memcpy(runMvp_, mvpMat, sizeof(runMvp_));
    }
    drawn_.push_back(static_cast<uint32_t>(group));
    drawnSameMatrix_.push_back(std::memcmp(mvpMat, runMvp_, sizeof(runMvp_)) == 0);
    drawnFramebuffer_.push_back(framebuffer);
    auto& state = groups_[group];
    if (state.pendingBlockers) {

        const auto& segment = segments_[state.segment];
        if (segment.depth && (framebuffer != segment.framebuffer || program != standardProgram_ ||
                              std::memcmp(mvpMat, segment.mvp, sizeof(segment.mvp)) != 0)) {
            frameUnsafe_ = true;
        }
        state.pendingBlockers = false;
    }
    if (!frameActive_ || state.rank < 0) {
        ++stats_.untestedDraws;
        return false;
    }
    auto& segment = segments_[state.segment];
    if (program != standardProgram_ || state.rank <= lastDrawnRank_ || framebuffer != segment.framebuffer) {

        ++(framebuffer != segment.framebuffer ? stats_.targetChanges : stats_.orderChanges);
        frameActive_ = false;
        ++stats_.untestedDraws;
        return false;
    }
    lastDrawnRank_ = state.rank;
    if (!segment.started) {
        segment.started = true;
        std::memcpy(segment.mvp, mvpMat, sizeof(segment.mvp));

        const int sign = depthRowSign(mvpMat);
        segment.flipped = sign < 0;
        const auto& info = passInfo(framebuffer);
        segment.scissor = info.scissor;

        const bool inner = routing_.active && framebuffer == routing_.innerFramebuffer && framebuffer != 0;
        const bool hasDepth = inner ? sign != 0 && ensureTargetDepth(framebuffer) : info.depthBits > 0;
        const float scale = pixelsPerUnit(mvpMat, static_cast<float>(info.viewport[2]), static_cast<float>(info.viewport[3]));
        const bool usable = hasDepth && sign != 0 && std::isfinite(scale) && scale > 0.0f;

        if (usable) frameMinPixelsPerUnit_ = std::min(frameMinPixelsPerUnit_, scale);
        if (!segment.hasPossibleBlocker) {
            ++stats_.emptySegments;
        } else if (!hasDepth) ++stats_.noDepthPasses;

        else if (!usable || scale < marginScale_ * kScaleTolerance) ++stats_.skippedPasses;
        else {
            drawBlockers(segment, restoreVao);
            segment.depth = true;
            ++stats_.depthPasses;
        }
    }
    const auto* m = mvpMat;
    const auto* pass = segment.mvp;

    if (!segment.depth || m[2] != pass[2] || m[6] != pass[6] || m[10] != pass[10] || m[14] != pass[14] ||
        m[3] != pass[3] || m[7] != pass[7] || m[11] != pass[11] || m[15] != pass[15]) {
        ++stats_.untestedDraws;
        return false;
    }
    if (!skipDepthEnable) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(segment.flipped ? GL_GREATER : GL_LESS);
        glDepthMask(GL_FALSE);
    }
    ++stats_.testedDraws;
    return !skipDepthEnable;
}

bool GpuOverdrawPass::segmentDepthActive(size_t group, GLint framebuffer, const float* mvpMat, bool& outFlipped) const {
    if (!enabled_ || !frameActive_ || !mvpMat || group >= groups_.size()) return false;
    const auto& state = groups_[group];
    if (state.rank < 0 || state.segment >= segments_.size()) return false;
    const auto& segment = segments_[state.segment];
    if (!segment.depth || segment.framebuffer != framebuffer) return false;
    const auto* m = mvpMat;
    const auto* pass = segment.mvp;
    if (m[2] != pass[2] || m[6] != pass[6] || m[10] != pass[10] || m[14] != pass[14] ||
        m[3] != pass[3] || m[7] != pass[7] || m[11] != pass[11] || m[15] != pass[15]) {
        return false;
    }
    outFlipped = segment.flipped;
    return true;
}

bool GpuOverdrawPass::cachedPassViewport(GLint framebuffer, std::array<GLint, 4>& outViewport, bool& outScissor) const {
    if (!enabled_) return false;
    for (const auto& info : passInfos_) {
        if (info.framebuffer != framebuffer) continue;
        if (info.viewport[2] <= 0 || info.viewport[3] <= 0) return false;
        outViewport = info.viewport;
        outScissor = info.scissor != GL_FALSE;
        return true;
    }
    return false;
}

void GpuOverdrawPass::drawBlockersToCurrentFbo(size_t group, GLuint restoreVao) {
    if (!enabled_ || !frameActive_ || group >= groups_.size()) return;
    const auto& state = groups_[group];
    if (state.rank < 0 || state.segment >= segments_.size()) return;
    const auto& segment = segments_[state.segment];
    if (!segment.depth) return;
    drawBlockers(segment, restoreVao);
}

void GpuOverdrawPass::recordSkippedGroupDraw(size_t group) {
    if (!enabled_) return;
    const auto mvp = currentMvp();
    const auto framebuffer = static_cast<GLint>(particleDrawFramebuffer());
    if (framebuffer != runFramebuffer_) {
        runFramebuffer_ = framebuffer;
        std::memcpy(runMvp_, mvp.mat, sizeof(runMvp_));
    }
    drawn_.push_back(static_cast<uint32_t>(group));
    drawnSameMatrix_.push_back(std::memcmp(mvp.mat, runMvp_, sizeof(runMvp_)) == 0);
    drawnFramebuffer_.push_back(framebuffer);
}

void GpuOverdrawPass::endGroupDraw(bool tested) {
    if (!tested) return;

    glDisable(GL_DEPTH_TEST);
    glDepthFunc(native_.depthFunc);
    glDepthMask(native_.depthMask);
}

void GpuOverdrawPass::drawBlockers(const Segment& segment, GLuint restoreVao) {
    const bool scissor = segment.scissor;
    const bool pauseStencil = isOverdrawHeatmapActive() && glIsEnabled(GL_STENCIL_TEST);
    if (pauseStencil) glDisable(GL_STENCIL_TEST);
    if (scissor) glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_TRUE);

    glDepthFunc(segment.flipped ? GL_GREATER : GL_LESS);
    glClearDepth(segment.flipped ? 0.0 : 1.0);
    glClear(GL_DEPTH_BUFFER_BIT);
    glClearDepth(native_.clearDepth);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(segment.flipped ? GL_GREATER : GL_LESS);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    ccGLUseProgram(program_);
    glUniformMatrix4fv(mvpLoc_, 1, GL_FALSE, segment.mvp);
    glUniform1ui(capacityLoc_, capacity_);

    glUniform2f(zRangeLoc_, occlusionZ(segment.firstOrder, 2), occlusionZ(segment.endOrder, 2));
    glBindVertexArray(emptyVao_);
    ComputeBackend::bindStorageBuffer(kBlockerBinding, blockerBuffer_);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, blockerBuffer_.id);
    glDrawArraysIndirect(GL_TRIANGLE_STRIP, nullptr);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    ComputeBackend::bindStorageBuffer(kBlockerBinding, {});
    glBindVertexArray(restoreVao);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (pauseStencil) glEnable(GL_STENCIL_TEST);
}

const GpuOverdrawPass::PassInfo& GpuOverdrawPass::passInfo(GLint framebuffer) {

    const uint32_t deletions = framebufferDeletionCount();
    const std::array key{static_cast<int>(viewportWidth_), static_cast<int>(viewportHeight_), routing_.innerWidth,
                         routing_.innerHeight};
    for (auto& info : passInfos_) {
        if (info.framebuffer != framebuffer) continue;

        const bool scaled = routing_.scaled && framebuffer == routing_.innerFramebuffer;
        if ((!scaled || matchesReducedShaderViewport(info.viewport[2], info.viewport[3])) &&
            info.scaleKey == key && info.deletions == deletions &&
            frameNumber_ - info.frame < kPassInfoFrames) return info;
        info = {};
        info.framebuffer = framebuffer;
        return queryPassInfo(info, key, deletions);
    }
    auto& info = passInfos_.emplace_back();
    info.framebuffer = framebuffer;
    return queryPassInfo(info, key, deletions);
}

GpuOverdrawPass::PassInfo& GpuOverdrawPass::queryPassInfo(PassInfo& info, const std::array<int, 4>& key,
                                                          uint32_t deletions) {
    info.scaleKey = key;
    info.deletions = deletions;
    info.frame = frameNumber_;
    glGetIntegerv(GL_DEPTH_BITS, &info.depthBits);
    glGetIntegerv(GL_VIEWPORT, info.viewport.data());

    info.scissor = isDirtyRedrawScissorActive() ? GL_FALSE : glIsEnabled(GL_SCISSOR_TEST);
    return info;
}

bool GpuOverdrawPass::ensureTargetDepth(GLint framebuffer) {
    if (isOverdrawHeatmapActive() && routing_.innerTexture) {
        GLint colorType = GL_NONE, colorName = 0, depthType = GL_NONE;
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &colorType);
        if (colorType == GL_TEXTURE) {
            glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &colorName);
        }
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &depthType);
        if (colorType == GL_TEXTURE && static_cast<GLuint>(colorName) == routing_.innerTexture &&
            depthType != GL_NONE) {
            return true;
        }
    }
    auto& target = targetDepth_;
    const uint32_t deletions = framebufferDeletionCount();
    if (target.framebuffer == framebuffer && target.texture == routing_.innerTexture &&
        target.width == routing_.innerWidth && target.height == routing_.innerHeight && target.deletions == deletions) {
        return target.renderbuffer != 0;
    }

    releaseTargetDepth();
    target.framebuffer = framebuffer;
    target.texture = routing_.innerTexture;
    target.width = routing_.innerWidth;
    target.height = routing_.innerHeight;
    target.deletions = deletions;
    if (!target.texture || target.width <= 0 || target.height <= 0) return false;
    GLint colorType = GL_NONE, colorName = 0, depthType = GL_NONE, stencilType = GL_NONE;
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &colorType);
    if (colorType == GL_TEXTURE) {
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &colorName);
    }
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &depthType);
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &stencilType);

    if (colorType != GL_TEXTURE || static_cast<GLuint>(colorName) != target.texture || depthType != GL_NONE ||
        stencilType != GL_NONE) {
        ++stats_.targetDepthRefused;
        return false;
    }

    GLint width = 0, height = 0;
    ccGLBindTexture2D(target.texture);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
    if (width != target.width || height != target.height) {
        ++stats_.targetDepthRefused;
        return false;
    }
    GLint previousRenderbuffer = 0;
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &previousRenderbuffer);
    glGenRenderbuffers(1, &target.renderbuffer);
    if (!target.renderbuffer) {
        ++stats_.targetDepthRefused;
        return false;
    }
    glBindRenderbuffer(GL_RENDERBUFFER, target.renderbuffer);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, width, height);
    glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(previousRenderbuffer));
    glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, target.renderbuffer);
    if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
        glDeleteRenderbuffers(1, &target.renderbuffer);
        target.renderbuffer = 0;
        ++stats_.targetDepthRefused;
        return false;
    }
    log::debug("GPU depth target: {}x{} D24", width, height);
    ++stats_.targetDepthAttached;
    return true;
}

void GpuOverdrawPass::releaseTargetDepth() {
    auto& target = targetDepth_;
    if (target.renderbuffer) {

        if (target.framebuffer && glIsFramebuffer(static_cast<GLuint>(target.framebuffer))) {
            GLint previous = 0;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(target.framebuffer));
            GLint type = GL_NONE, name = 0;
            glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
            if (type == GL_RENDERBUFFER) {
                glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                                      GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
            }
            if (type == GL_RENDERBUFFER && static_cast<GLuint>(name) == target.renderbuffer) {
                glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
            }
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous));
        }
        glDeleteRenderbuffers(1, &target.renderbuffer);
    }
    target = {};
}

}
