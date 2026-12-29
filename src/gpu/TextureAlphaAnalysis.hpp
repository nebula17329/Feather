#pragma once

#include <Geode/cocos/include/cocos2d.h>

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace gdopti::gpu {

struct TexelRect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool empty() const { return x1 <= x0 || y1 <= y0; }
    long long area() const { return empty() ? 0 : static_cast<long long>(x1 - x0) * (y1 - y0); }
    bool operator==(const TexelRect&) const = default;
};

struct SpriteAlpha {

    TexelRect content;

    TexelRect opaque;
};

struct TightHull {

    std::array<std::array<float, 2>, 8> pts{};
    uint8_t count = 0;
    float areaRatio = 1.0f;
};

struct GlowEdgeTrim {
    std::array<float, 4> uv{};
    std::array<float, 4> geom{};
    bool any() const { return uv[0] > 0.f || uv[1] > 0.f || uv[2] > 0.f || uv[3] > 0.f; }
};

class TextureAlphaAnalysis {
public:
    struct Stats {
        size_t textures = 0;
        size_t readbacks = 0;
        size_t analyzedRects = 0;
        size_t cachedRects = 0;
    };

    class Texture {
    public:
        int width() const { return width_; }
        int height() const { return height_; }
        struct RectHash {
            size_t operator()(const TexelRect& rect) const;
        };

        std::vector<SpriteAlpha> analyzeFrames(std::span<const TexelRect> frames, Stats& stats);

        std::vector<TightHull> analyzeTightHulls(std::span<const TexelRect> frames, Stats& stats);

        const SpriteAlpha* rect(const TexelRect& rect, Stats& stats);

        GlowEdgeTrim glowEdgeInsets(const TexelRect& rect, Stats& stats);

        std::array<float, 4> atlasBleedInsets(const TexelRect& rect, Stats& stats);

    private:
        friend class TextureAlphaAnalysis;
        bool readAlpha(Stats& stats);

        cocos2d::CCTexture2D* texture_ = nullptr;
        GLuint name_ = 0;
        int width_ = 0;
        int height_ = 0;
        std::string path_;
        bool readFailed_ = false;
        std::vector<uint8_t> alpha_;
        std::unordered_map<TexelRect, SpriteAlpha, RectHash> rects_;
        std::unordered_map<TexelRect, TightHull, RectHash> hulls_;
        std::unordered_map<TexelRect, GlowEdgeTrim, RectHash> glowInsets_;
        std::unordered_map<TexelRect, std::array<float, 4>, RectHash> bleedInsets_;
    };

    static TextureAlphaAnalysis& shared();

    Texture* texture(cocos2d::CCTexture2D* texture, Stats& stats);

    void releasePixels();

private:
    std::unordered_map<GLuint, std::unique_ptr<Texture>> textures_;
};

}
