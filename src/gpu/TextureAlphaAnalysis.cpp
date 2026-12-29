#include "TextureAlphaAnalysis.hpp"
#include "SpritePacker.hpp"

#include <Geode/Geode.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>

using namespace geode::prelude;

namespace gdopti::gpu {
namespace {

TexelRect largestOpaqueRect(const uint8_t* alpha, int stride, const TexelRect& area) {
    const int width = area.x1 - area.x0;
    thread_local std::vector<int> heights;
    thread_local std::vector<int> stack;
    heights.assign(static_cast<size_t>(width) + 1, 0);
    stack.reserve(heights.size());
    long long best = 0;
    TexelRect rect;
    for (int y = area.y0; y < area.y1; ++y) {
        const uint8_t* row = alpha + static_cast<size_t>(y) * stride + area.x0;
        for (int x = 0; x < width; ++x) heights[x] = row[x] == 255 ? heights[x] + 1 : 0;
        stack.clear();
        for (int x = 0; x <= width; ++x) {
            const int height = x < width ? heights[x] : 0;
            while (!stack.empty() && heights[stack.back()] >= height) {
                const int top = heights[stack.back()];
                stack.pop_back();
                const int left = stack.empty() ? 0 : stack.back() + 1;
                const long long size = static_cast<long long>(top) * (x - left);
                if (size > best) {
                    best = size;
                    rect = {area.x0 + left, y + 1 - top, area.x0 + x, y + 1};
                }
            }
            if (x < width) stack.push_back(x);
        }
    }
    return rect;
}

TexelRect contentBounds(const uint8_t* alpha, int stride, const TexelRect& area) {
    TexelRect bounds{area.x1, area.y1, area.x0, area.y0};
    for (int y = area.y0; y < area.y1; ++y) {
        const uint8_t* row = alpha + static_cast<size_t>(y) * stride;
        for (int x = area.x0; x < area.x1; ++x) {
            if (!row[x]) continue;
            bounds.x0 = std::min(bounds.x0, x);
            bounds.x1 = std::max(bounds.x1, x + 1);
            bounds.y0 = std::min(bounds.y0, y);
            bounds.y1 = std::max(bounds.y1, y + 1);
        }
    }
    return bounds.empty() ? TexelRect{} : bounds;
}

struct HullPt {
    double x, y;
};

double hullCross(HullPt o, HullPt a, HullPt b) {
    return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
}

double hullArea(std::span<const HullPt> pts) {
    if (pts.size() < 3) return 0.0;
    double sum = 0.0;
    for (size_t i = 0; i < pts.size(); ++i) {
        const auto& a = pts[i];
        const auto& b = pts[(i + 1) % pts.size()];
        sum += a.x * b.y - b.x * a.y;
    }
    return std::abs(sum) * 0.5;
}

bool reduceHullInBox(std::vector<HullPt>& pts, size_t maxVerts, double w, double h) {
    while (pts.size() > maxVerts) {
        const size_t n = pts.size();
        size_t bestIdx = n;
        double bestAdd = std::numeric_limits<double>::infinity();
        HullPt bestPt{};
        for (size_t i = 0; i < n; ++i) {
            const HullPt pPrev = pts[(i + n - 1) % n];
            const HullPt pA = pts[i];
            const HullPt pB = pts[(i + 1) % n];
            const HullPt pNext = pts[(i + 2) % n];
            const double d1x = pA.x - pPrev.x, d1y = pA.y - pPrev.y;
            const double d2x = pNext.x - pB.x, d2y = pNext.y - pB.y;
            const double den = d1x * d2y - d1y * d2x;
            if (den <= 1e-7) continue;
            const double t = ((pB.x - pPrev.x) * d2y - (pB.y - pPrev.y) * d2x) / den;
            const double qx = pPrev.x + t * d1x;
            const double qy = pPrev.y + t * d1y;
            if (qx < -1e-4 || qx > w + 1e-4 || qy < -1e-4 || qy > h + 1e-4) continue;
            const HullPt q{std::clamp(qx, 0.0, w), std::clamp(qy, 0.0, h)};
            const double add = std::abs((pB.x - pA.x) * (q.y - pA.y) - (pB.y - pA.y) * (q.x - pA.x)) * 0.5;
            if (add < bestAdd) {
                bestAdd = add;
                bestIdx = i;
                bestPt = q;
            }
        }
        if (bestIdx == n) return false;
        const size_t nxt = (bestIdx + 1) % n;
        pts[bestIdx] = bestPt;
        pts.erase(pts.begin() + static_cast<ptrdiff_t>(nxt));
    }
    return true;
}

TightHull computeTightHull(const uint8_t* alpha, int stride, const TexelRect& area) {
    TightHull result{};
    const int w = area.x1 - area.x0;
    const int h = area.y1 - area.y0;
    if (w < 12 || h < 12) return result;

    const int maxDim = std::max(w, h);
    const int pad = 1 + (maxDim + 254) / 255;

    thread_local std::vector<HullPt> pts;
    pts.clear();
    pts.reserve(static_cast<size_t>(h) * 4);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = alpha + static_cast<size_t>(area.y0 + y) * stride + area.x0;
        int lx = -1, rx = -1;
        for (int x = 0; x < w; ++x) {
            if (row[x]) {
                lx = x;
                break;
            }
        }
        if (lx < 0) continue;
        for (int x = w - 1; x >= lx; --x) {
            if (row[x]) {
                rx = x;
                break;
            }
        }
        const double x0 = static_cast<double>(std::max(0, lx - pad));
        const double x1 = static_cast<double>(std::min(w, rx + 1 + pad));
        const double y0 = static_cast<double>(std::max(0, y - pad));
        const double y1 = static_cast<double>(std::min(h, y + 1 + pad));
        pts.push_back({x0, y0});
        pts.push_back({x0, y1});
        pts.push_back({x1, y0});
        pts.push_back({x1, y1});
    }
    if (pts.size() < 3) return result;

    std::sort(pts.begin(), pts.end(), [](const HullPt& a, const HullPt& b) {
        return a.x != b.x ? a.x < b.x : a.y < b.y;
    });
    pts.erase(std::unique(pts.begin(), pts.end(), [](const HullPt& a, const HullPt& b) {
        return a.x == b.x && a.y == b.y;
    }), pts.end());
    if (pts.size() < 3) return result;

    thread_local std::vector<HullPt> lower, upper;
    lower.clear();
    upper.clear();
    for (const auto& p : pts) {
        while (lower.size() >= 2 && hullCross(lower[lower.size() - 2], lower.back(), p) <= 0.0) lower.pop_back();
        lower.push_back(p);
    }
    for (auto it = pts.rbegin(); it != pts.rend(); ++it) {
        while (upper.size() >= 2 && hullCross(upper[upper.size() - 2], upper.back(), *it) <= 0.0) upper.pop_back();
        upper.push_back(*it);
    }
    lower.pop_back();
    upper.pop_back();
    lower.insert(lower.end(), upper.begin(), upper.end());
    if (lower.size() < 3) return result;

    const double dw = static_cast<double>(w);
    const double dh = static_cast<double>(h);
    const double boxArea = dw * dh;
    if (!reduceHullInBox(lower, 8, dw, dh)) return result;

    const double area8 = hullArea(lower);
    std::vector<HullPt> best = lower;
    double bestArea = area8;

    if (lower.size() > 6) {
        std::vector<HullPt> poly6 = lower;
        if (reduceHullInBox(poly6, 6, dw, dh)) {
            const double area6 = hullArea(poly6);
            if (area6 <= area8 + boxArea * 0.03) {
                best = std::move(poly6);
                bestArea = area6;
            }
        }
    }
    if (best.size() > 4) {
        std::vector<HullPt> poly4 = best;
        if (reduceHullInBox(poly4, 4, dw, dh)) {
            const double area4 = hullArea(poly4);
            if (area4 <= bestArea + boxArea * 0.03) {
                best = std::move(poly4);
                bestArea = area4;
            }
        }
    }

    const double ratio = bestArea / boxArea;
    if (ratio > 0.88 || best.size() < 3 || best.size() > 8) return result;

    result.count = static_cast<uint8_t>(best.size());
    result.areaRatio = static_cast<float>(ratio);
    for (size_t i = 0; i < best.size(); ++i) {
        result.pts[i] = {
            std::clamp(static_cast<float>(best[i].x / dw), 0.0f, 1.0f),
            std::clamp(static_cast<float>(best[i].y / dh), 0.0f, 1.0f)
        };
    }
    return result;
}

std::string cachePath(CCTexture2D* texture) {
    auto* textures = CCTextureCache::sharedTextureCache()->m_pTextures;
    if (!textures) return {};
    for (auto [key, value] : CCDictionaryExt<std::string, CCTexture2D*>(textures)) {
        if (value == texture) return key;
    }
    return {};
}

bool plainFilter(GLint filter) {
    return filter == GL_LINEAR || filter == GL_NEAREST;
}

}

size_t TextureAlphaAnalysis::Texture::RectHash::operator()(const TexelRect& rect) const {
    uint64_t value = static_cast<uint32_t>(rect.x0) | (static_cast<uint64_t>(static_cast<uint32_t>(rect.y0)) << 32);
    value ^= (static_cast<uint64_t>(static_cast<uint32_t>(rect.x1)) * 0x9e3779b97f4a7c15ull) ^
        (static_cast<uint64_t>(static_cast<uint32_t>(rect.y1)) << 17);
    return std::hash<uint64_t>{}(value);
}

TextureAlphaAnalysis& TextureAlphaAnalysis::shared() {
    static TextureAlphaAnalysis analysis;
    return analysis;
}

TextureAlphaAnalysis::Texture* TextureAlphaAnalysis::texture(CCTexture2D* texture, Stats& stats) {
    if (!texture || !texture->getName()) return nullptr;
    const GLuint name = texture->getName();
    ccGLBindTexture2D(name);
    GLint width = 0, height = 0, minFilter = 0, magFilter = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &minFilter);
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &magFilter);

    if (width <= 0 || height <= 0 || !plainFilter(minFilter) || !plainFilter(magFilter)) return nullptr;

    auto path = cachePath(texture);
    auto& entry = textures_[name];

    if (!entry || path.empty() || entry->texture_ != texture || entry->path_ != path ||
        entry->width_ != width || entry->height_ != height) {
        entry = std::make_unique<Texture>();
        entry->texture_ = texture;
        entry->name_ = name;
        entry->width_ = width;
        entry->height_ = height;
        entry->path_ = std::move(path);
    }
    ++stats.textures;
    return entry->readFailed_ ? nullptr : entry.get();
}

void TextureAlphaAnalysis::releasePixels() {
    for (auto it = textures_.begin(); it != textures_.end();) {
        auto& texture = *it->second;
        texture.alpha_.clear();
        texture.alpha_.shrink_to_fit();

        if (texture.path_.empty()) it = textures_.erase(it);
        else ++it;
    }
}

bool TextureAlphaAnalysis::Texture::readAlpha(Stats& stats) {
    if (!alpha_.empty()) return true;
    if (readFailed_) return false;
    GLint packAlignment = 4, packBuffer = 0;
    glGetIntegerv(GL_PACK_ALIGNMENT, &packAlignment);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packBuffer);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    ccGLBindTexture2D(name_);
    alpha_.resize(static_cast<size_t>(width_) * height_);
    while (glGetError() != GL_NO_ERROR) {}
    glGetTexImage(GL_TEXTURE_2D, 0, GL_ALPHA, GL_UNSIGNED_BYTE, alpha_.data());
    readFailed_ = glGetError() != GL_NO_ERROR;
    glPixelStorei(GL_PACK_ALIGNMENT, packAlignment);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(packBuffer));
    if (readFailed_) {
        alpha_.clear();
        return false;
    }
    ++stats.readbacks;
    return true;
}

std::vector<SpriteAlpha> TextureAlphaAnalysis::Texture::analyzeFrames(std::span<const TexelRect> frames,
                                                                     Stats& stats) {
    std::vector<SpriteAlpha> results(frames.size());
    std::vector<size_t> missing;
    for (size_t i = 0; i < frames.size(); ++i) {
        if (const auto it = rects_.find(frames[i]); it != rects_.end()) {
            results[i] = it->second;
            ++stats.cachedRects;
        } else {
            missing.push_back(i);
        }
    }
    if (missing.empty() || !readAlpha(stats)) return results;

    std::ranges::sort(missing, std::greater{}, [&](size_t i) { return frames[i].area(); });
    std::atomic_size_t next{0};
    const auto* pixels = alpha_.data();
    setup::runInitWorkers(setup::initWorkerCount(missing.size(), 8), [&](size_t) {
        for (;;) {
            const size_t job = next.fetch_add(1, std::memory_order_relaxed);
            if (job >= missing.size()) break;
            const auto i = missing[job];
            results[i] = {contentBounds(pixels, width_, frames[i]), largestOpaqueRect(pixels, width_, frames[i])};
        }
    });

    for (auto i : missing) rects_.emplace(frames[i], results[i]);
    stats.analyzedRects += missing.size();
    return results;
}

std::vector<TightHull> TextureAlphaAnalysis::Texture::analyzeTightHulls(std::span<const TexelRect> frames,
                                                                        Stats& stats) {
    std::vector<TightHull> results(frames.size());
    std::vector<size_t> missing;
    for (size_t i = 0; i < frames.size(); ++i) {
        if (const auto it = hulls_.find(frames[i]); it != hulls_.end()) {
            results[i] = it->second;
            ++stats.cachedRects;
        } else {
            missing.push_back(i);
        }
    }
    if (missing.empty() || !readAlpha(stats)) return results;

    std::ranges::sort(missing, std::greater{}, [&](size_t i) { return frames[i].area(); });
    std::atomic_size_t next{0};
    const auto* pixels = alpha_.data();
    setup::runInitWorkers(setup::initWorkerCount(missing.size(), 8), [&](size_t) {
        for (;;) {
            const size_t job = next.fetch_add(1, std::memory_order_relaxed);
            if (job >= missing.size()) break;
            const auto i = missing[job];
            results[i] = computeTightHull(pixels, width_, frames[i]);
        }
    });
    for (auto i : missing) hulls_.emplace(frames[i], results[i]);
    stats.analyzedRects += missing.size();
    return results;
}

const SpriteAlpha* TextureAlphaAnalysis::Texture::rect(const TexelRect& rect, Stats& stats) {
    if (const auto found = rects_.find(rect); found != rects_.end()) {
        ++stats.cachedRects;
        return &found->second;
    }
    const TexelRect area{std::clamp(rect.x0, 0, width_), std::clamp(rect.y0, 0, height_),
                         std::clamp(rect.x1, 0, width_), std::clamp(rect.y1, 0, height_)};
    if (area.empty() || !readAlpha(stats)) return nullptr;
    ++stats.analyzedRects;
    return &(rects_[rect] = SpriteAlpha{contentBounds(alpha_.data(), width_, area),
                                      largestOpaqueRect(alpha_.data(), width_, area)});
}

GlowEdgeTrim TextureAlphaAnalysis::Texture::glowEdgeInsets(const TexelRect& rect, Stats& stats) {
    if (const auto found = glowInsets_.find(rect); found != glowInsets_.end()) {
        ++stats.cachedRects;
        return found->second;
    }
    const TexelRect area{std::clamp(rect.x0, 0, width_), std::clamp(rect.y0, 0, height_),
                         std::clamp(rect.x1, 0, width_), std::clamp(rect.y1, 0, height_)};
    GlowEdgeTrim result{};
    if (area.x1 - area.x0 < 6 || area.y1 - area.y0 < 6 || !readAlpha(stats)) return result;
    ++stats.analyzedRects;

    const auto colMax = [&](int x) {
        uint8_t m = 0;
        for (int y = area.y0; y < area.y1; ++y) m = std::max(m, alpha_[static_cast<size_t>(y) * width_ + x]);
        return m;
    };
    const auto rowMax = [&](int y) {
        uint8_t m = 0;
        const uint8_t* row = alpha_.data() + static_cast<size_t>(y) * width_;
        for (int x = area.x0; x < area.x1; ++x) m = std::max(m, row[x]);
        return m;
    };
    const auto analyzeEdge = [](uint8_t s0, uint8_t s1, uint8_t s2, float& uvOut, float& geomOut) {
        if (s2 < 70) return;
        const float full = static_cast<float>(s2);
        const float thresh = full * 0.85f;
        if (static_cast<float>(s0) >= thresh) return;
        geomOut = 1.0f - static_cast<float>(s0) / full;
        if (static_cast<float>(s1) < thresh) {
            geomOut += (1.0f - static_cast<float>(s1) / full) + 0.25f;
            uvOut = 2.5f;
        } else {
            uvOut = 1.5f;
        }
    };

    analyzeEdge(colMax(area.x0), colMax(area.x0 + 1), colMax(area.x0 + 2), result.uv[0], result.geom[0]);
    analyzeEdge(rowMax(area.y0), rowMax(area.y0 + 1), rowMax(area.y0 + 2), result.uv[1], result.geom[1]);
    analyzeEdge(colMax(area.x1 - 1), colMax(area.x1 - 2), colMax(area.x1 - 3), result.uv[2], result.geom[2]);
    analyzeEdge(rowMax(area.y1 - 1), rowMax(area.y1 - 2), rowMax(area.y1 - 3), result.uv[3], result.geom[3]);
    return (glowInsets_[rect] = result);
}

std::array<float, 4> TextureAlphaAnalysis::Texture::atlasBleedInsets(const TexelRect& rect, Stats& stats) {
    if (const auto found = bleedInsets_.find(rect); found != bleedInsets_.end()) {
        ++stats.cachedRects;
        return found->second;
    }
    const TexelRect area{std::clamp(rect.x0, 0, width_), std::clamp(rect.y0, 0, height_),
                         std::clamp(rect.x1, 0, width_), std::clamp(rect.y1, 0, height_)};
    std::array<float, 4> result{0.f, 0.f, 0.f, 0.f};
    if (area.x1 - area.x0 < 2 || area.y1 - area.y0 < 2 || !readAlpha(stats)) return result;
    ++stats.analyzedRects;

    const auto colBleeds = [&](int insideX, int outsideX) {
        if (outsideX < 0 || outsideX >= width_) return false;
        for (int y = area.y0; y < area.y1; ++y) {
            const uint8_t inA = alpha_[static_cast<size_t>(y) * width_ + insideX];
            const uint8_t outA = alpha_[static_cast<size_t>(y) * width_ + outsideX];
            if (inA >= 120 && outA < 16) return true;
        }
        return false;
    };
    const auto rowBleeds = [&](int insideY, int outsideY) {
        if (outsideY < 0 || outsideY >= height_) return false;
        const uint8_t* inRow = alpha_.data() + static_cast<size_t>(insideY) * width_;
        const uint8_t* outRow = alpha_.data() + static_cast<size_t>(outsideY) * width_;
        for (int x = area.x0; x < area.x1; ++x) {
            if (inRow[x] >= 120 && outRow[x] < 16) return true;
        }
        return false;
    };

    if (colBleeds(area.x0, area.x0 - 1)) result[0] = 0.5f;
    if (rowBleeds(area.y0, area.y0 - 1)) result[1] = 0.5f;
    if (colBleeds(area.x1 - 1, area.x1)) result[2] = 0.5f;
    if (rowBleeds(area.y1 - 1, area.y1)) result[3] = 0.5f;
    return (bleedInsets_[rect] = result);
}

}
