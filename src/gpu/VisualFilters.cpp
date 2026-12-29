#include "VisualFilters.hpp"
#include "EffectStudio.hpp"
#include "AppleMetal.hpp"
#ifdef FEATHER_MOBILE_REPLAY
#include "PotatoShader.hpp"
#include "../ios/IosGles.hpp"
#include "ParticleBatch.hpp"
#include "ComputeBackend.hpp"
namespace es = gdopti::ios::gles;
#else
#include "ParticleDrawBarriers.hpp"
#include "GLFunctions.hpp"
#include "GpuStaticRenderer.hpp"
#endif
#include "LivePixelDiff.hpp"
#ifdef GEODE_IS_WINDOWS
#include "ParticleBatch.hpp"
#endif
#include "../MiniStatsHud.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/binding/GJGradientLayer.hpp>
#include <Geode/binding/GJGroundLayer.hpp>
#include <Geode/binding/GJMGLayer.hpp>
#include <Geode/binding/ShaderLayer.hpp>
#include <Geode/binding/UILayer.hpp>
#include <Geode/cocos/kazmath/include/kazmath/GL/matrix.h>
#ifdef FEATHER_MOBILE_REPLAY
#include <Geode/modify/CCNode.hpp>
#else
#include <Geode/modify/CCEGLView.hpp>
#endif
#include <Geode/modify/CCRenderTexture.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/ui/Label.hpp>

#ifdef GEODE_IS_WINDOWS
#include <Windows.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace geode::prelude;

namespace {
constexpr int diffGlitch = 1;
constexpr int acidRainbow = 2;
constexpr int customMode = 9;

#ifdef FEATHER_MOBILE_REPLAY
constexpr auto vertexShader = es::vertexShader;
constexpr auto fragmentShader = FEATHER_GL_HIGHP R"glsl(uniform sampler2D frame;
uniform sampler2D previousFrame;
uniform vec2 frameSize;
uniform vec2 origin;
uniform vec4 excludeRect;
#define texture texture2D
)glsl"
#else
constexpr auto vertexShader = R"glsl(#version 330 core
void main() {
    const vec2 corners[3] = vec2[3](vec2(-1, -1), vec2(3, -1), vec2(-1, 3));
    gl_Position = vec4(corners[gl_VertexID], 0, 1);
}
)glsl";

constexpr auto fragmentShader = R"glsl(#version 330 core
uniform sampler2D frame;
uniform sampler2D previousFrame;
uniform ivec2 origin;
uniform ivec4 excludeRect;
)glsl"
#endif
R"glsl(uniform int mode;
uniform float time;
uniform float pulse;
uniform int hasHistory;
// Custom Effect Studio uniforms (4 packed vec4s):
// customA: (hueShift/360, rainbowSpeed/100, saturation/100, contrast/100)
// customB: (palette, invert, waveHeight/100, waveSpeed/100)
// customC: (chromatic/100, diffGlitch/100, pixelate/100, neonEdge/100)
// customD: (scanlines/100, vignette/100, grain/100, audioReact/100)
uniform vec4 customA;
uniform vec4 customB;
uniform vec4 customC;
uniform vec4 customD;
)glsl"
#ifdef FEATHER_MOBILE_REPLAY
R"glsl(#define color gl_FragColor)glsl"
#else
R"glsl(out vec4 color;)glsl"
#endif
R"glsl(

const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
const float tau = 6.2831853;

float peak(vec3 rgb) { return max(rgb.r, max(rgb.g, rgb.b)); }

vec3 rgbToHsv(vec3 rgb) {
    float value = peak(rgb);
    float spread = value - min(rgb.r, min(rgb.g, rgb.b));
    if (spread < 1e-5) return vec3(0, 0, value);
    float hue;
    if (rgb.r == value) hue = (rgb.g - rgb.b) / spread;
    else if (rgb.g == value) hue = 2.0 + (rgb.b - rgb.r) / spread;
    else hue = 4.0 + (rgb.r - rgb.g) / spread;
    return vec3(fract(hue / 6.0), spread / value, value);
}

vec3 hsvToRgb(vec3 hsv) {
    vec3 ramps = abs(fract(hsv.x + vec3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0);
    return hsv.z * mix(vec3(1), clamp(ramps - 1.0, 0.0, 1.0), hsv.y);
}

vec3 sampleFrame(vec2 uv) { return texture(frame, clamp(uv, vec2(0.0005), vec2(0.9995))).rgb; }

vec3 temporalDifference(vec2 uv) {
    return sampleFrame(uv) - texture(previousFrame, clamp(uv, vec2(0.0005), vec2(0.9995))).rgb;
}

vec3 glitch(vec3 rgb, vec2 uv, vec2 texel, vec2 pixel) {
    vec3 base = rgb * vec3(0.20, 0.17, 0.28) + vec3(0.017, 0.009, 0.034);
    if (!bool(hasHistory)) return base;

    float band = sin(uv.y * 82.0 + time * 8.0) * sin(uv.y * 11.0 - time * 4.0);
    vec2 fringe = vec2((4.0 + 4.0 * band) * texel.x, 0);
    vec3 delta = temporalDifference(uv);
    float motion = smoothstep(0.018, 0.37, peak(abs(delta)));
    float arrival = smoothstep(0.02, 0.36, peak(max(delta, vec3(0))));
    float departure = smoothstep(0.02, 0.36, peak(max(-delta, vec3(0))));
    float magentaFringe = peak(abs(temporalDifference(uv + fringe)));
    float cyanFringe = peak(abs(temporalDifference(uv - fringe)));
    float verticalGlow = peak(abs(temporalDifference(uv + vec2(0, 3.0 * texel.y))));

    vec3 trail = vec3(1.0, 0.04, 0.54) * (0.82 * arrival + 0.19 * magentaFringe);
    trail += vec3(0.05, 0.89, 1.0) * (0.78 * departure + 0.20 * cyanFringe);
    trail += vec3(0.40, 0.11, 1.0) * (0.25 * motion + 0.30 * verticalGlow);
    float scanline = 0.92 + 0.08 * cos(pixel.y * tau / 3.0);
    return base + trail * scanline;
}

// Perceptually balanced 7-stop rainbow with silky cosine blends (no oversized dark blue or sharp HSV corners).
)glsl"
#ifdef FEATHER_MOBILE_REPLAY
R"glsl(vec3 rainbowStop(float i) {
    if (i < 1.0) return vec3(1.00, 0.22, 0.30);
    if (i < 2.0) return vec3(1.00, 0.56, 0.14);
    if (i < 3.0) return vec3(0.98, 0.90, 0.18);
    if (i < 4.0) return vec3(0.20, 0.92, 0.42);
    if (i < 5.0) return vec3(0.14, 0.84, 0.98);
    if (i < 6.0) return vec3(0.36, 0.44, 1.00);
    return vec3(0.90, 0.26, 0.90);
}

vec3 smoothRainbow(float t) {
    float s = fract(t) * 7.0;
    float i = floor(s);
    return mix(rainbowStop(i), rainbowStop(mod(i + 1.0, 7.0)), smoothstep(0.0, 1.0, fract(s)));
}
)glsl"
#else
R"glsl(vec3 smoothRainbow(float t) {
    const vec3 stops[7] = vec3[7](
        vec3(1.00, 0.22, 0.30), // red
        vec3(1.00, 0.56, 0.14), // orange
        vec3(0.98, 0.90, 0.18), // yellow
        vec3(0.20, 0.92, 0.42), // green
        vec3(0.14, 0.84, 0.98), // cyan
        vec3(0.36, 0.44, 1.00), // bright periwinkle-blue
        vec3(0.90, 0.26, 0.90)  // magenta
    );
    float s = fract(t) * 7.0;
    int i0 = int(floor(s)) % 7;
    int i1 = (i0 + 1) % 7;
    float f = smoothstep(0.0, 1.0, fract(s));
    return mix(stops[i0], stops[i1], f);
}
)glsl"
#endif
R"glsl(
// Smooth RGB hue rotation around the neutral grey axis (no 8-bit HSV noise on dark UI).
vec3 rotateHueRgb(vec3 c, float turns) {
    float a = turns * tau;
    float cs = cos(a);
    float sn = sin(a);
    const vec3 k = vec3(0.57735027);
    return clamp(c * cs + cross(k, c) * sn + k * dot(k, c) * (1.0 - cs), 0.0, 1.0);
}

vec3 acid(vec3 rgb, vec2 uv) {
    float audio = clamp(pulse, 0.0, 1.5);
    // Gently organic multi-wave flow: balanced color widths with subtle natural variation.
    float flow = time * 0.11 + uv.x * 0.52 + uv.y * 0.28
               + 0.08 * sin(tau * (uv.x * 0.36 - uv.y * 0.25) + time * 0.42)
               + 0.05 * cos(tau * (uv.x * 0.22 + uv.y * 0.44) - time * 0.31)
               + audio * 0.04;
    vec3 rain = smoothRainbow(flow);
    float lum = dot(luma, rgb);
    float chroma = max(rgb.r, max(rgb.g, rgb.b)) - min(rgb.r, min(rgb.g, rgb.b));
    float colorMask = smoothstep(0.06, 0.32, chroma);

    // Saturated pixels: silky RGB hue rotation + rainbow vibrance.
    vec3 rotated = rotateHueRgb(rgb, flow);
    float rotLum = dot(luma, rotated);
    vec3 vivid = clamp(mix(vec3(rotLum), rotated, 1.28 + audio * 0.12), 0.0, 1.0);
    vivid = mix(vivid, rain * clamp(lum * 1.18 + 0.06, 0.0, 1.0), 0.34);

    // Monochrome / B&W pixels: vibrant rainbow on bright blocks, clean smooth tint on dark UI.
    float monoGain = smoothstep(0.03, 0.24, lum);
    vec3 monoColored = mix(rgb * mix(vec3(1.0), rain * 1.35, 0.45),
                           rain * pow(max(lum, 0.001), 0.86) * (1.06 + audio * 0.10),
                           monoGain);

    return clamp(mix(monoColored, vivid, colorMask), 0.0, 1.0);
}

vec3 chromaticWave(vec2 uv, vec2 size) {
    float aspect = size.x / size.y;
    vec2 center = uv - 0.5;
    vec2 waves = vec2(sin(uv.y * 21.0 + time * 2.2) + 0.35 * sin(uv.y * 45.0 - time * 2.6),
                      sin(uv.x * 17.0 - time * 1.8));
    // Shorter, cleaner wave height so gameplay stays readable.
    vec2 warped = uv + waves * vec2(0.010 / aspect, 0.0045);
    // Balanced uniform + wave-driven chromatic split across blocks and edges.
    vec2 split = vec2((0.0072 + 0.0026 * waves.x) / aspect, 0.0015 * waves.y)
               + center * (0.0065 + 0.012 * dot(center, center));
    return vec3(sampleFrame(warped + split).r, sampleFrame(warped).g, sampleFrame(warped - split).b);
}

vec3 neonEdge(vec3 rgb, vec2 uv, vec2 texel) {
    vec2 step = texel * max(1.0, 1.35 / (texel.y * 1440.0));
    vec3 a = sampleFrame(uv + step * vec2(-1,  1));
    vec3 b = sampleFrame(uv + step * vec2( 0,  1));
    vec3 c = sampleFrame(uv + step * vec2( 1,  1));
    vec3 d = sampleFrame(uv + step * vec2(-1,  0));
    vec3 f = sampleFrame(uv + step * vec2( 1,  0));
    vec3 g = sampleFrame(uv + step * vec2(-1, -1));
    vec3 h = sampleFrame(uv + step * vec2( 0, -1));
    vec3 i = sampleFrame(uv + step * vec2( 1, -1));
    vec3 gx = c + 2.0 * f + i - a - 2.0 * d - g;
    vec3 gy = a + 2.0 * b + c - g - 2.0 * h - i;
    float lightEdge = length(vec2(dot(luma, gx), dot(luma, gy)));
    float colorEdge = sqrt(dot(gx, gx) + dot(gy, gy));
    float gradient = 0.65 * lightEdge + 0.35 * colorEdge;
    float edge = smoothstep(0.09, 1.75, gradient);
    float glow = smoothstep(0.025, 0.85, gradient);

    vec3 nearby = (a + 2.0 * b + c + 2.0 * (d + f) + g + 2.0 * h + i) / 12.0;
    vec3 hsv = rgbToHsv(rgb + 1.5 * nearby);
    vec3 tint = mix(vec3(0.22, 0.71, 1.0), hsvToRgb(vec3(hsv.x, 0.76, 1)),
                    smoothstep(0.02, 0.40, hsv.y));
    return vec3(0.012, 0.009, 0.029) + rgb * 0.055 + tint * (0.31 * glow + 0.96 * edge);
}

)glsl"
#ifdef FEATHER_MOBILE_REPLAY
R"glsl(vec3 thermalStop(float i) {
    if (i < 1.0) return vec3(0.011, 0.014, 0.100);
    if (i < 2.0) return vec3(0.18, 0.035, 0.54);
    if (i < 3.0) return vec3(0.77, 0.02, 0.68);
    if (i < 4.0) return vec3(1.0, 0.09, 0.20);
    if (i < 5.0) return vec3(1.0, 0.47, 0.015);
    if (i < 6.0) return vec3(1.0, 0.93, 0.21);
    return vec3(1.0, 0.99, 0.93);
}

vec3 thermal(float brightness) {
    float heat = 6.0 * pow(clamp(brightness, 0.0, 1.0), 0.78);
    float i = min(floor(heat), 5.0);
    return mix(thermalStop(i), thermalStop(i + 1.0), smoothstep(0.0, 1.0, heat - i));
}

vec3 gameBoyShade(float shade) {
    if (shade < 1.0) return vec3(15, 56, 15);
    if (shade < 2.0) return vec3(48, 98, 48);
    if (shade < 3.0) return vec3(139, 172, 15);
    return vec3(155, 188, 15);
}

float bayerValue(vec2 cell) {
    vec4 row;
    if (cell.y < 1.0) row = vec4(0, 8, 2, 10);
    else if (cell.y < 2.0) row = vec4(12, 4, 14, 6);
    else if (cell.y < 3.0) row = vec4(3, 11, 1, 9);
    else row = vec4(15, 7, 13, 5);
    if (cell.x < 1.0) return row.x;
    if (cell.x < 2.0) return row.y;
    if (cell.x < 3.0) return row.z;
    return row.w;
}

vec3 gameBoy(vec2 pixel, vec2 size) {
    float block = max(1.0, floor(size.y / 325.0 + 0.5));
    vec2 cell = floor(pixel / block);
    float dither = (bayerValue(mod(cell, 4.0)) + 0.5) / 16.0 - 0.5;
    vec2 center = min(floor((cell + 0.5) * block), size - 1.0);
    float light = dot(luma, texture2D(frame, (center + 0.5) / size).rgb);
    float shade = floor(pow(light, 0.8) * 3.0 + 0.5 + dither * 0.95);
    vec2 subpixel = fract(pixel / block);
    float grid = min(subpixel.x, subpixel.y) < 1.0 / block && block > 1.0 ? 0.91 : 1.0;
    return gameBoyShade(shade) * (grid / 255.0);
}
)glsl"
#else
R"glsl(vec3 thermal(float brightness) {
    const vec3 ramp[7] = vec3[7](
        vec3(0.011, 0.014, 0.100), vec3(0.18, 0.035, 0.54), vec3(0.77, 0.02, 0.68),
        vec3(1.0, 0.09, 0.20), vec3(1.0, 0.47, 0.015), vec3(1.0, 0.93, 0.21),
        vec3(1.0, 0.99, 0.93)
    );
    float heat = 6.0 * pow(clamp(brightness, 0.0, 1.0), 0.78);
    int stop = min(int(heat), 5);
    return mix(ramp[stop], ramp[stop + 1], smoothstep(0.0, 1.0, heat - float(stop)));
}

ivec2 blockCenter(vec2 pixel, float block, ivec2 size) {
    return clamp(ivec2(floor(pixel / block) * block + 0.5 * block), ivec2(0), size - 1);
}

vec3 gameBoy(vec2 pixel, ivec2 size) {
    const vec3 palette[4] = vec3[4](vec3(15, 56, 15), vec3(48, 98, 48),
                                   vec3(139, 172, 15), vec3(155, 188, 15));
    const float bayer[16] = float[16](0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5);
    float block = max(1.0, floor(float(size.y) / 325.0 + 0.5));
    ivec2 cell = ivec2(pixel / block) % 4;
    float dither = (bayer[cell.y * 4 + cell.x] + 0.5) / 16.0 - 0.5;
    float light = dot(luma, texelFetch(frame, blockCenter(pixel, block, size), 0).rgb);
    int shade = int(clamp(floor(pow(light, 0.8) * 3.0 + 0.5 + dither * 0.95), 0.0, 3.0));
    vec2 subpixel = fract(pixel / block);
    float grid = min(subpixel.x, subpixel.y) < 1.0 / block && block > 1.0 ? 0.91 : 1.0;
    return palette[shade] * (grid / 255.0);
}
)glsl"
#endif
R"glsl(
vec3 noir(float brightness, vec2 uv, vec2 pixel) {
    float contrast = smoothstep(0.075, 0.90, brightness);
    vec2 p = (uv - 0.5) * 2.0;
    float falloff = 1.0 - 0.42 * smoothstep(0.18, 1.75, dot(p, p));
    vec3 hash = fract(vec3(floor(pixel), floor(time * 24.0)) * 0.1031);
    hash += dot(hash, hash.yzx + 33.33);
    float grain = fract((hash.x + hash.y) * hash.z) - 0.5;
    return vec3(contrast * falloff + grain * (0.018 + 0.043 * sin(contrast * 3.14159)));
}

)glsl"
#ifdef FEATHER_MOBILE_REPLAY
R"glsl(vec3 cyberpunkStop(float i) {
    if (i < 1.0) return vec3(0.04, 0.01, 0.10);
    if (i < 2.0) return vec3(0.32, 0.04, 0.55);
    if (i < 3.0) return vec3(0.95, 0.08, 0.58);
    if (i < 4.0) return vec3(0.10, 0.88, 0.98);
    return vec3(0.96, 0.99, 1.00);
}

vec3 cyberpunkPalette(float b) {
    float t = 4.0 * pow(clamp(b, 0.0, 1.0), 0.85);
    float i = min(floor(t), 3.0);
    return mix(cyberpunkStop(i), cyberpunkStop(i + 1.0), smoothstep(0.0, 1.0, t - i));
}

vec3 customEffect(vec2 uv, vec2 texel, vec2 pixel, vec2 size) {
)glsl"
#else
R"glsl(vec3 cyberpunkPalette(float b) {
    const vec3 ramp[5] = vec3[5](
        vec3(0.04, 0.01, 0.10), vec3(0.32, 0.04, 0.55), vec3(0.95, 0.08, 0.58),
        vec3(0.10, 0.88, 0.98), vec3(0.96, 0.99, 1.00)
    );
    float t = 4.0 * pow(clamp(b, 0.0, 1.0), 0.85);
    int i = min(int(t), 3);
    return mix(ramp[i], ramp[i + 1], smoothstep(0.0, 1.0, t - float(i)));
}

vec3 customEffect(vec2 uv, vec2 texel, vec2 pixel, ivec2 size) {
)glsl"
#endif
R"glsl(    float aspect = float(size.x) / float(size.y);
    float audio = clamp(pulse, 0.0, 1.5) * customD.w;

    // 1. Pixelate
    vec2 sampleUv = uv;
    if (customC.z > 0.001) {
        float blockPx = mix(1.0, max(2.0, float(size.y) / 72.0), customC.z);
        sampleUv = (floor(pixel / blockPx) + 0.5) * blockPx * texel;
    }

    // 2. Wave Warp
    float waveAmp = customB.z * (1.0 + 0.55 * audio);
    if (waveAmp > 0.001) {
        float spd = mix(0.6, 5.0, customB.w);
        vec2 w = vec2(sin(sampleUv.y * 22.0 + time * spd) + 0.35 * sin(sampleUv.y * 46.0 - time * spd * 1.2),
                      sin(sampleUv.x * 18.0 - time * spd * 0.85));
        sampleUv += waveAmp * w * vec2(0.016 / aspect, 0.008);
    }

    // 3. Chromatic Split
    float chroma = customC.x * (1.0 + 0.65 * audio);
    vec3 rgb;
    if (chroma > 0.001) {
        vec2 c = sampleUv - 0.5;
        vec2 split = chroma * (vec2(0.018 / aspect, 0.003 * sin(time * 2.5 + sampleUv.y * 12.0))
                             + c * (0.012 + 0.020 * dot(c, c)));
        rgb = vec3(sampleFrame(sampleUv + split).r, sampleFrame(sampleUv).g, sampleFrame(sampleUv - split).b);
    } else {
        rgb = sampleFrame(sampleUv);
    }

    // 4. Diff Glitch Trail
    if (customC.y > 0.001) {
        rgb = mix(rgb, glitch(rgb, sampleUv, texel, pixel), customC.y);
    }

    // 5. Neon Edges
    if (customC.w > 0.001) {
        rgb = mix(rgb, neonEdge(rgb, sampleUv, texel), customC.w);
    }

    // 6. Hue / Rainbow / Saturation (artifact-free RGB rotation + smooth B&W rainbow)
    if (customA.x > 0.001 || customA.y > 0.001 || abs(customA.z - 1.0) > 0.005 || audio > 0.01) {
        float flow = customA.x
                   + customA.y * (time * 0.20 + sampleUv.x * 0.50 + sampleUv.y * 0.28
                                  + 0.06 * sin(tau * (sampleUv.x * 0.35 - sampleUv.y * 0.25) + time * 0.4))
                   + audio * 0.06;
        vec3 rotated = rotateHueRgb(rgb, flow);
        float lum = dot(luma, rotated);
        float chroma = max(rgb.r, max(rgb.g, rgb.b)) - min(rgb.r, min(rgb.g, rgb.b));
        float colorMask = smoothstep(0.06, 0.30, chroma);
        vec3 satRgb = clamp(mix(vec3(lum), rotated, customA.z + audio * 0.15), 0.0, 1.0);
        float colorize = clamp(customA.y * 1.4 + max(0.0, customA.z - 1.0) * 0.8, 0.0, 1.0);
        if (colorize > 0.001) {
            vec3 rain = smoothRainbow(flow);
            float monoGain = smoothstep(0.03, 0.24, dot(luma, rgb));
            vec3 monoTint = mix(satRgb, rain * pow(max(dot(luma, rgb), 0.001), 0.88), monoGain * colorize);
            rgb = mix(monoTint, mix(satRgb, rain * clamp(lum * 1.15 + 0.05, 0.0, 1.0), 0.28 * colorize), colorMask);
        } else {
            rgb = satRgb;
        }
    }

    // 7. Contrast
    if (abs(customA.w - 1.0) > 0.005) {
        rgb = clamp((rgb - 0.5) * customA.w + 0.5, 0.0, 1.0);
    }

    // 8. Color Palette
    int pal = int(customB.x + 0.5);
    float b = dot(luma, rgb);
    if (pal == 1) rgb = thermal(b);
    else if (pal == 2) rgb = gameBoy(pixel, size);
    else if (pal == 3) rgb = noir(b, sampleUv, pixel);
    else if (pal == 4) rgb = cyberpunkPalette(b);
    else if (pal == 5) {
        rgb = vec3(dot(rgb, vec3(0.393, 0.769, 0.189)),
                   dot(rgb, vec3(0.349, 0.686, 0.168)),
                   dot(rgb, vec3(0.272, 0.534, 0.131)));
    }

    // 9. Invert
    if (customB.y > 0.5) rgb = 1.0 - rgb;

    // 10. Scanlines
    if (customD.x > 0.001) {
        float line = 0.5 + 0.5 * cos(pixel.y * tau / 3.0);
        rgb *= mix(1.0, 1.0 - 0.42 * line, customD.x);
    }

    // 11. Vignette
    if (customD.y > 0.001) {
        vec2 p = (uv - 0.5) * 2.0;
        float vig = 1.0 - customD.y * 0.78 * smoothstep(0.22, 1.65, dot(p, p));
        rgb *= vig;
    }

    // 12. Film Grain
    if (customD.z > 0.001) {
        vec3 hash = fract(vec3(floor(pixel), floor(time * 24.0)) * 0.1031);
        hash += dot(hash, hash.yzx + 33.33);
        float g = fract((hash.x + hash.y) * hash.z) - 0.5;
        rgb += g * (0.22 * customD.z);
    }

    return clamp(rgb, 0.0, 1.0);
}

void main() {
)glsl"
#ifdef FEATHER_MOBILE_REPLAY
R"glsl(    vec2 size = frameSize;
    vec2 xy = clamp(floor(gl_FragCoord.xy) - origin, vec2(0.0), size - 1.0);
    vec4 original = texture2D(frame, (xy + 0.5) / size);
)glsl"
#else
R"glsl(    ivec2 size = textureSize(frame, 0);
    ivec2 xy = clamp(ivec2(gl_FragCoord.xy) - origin, ivec2(0), size - 1);
    vec4 original = texelFetch(frame, xy, 0);
)glsl"
#endif
R"glsl(    if (excludeRect.z > excludeRect.x &&
        xy.x >= excludeRect.x && xy.x < excludeRect.z &&
        xy.y >= excludeRect.y && xy.y < excludeRect.w) {
        color = original;
        return;
    }
    vec2 pixel = vec2(xy) + 0.5;
    vec2 texel = 1.0 / vec2(size);
    vec2 uv = pixel * texel;
    vec3 rgb = original.rgb;
    vec3 filtered = rgb;
)glsl"
#ifdef FEATHER_MOBILE_REPLAY
R"glsl(    if (mode == 1) filtered = glitch(rgb, uv, texel, pixel);
    else if (mode == 2) filtered = acid(rgb, uv);
    else if (mode == 3) filtered = chromaticWave(uv, size);
    else if (mode == 4) filtered = neonEdge(rgb, uv, texel);
    else if (mode == 5) filtered = thermal(dot(luma, rgb));
    else if (mode == 6) filtered = gameBoy(pixel, size);
    else if (mode == 7) filtered = 1.0 - rgb;
    else if (mode == 8) filtered = noir(dot(luma, rgb), uv, pixel);
    else if (mode == 9) filtered = customEffect(uv, texel, pixel, size);
)glsl"
#else
R"glsl(    switch (mode) {
        case 1: filtered = glitch(rgb, uv, texel, pixel); break;
        case 2: filtered = acid(rgb, uv); break;
        case 3: filtered = chromaticWave(uv, vec2(size)); break;
        case 4: filtered = neonEdge(rgb, uv, texel); break;
        case 5: filtered = thermal(dot(luma, rgb)); break;
        case 6: filtered = gameBoy(pixel, size); break;
        case 7: filtered = 1.0 - rgb; break;
        case 8: filtered = noir(dot(luma, rgb), uv, pixel); break;
        case 9: filtered = customEffect(uv, texel, pixel, size); break;
    }
)glsl"
#endif
R"glsl(    color = vec4(clamp(filtered, 0.0, 1.0), original.a);
}
)glsl";

GLint integer(GLenum name) {
    GLint value = 0;
    glGetIntegerv(name, &value);
    return value;
}

GLuint compileShader(GLenum type, const char* source) {
    const auto shader = glCreateShader(type);
    if (!shader) return 0;
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled) return shader;

    std::array<GLchar, 2048> info{};
    glGetShaderInfoLog(shader, static_cast<GLsizei>(info.size()), nullptr, info.data());
    log::warn("Visual Filters shader compilation failed: {}", info.data());
    glDeleteShader(shader);
    return 0;
}

GLuint createProgram() {
    const auto vertex = compileShader(GL_VERTEX_SHADER, vertexShader);
    const auto fragment = compileShader(GL_FRAGMENT_SHADER, fragmentShader);
    GLuint program = 0;
    if (vertex && fragment) program = glCreateProgram();
    if (program) {
        glAttachShader(program, vertex);
        glAttachShader(program, fragment);
#ifdef FEATHER_MOBILE_REPLAY
        glBindAttribLocation(program, 0, "a_pos");
#endif
        glLinkProgram(program);
        GLint linked = GL_FALSE;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked) {
            std::array<GLchar, 2048> info{};
            glGetProgramInfoLog(program, static_cast<GLsizei>(info.size()), nullptr, info.data());
            log::warn("Visual Filters shader link failed: {}", info.data());
            glDeleteProgram(program);
            program = 0;
        }
    }
    if (vertex) glDeleteShader(vertex);
    if (fragment) glDeleteShader(fragment);
    return program;
}

#ifdef FEATHER_MOBILE_REPLAY
struct Destination : es::Destination {
    Destination() { capture(); }
    void redirect(GLuint fbo) const { es::Destination::redirect(fbo, viewport[2], viewport[3]); }
};

#else
struct Destination {
    GLint draw = integer(GL_DRAW_FRAMEBUFFER_BINDING);
    GLint read = integer(GL_READ_FRAMEBUFFER_BINDING);
    std::array<GLint, 4> viewport{};
    std::array<GLint, 4> scissor{};

    Destination() {
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        if (offset()) glGetIntegerv(GL_SCISSOR_BOX, scissor.data());
    }

    bool offset() const { return viewport[0] || viewport[1]; }

    void redirect(GLuint fbo) const {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        gdopti::gpu::trackedPotatoViewport(0, 0, viewport[2], viewport[3]);
        if (offset()) gdopti::gpu::trackedPotatoScissor(scissor[0] - viewport[0], scissor[1] - viewport[1], scissor[2], scissor[3]);
    }

    void restore() const {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
        gdopti::gpu::trackedPotatoViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        if (offset()) gdopti::gpu::trackedPotatoScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
    }
};

#endif
struct ColorMask {
    std::array<GLboolean, 4> mask{};

    ColorMask() {
        glGetBooleanv(GL_COLOR_WRITEMASK, mask.data());
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }

    ~ColorMask() { glColorMask(mask[0], mask[1], mask[2], mask[3]); }
};

void clearTarget() {
    const ColorMask color;
    const bool scissor = glIsEnabled(GL_SCISSOR_TEST);
    const auto frontStencil = integer(GL_STENCIL_WRITEMASK);
    const auto backStencil = integer(GL_STENCIL_BACK_WRITEMASK);
    GLboolean depth = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depth);
    if (scissor) glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_TRUE);
    glStencilMask(~0u);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glStencilMaskSeparate(GL_FRONT, frontStencil);
    glStencilMaskSeparate(GL_BACK, backStencil);
    glDepthMask(depth);
    if (scissor) glEnable(GL_SCISSOR_TEST);
}

#ifdef GEODE_IS_WINDOWS
GLuint allocateColor(GLsizei width, GLsizei height) {
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return texture;
}

struct TextureUnits {
    GLint active = integer(GL_ACTIVE_TEXTURE);
    std::array<GLint, 2> bindings{};
    std::array<GLint, 2> samplers{};

    explicit TextureUnits(const std::array<GLuint, 2>& textures) {
        for (GLuint i = 0; i < textures.size(); ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            bindings[i] = integer(GL_TEXTURE_BINDING_2D);
            glGetIntegeri_v(GL_SAMPLER_BINDING, i, &samplers[i]);
            glBindSampler(i, 0);
            glBindTexture(GL_TEXTURE_2D, textures[i]);
        }
    }

    ~TextureUnits() {
        for (GLuint i = 0; i < bindings.size(); ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, bindings[i]);
            glBindSampler(i, samplers[i]);
        }
        glActiveTexture(active);
    }
};

struct CompositeState {
    static constexpr std::array capabilities{
        GL_DEPTH_TEST, GL_STENCIL_TEST, GL_CULL_FACE, GL_FRAMEBUFFER_SRGB, GL_COLOR_LOGIC_OP,
        GL_RASTERIZER_DISCARD, GL_DITHER, GL_MULTISAMPLE, GL_SAMPLE_ALPHA_TO_COVERAGE,
        GL_SAMPLE_ALPHA_TO_ONE, GL_SAMPLE_COVERAGE, GL_SAMPLE_MASK
    };
    std::array<GLboolean, capabilities.size()> enabled{};
    std::array<GLint, 2> polygonModes{};
    GLint program = integer(GL_CURRENT_PROGRAM);
    GLint vao = integer(GL_VERTEX_ARRAY_BINDING);
    GLboolean blend = glIsEnabled(GL_BLEND);
    ColorMask color;

    CompositeState() {
        for (size_t i = 0; i < capabilities.size(); ++i) {
            enabled[i] = glIsEnabled(capabilities[i]);
            if (enabled[i]) glDisable(capabilities[i]);
        }
        if (blend) glDisable(GL_BLEND);
        glGetIntegerv(GL_POLYGON_MODE, polygonModes.data());
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    }

    ~CompositeState() {
        glBindVertexArray(vao);
        glUseProgram(program);
        if (polygonModes[0] == polygonModes[1]) {
            glPolygonMode(GL_FRONT_AND_BACK, polygonModes[0]);
        } else {
            glPolygonMode(GL_FRONT, polygonModes[0]);
            glPolygonMode(GL_BACK, polygonModes[1]);
        }
        if (blend) glEnable(GL_BLEND);
        for (size_t i = 0; i < capabilities.size(); ++i) {
            if (enabled[i]) glEnable(capabilities[i]);
        }
    }
};

#endif
using Clock = std::chrono::steady_clock;

float advanceSmoothedGlobalTime() {
    static Clock::time_point lastTick{};
    static bool initialized = false;
    static float accum = 0.0f;
    const auto now = Clock::now();
    if (!initialized) {
        initialized = true;
        lastTick = now;
        return accum;
    }
    const float dt = std::chrono::duration<float>(now - lastTick).count();
    lastTick = now;

    accum += std::clamp(dt, 0.0f, 1.0f / 30.0f);
    return accum;
}

bool isPlayLayerWorldChild(PlayLayer& play, CCNode* child) {
    if (!child) return false;
    if (child == play.m_background ||
        child == play.m_middleground ||
        child == play.m_objectLayer ||
        child == play.m_inShaderObjectLayer ||
        child == play.m_aboveShaderObjectLayer ||
        child == play.m_shaderLayer ||
        child == play.m_groundLayer ||
        child == play.m_groundLayer2 ||
        child == play.m_glitterParticles ||
        child == play.m_flashNode ||
        child == play.m_audioEffectsLayer ||
        child == play.m_uiTriggerUI ||
        child == play.m_debugDrawNode ||
        child == play.m_debugDrawNode2 ||
        child == play.m_effectManager ||
        child == play.m_loadingLayer) {
        return true;
    }
#ifdef FEATHER_MOBILE_REPLAY
    if (play.m_gradientLayers) {
        for (auto [_, layer] : CCDictionaryExt<intptr_t, CCNode*>(play.m_gradientLayers)) {
            if (layer == child) return true;
        }
    }
    if (typeinfo_cast<ShaderLayer*>(child) ||
        typeinfo_cast<GJGroundLayer*>(child) ||
        typeinfo_cast<CCSpriteBatchNode*>(child) ||
        typeinfo_cast<CCParticleSystem*>(child)) {
        return true;
    }
#else
    if (typeinfo_cast<GJGradientLayer*>(child) ||
        typeinfo_cast<ShaderLayer*>(child) ||
        typeinfo_cast<GJGroundLayer*>(child) ||
        typeinfo_cast<GJMGLayer*>(child) ||
        typeinfo_cast<CCSpriteBatchNode*>(child) ||
        typeinfo_cast<CCParticleSystem*>(child)) {
        return true;
    }
#endif
    return child->getZOrder() < 0;
}

bool isPlayLayerUiChild(PlayLayer& play, CCNode* child) {
    if (!child || !child->isVisible()) return false;
#ifdef FEATHER_MOBILE_REPLAY
    if (gdopti::gpu::isWorldComposite(child)) return false;
#endif
    if (child == play.m_uiLayer || child == play.m_progressBar ||
        child == play.m_percentageLabel || child == play.m_attemptLabel ||
        child == play.m_infoLabel || child == play.m_statusLabel ||
        child == gdopti::miniStatsHud(play)) {
        return true;
    }
    if (typeinfo_cast<UILayer*>(child)) return true;
    return !isPlayLayerWorldChild(play, child);
}

std::array<int, 4> pendingExcludeRect{0, 0, 0, 0};

class VisualFilter {
public:
    bool configure(PlayLayer* layer, int mode, bool gameplayOnly, const gdopti::gpu::CustomEffect* custom) {
#ifdef GEODE_IS_ANDROID
        if (triangle_.stale()) *this = {};
#endif
        if (!program_ && !initialize()) return false;
        const bool nextHistory = (mode == diffGlitch) || (mode == customMode && custom && custom->diffGlitch > 0);
        if (needsHistory_ != nextHistory) releaseTarget();
        if (layer_ != layer || mode_ != mode || gameplayOnly_ != gameplayOnly) resetHistory();
        layer_ = layer;
        mode_ = mode;
        gameplayOnly_ = gameplayOnly;
        needsHistory_ = nextHistory;
        if (custom) custom_ = *custom;
        return true;
    }

    void release() {
#ifdef GEODE_IS_ANDROID
        if (triangle_.stale()) { *this = {}; return; }
#endif
        releaseTarget();
        if (program_) glDeleteProgram(program_);
#ifdef FEATHER_MOBILE_REPLAY
        triangle_.release();
#else
        if (vao_) glDeleteVertexArrays(1, &vao_);
#endif
        *this = {};
    }

    void resetHistory() {
        lastDiffTime_.reset();
        historyValid_ = false;
    }

    PlayLayer* layer() const { return layer_; }
    int mode() const { return mode_; }
    bool gameplayOnly() const { return gameplayOnly_; }
    bool hasFrame() const { return fbo_ != 0; }

    void restoreViewport() const {
#ifdef FEATHER_MOBILE_REPLAY
        if (capturing_ && integer(GL_FRAMEBUFFER_BINDING) == static_cast<GLint>(fbo_)) {
            glViewport(0, 0, width_, height_);
        }
#else
        if (capturing_ && integer(GL_DRAW_FRAMEBUFFER_BINDING) == static_cast<GLint>(fbo_)) {
            gdopti::gpu::trackedPotatoViewport(0, 0, width_, height_);
        }
#endif
    }

    template <class Visit>
    bool renderPlayLayer(PlayLayer& play, Visit visit) {
        if (capturing_ || !play.isVisible() || gdopti::gpu::isLivePixelDiffActive()) return false;
#if defined(GEODE_IS_WINDOWS) || defined(FEATHER_MOBILE_REPLAY)
        gdopti::gpu::flushParticles();
#endif
        const Destination destination;
        if (!resize(destination)) return false;

        if (needsHistory_) {
            const double t = play.m_gameState.m_levelTime;
            if (lastDiffTime_ && *lastDiffTime_ != t) {
                std::swap(frameColor_, prevColor_);
                historyValid_ = true;
            }
            lastDiffTime_ = t;
        }

        play.sortAllChildren();
        std::vector<CCNode*> uiOverlays;
        if (auto* children = play.getChildren()) {
            uiOverlays.reserve(16);
            for (auto* child : CCArrayExt<CCNode*>(children)) {
                if (isPlayLayerUiChild(play, child)) {
                    child->setVisible(false);
                    uiOverlays.push_back(child);
                }
            }
        }

        destination.redirect(fbo_);
        attachColor();
        clearTarget();
        capturing_ = true;
        visit();
#if defined(GEODE_IS_WINDOWS) || defined(FEATHER_MOBILE_REPLAY)
        gdopti::gpu::flushParticles();
#endif
        capturing_ = false;
        destination.restore();

        const float t = static_cast<float>(play.m_gameState.m_levelTime);
        const float audio = !play.m_isPaused ? FMODAudioEngine::get()->m_pulse1 : 0.0f;
        composite(destination.viewport, t, audio, {0, 0, 0, 0});

        if (!uiOverlays.empty()) {
            kmGLPushMatrix();
            play.transform();
            for (auto* child : uiOverlays) {
                child->setVisible(true);
                child->visit();
            }
            kmGLPopMatrix();
        }
        return true;
    }

#ifdef FEATHER_MOBILE_REPLAY
    bool capturing() const { return capturing_; }

    template <class Visit>
    bool renderScene(Visit visit) {
        const Destination destination;
        if (!resize(destination)) return false;
        const float t = advanceSmoothedGlobalTime();
        auto* play = PlayLayer::get();
        if (needsHistory_) {
            const double stamp = play ? play->m_gameState.m_levelTime : static_cast<double>(t);
            if (lastDiffTime_ && *lastDiffTime_ != stamp) {
                std::swap(frameColor_, prevColor_);
                historyValid_ = true;
            }
            lastDiffTime_ = stamp;
        }

        pendingExcludeRect = {};
        gdopti::gpu::flushParticles();
        destination.redirect(fbo_);
        attachColor();
        clearTarget();
        capturing_ = true;
        visit();
        gdopti::gpu::flushParticles();
        capturing_ = false;
        destination.restore();

        auto* fmod = FMODAudioEngine::get();
        const float audio = fmod && (!play || !play->m_isPaused) ? fmod->m_pulse1 : 0.0f;
        composite(destination.viewport, t, audio, pendingExcludeRect);
        return true;
    }

    unsigned renderPreview(const gdopti::gpu::CustomEffect& effect, bool hasEffect, int width, int height,
                           const std::function<void()>& drawStage) {
        if (width <= 0 || height <= 0 || !drawStage || (!program_ && !initialize())) return 0;
        needsHistory_ = true;
        mode_ = customMode;
        custom_ = effect;
        const Destination destination;
        if (!resizeDims(width, height, destination.draw)) return 0;
        if (!output_) {
            glGenTextures(1, &output_);
            if (!es::allocateColor(output_, width, height, GL_LINEAR)) {
                releaseTarget();
                return 0;
            }
        }
        if (lastDiffTime_) {
            std::swap(frameColor_, prevColor_);
            historyValid_ = true;
        }
        const float t = advanceSmoothedGlobalTime();
        lastDiffTime_ = t;
        const auto* fmod = FMODAudioEngine::get();
        float audio = fmod ? fmod->m_pulse1 : 0.0f;
        if (audio < 0.02f) audio = std::pow(1.0f - std::fmod(t * (128.0f / 60.0f), 1.0f), 3.0f) * 0.85f;

        std::array<GLfloat, 4> clear{};
        glGetFloatv(GL_COLOR_CLEAR_VALUE, clear.data());
        const auto scissor = glIsEnabled(GL_SCISSOR_TEST);
        const auto blend = glIsEnabled(GL_BLEND);
        const auto src = integer(GL_BLEND_SRC_RGB), dst = integer(GL_BLEND_DST_RGB);
        const auto srcAlpha = integer(GL_BLEND_SRC_ALPHA), dstAlpha = integer(GL_BLEND_DST_ALPHA);
        const auto active = integer(GL_ACTIVE_TEXTURE), program = integer(GL_CURRENT_PROGRAM);
        const auto vao = integer(es::vaoBinding), buffer = integer(GL_ARRAY_BUFFER_BINDING);
        glActiveTexture(GL_TEXTURE0);
        const auto texture = integer(GL_TEXTURE_BINDING_2D);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        attachColor();
        glViewport(0, 0, width, height);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.08f, 0.25f, 0.65f, 1.0f);
        clearTarget();
        glEnable(GL_BLEND);
        ccGLBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        kmGLPushMatrix();
        kmGLLoadIdentity();
        ccGLBindVAO(0);
        drawStage();
        kmGLPopMatrix();

        if (hasEffect) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, output_, 0);
            attachedColor_ = output_;
            composite({0, 0, width, height}, t, audio, {});
        }

        destination.restore();
        glClearColor(clear[0], clear[1], clear[2], clear[3]);
        ccGLBindVAO(vao);
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        ccGLUseProgram(program);
        ccGLBindTexture2D(texture);
        glActiveTexture(active);
        ccGLBlendFunc(src, dst);
        glBlendFuncSeparate(src, dst, srcAlpha, dstAlpha);
        if (blend) glEnable(GL_BLEND);
        else glDisable(GL_BLEND);
        if (scissor) glEnable(GL_SCISSOR_TEST);
        return hasEffect ? output_ : frameColor_;
    }

#else
    void applyToBackbuffer(CCEGLView& view) {
        const auto exclude = pendingExcludeRect;
        pendingExcludeRect = {0, 0, 0, 0};
        if (capturing_ || mode_ == 0 || gdopti::gpu::isLivePixelDiffActive() || !glBlitFramebuffer) return;
        gdopti::gpu::flushParticles();

        const auto frameSize = view.getFrameSize();
        const GLsizei width = static_cast<GLsizei>(frameSize.width + 0.5f);
        const GLsizei height = static_cast<GLsizei>(frameSize.height + 0.5f);
        if (width <= 0 || height <= 0) return;

        const GLint savedDraw = integer(GL_DRAW_FRAMEBUFFER_BINDING);
        const GLint savedRead = integer(GL_READ_FRAMEBUFFER_BINDING);
        const GLint savedReadBuf = integer(GL_READ_BUFFER);
        std::array<GLint, 4> savedViewport{};
        glGetIntegerv(GL_VIEWPORT, savedViewport.data());
        const GLboolean savedScissor = glIsEnabled(GL_SCISSOR_TEST);

        if (!resizeDims(width, height, savedDraw)) return;

        const float t = advanceSmoothedGlobalTime();
        PlayLayer* play = PlayLayer::get();
        if (needsHistory_) {
            const double stamp = play ? play->m_gameState.m_levelTime : static_cast<double>(t);
            if (lastDiffTime_ && *lastDiffTime_ != stamp) {
                std::swap(frameColor_, prevColor_);
                historyValid_ = true;
            }
            lastDiffTime_ = stamp;
        }

        if (savedScissor) glDisable(GL_SCISSOR_TEST);

        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glReadBuffer(GL_BACK);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
        attachColor();
        glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);

        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glViewport(0, 0, width, height);
        float audio = 0.0f;
        if (auto* fmod = FMODAudioEngine::get()) {
            if (!play || !play->m_isPaused) audio = fmod->m_pulse1;
        }
        composite({0, 0, width, height}, t, audio, exclude);

        glBindFramebuffer(GL_READ_FRAMEBUFFER, savedRead);
        glReadBuffer(savedReadBuf);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, savedDraw);
        glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]);
        if (savedScissor) glEnable(GL_SCISSOR_TEST);
    }

#endif
private:
    bool initialize() {
#ifdef GEODE_IS_WINDOWS
        if (!glCreateShader || !glGetIntegeri_v || !glBindSampler || !glBlitFramebuffer ||
            integer(GL_MAJOR_VERSION) * 10 + integer(GL_MINOR_VERSION) < 33) {
            log::warn("Visual Filters require OpenGL 3.3");
            return false;
        }
#endif
        program_ = createProgram();
        if (!program_) return false;
#ifdef FEATHER_MOBILE_REPLAY
        frameSize_ = glGetUniformLocation(program_, "frameSize");
        if (!triangle_.initialize()) {
#else
        glGenVertexArrays(1, &vao_);
        if (!vao_) {
#endif
            release();
            return false;
        }
        origin_ = glGetUniformLocation(program_, "origin");
        excludeRect_ = glGetUniformLocation(program_, "excludeRect");
        modeUniform_ = glGetUniformLocation(program_, "mode");
        time_ = glGetUniformLocation(program_, "time");
        pulse_ = glGetUniformLocation(program_, "pulse");
        history_ = glGetUniformLocation(program_, "hasHistory");
        customALoc_ = glGetUniformLocation(program_, "customA");
        customBLoc_ = glGetUniformLocation(program_, "customB");
        customCLoc_ = glGetUniformLocation(program_, "customC");
        customDLoc_ = glGetUniformLocation(program_, "customD");
        const auto savedProgram = integer(GL_CURRENT_PROGRAM);
        glUseProgram(program_);
        glUniform1i(glGetUniformLocation(program_, "frame"), 0);
        glUniform1i(glGetUniformLocation(program_, "previousFrame"), 1);
        glUseProgram(savedProgram);
        return true;
    }

    void releaseTarget() {
#ifdef FEATHER_MOBILE_REPLAY
        if (output_) ccGLDeleteTexture(std::exchange(output_, 0));
#else
        if (fbo_ || depthStencil_ || frameColor_ || prevColor_) {
            if (fbo_) {
                const auto previousDraw = integer(GL_DRAW_FRAMEBUFFER_BINDING);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
                glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
                glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previousDraw == static_cast<GLint>(fbo_) ? 0 : previousDraw);
            }
            if (gdopti::gl::MemoryBarrier) gdopti::gl::MemoryBarrier(GL_ALL_BARRIER_BITS);
            glFlush();
        }
#endif
        if (fbo_) glDeleteFramebuffers(1, &fbo_);
        if (depthStencil_) glDeleteRenderbuffers(1, &depthStencil_);
#ifdef FEATHER_MOBILE_REPLAY
        if (frameColor_) ccGLDeleteTexture(frameColor_);
        if (prevColor_) ccGLDeleteTexture(prevColor_);
#else
        if (frameColor_) glDeleteTextures(1, &frameColor_);
        if (prevColor_) glDeleteTextures(1, &prevColor_);
#endif
        fbo_ = depthStencil_ = frameColor_ = prevColor_ = attachedColor_ = 0;
        width_ = height_ = 0;
        resetHistory();
    }

    void attachColor() {
        if (attachedColor_ == frameColor_) return;
#ifdef FEATHER_MOBILE_REPLAY
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, frameColor_, 0);
#else
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, frameColor_, 0);
#endif
        attachedColor_ = frameColor_;
    }

    bool resize(const Destination& destination) {
        return resizeDims(destination.viewport[2], destination.viewport[3], destination.draw);
    }

    bool resizeDims(GLsizei width, GLsizei height, GLint restoreDraw) {
#ifdef GEODE_IS_ANDROID
        if (triangle_.stale()) return false;
#endif
        if (width == width_ && height == height_) return fbo_ != 0;
        releaseTarget();
        width_ = width;
        height_ = height;
        if (width <= 0 || height <= 0) return false;

#ifdef FEATHER_MOBILE_REPLAY
#ifdef GEODE_IS_MACOS
        const auto restoreRead = integer(GL_READ_FRAMEBUFFER_BINDING);
#elif defined(GEODE_IS_ANDROID)
        const auto restoreRead = es::api().major >= 3 ? integer(GL_READ_FRAMEBUFFER_BINDING) : restoreDraw;
#endif
        glGenFramebuffers(1, &fbo_);
        glGenRenderbuffers(1, &depthStencil_);
        glGenTextures(1, &frameColor_);
        if (needsHistory_) glGenTextures(1, &prevColor_);
        bool complete = fbo_ && depthStencil_ && es::allocateColor(frameColor_, width, height, GL_LINEAR) &&
            (!needsHistory_ || es::allocateColor(prevColor_, width, height, GL_LINEAR));
        if (complete) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
            attachColor();
            complete = es::attachDepth(depthStencil_, width, height);
            glBindFramebuffer(GL_FRAMEBUFFER, restoreDraw);
#if defined(GEODE_IS_MACOS) || defined(GEODE_IS_ANDROID)
            if (restoreRead != restoreDraw) glBindFramebuffer(GL_READ_FRAMEBUFFER, restoreRead);
#endif
        }
#else
        const auto texture = integer(GL_TEXTURE_BINDING_2D);
        const auto unpackBuffer = integer(GL_PIXEL_UNPACK_BUFFER_BINDING);
        const auto renderbuffer = integer(GL_RENDERBUFFER_BINDING);
        if (unpackBuffer) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        frameColor_ = allocateColor(width, height);
        if (needsHistory_) prevColor_ = allocateColor(width, height);
        if (unpackBuffer) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, unpackBuffer);
        glBindTexture(GL_TEXTURE_2D, texture);

        glGenRenderbuffers(1, &depthStencil_);
        glBindRenderbuffer(GL_RENDERBUFFER, depthStencil_);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
        glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
        glGenFramebuffers(1, &fbo_);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthStencil_);
        bool complete = fbo_ && frameColor_ && depthStencil_;
        if (complete && needsHistory_) {
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, prevColor_, 0);
            complete = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        }
        if (complete) {
            attachColor();
            complete = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        }
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, restoreDraw);
#endif
        if (!complete) {
            log::warn("Visual Filters could not allocate a {} x {} framebuffer", width, height);
            releaseTarget();
            width_ = width;
            height_ = height;
        }
        return complete;
    }

    void composite(const std::array<GLint, 4>& viewport, float t, float audio,
                   const std::array<int, 4>& exclude) const {
#ifdef FEATHER_MOBILE_REPLAY
        const es::CompositeState state(frameColor_, historyValid_ ? prevColor_ : frameColor_);
        glUseProgram(program_);
        glUniform2f(frameSize_, width_, height_);
        glUniform2f(origin_, viewport[0], viewport[1]);
        glUniform4f(excludeRect_, exclude[0], exclude[1], exclude[2], exclude[3]);
#else
        const CompositeState state;
        const TextureUnits textures({frameColor_, historyValid_ ? prevColor_ : frameColor_});
        glUseProgram(program_);
        glUniform2i(origin_, viewport[0], viewport[1]);
        glUniform4i(excludeRect_, exclude[0], exclude[1], exclude[2], exclude[3]);
#endif
        glUniform1i(modeUniform_, mode_);
        glUniform1f(time_, t);
        glUniform1f(pulse_, (mode_ == acidRainbow || mode_ == customMode) ? audio : 0.0f);
        glUniform1i(history_, historyValid_);
        if (mode_ == customMode) {
            glUniform4f(customALoc_, custom_.hueShift / 360.f, custom_.rainbowSpeed / 100.f,
                        custom_.saturation / 100.f, custom_.contrast / 100.f);
            glUniform4f(customBLoc_, static_cast<float>(custom_.palette), custom_.invert ? 1.f : 0.f,
                        custom_.waveHeight / 100.f, custom_.waveSpeed / 100.f);
            glUniform4f(customCLoc_, custom_.chromatic / 100.f, custom_.diffGlitch / 100.f,
                        custom_.pixelate / 100.f, custom_.neonEdge / 100.f);
            glUniform4f(customDLoc_, custom_.scanlines / 100.f, custom_.vignette / 100.f,
                        custom_.grain / 100.f, custom_.audioReact / 100.f);
        }
#ifdef FEATHER_MOBILE_REPLAY
        triangle_.draw();
#else
        glBindVertexArray(vao_);
        glDrawArrays(GL_TRIANGLES, 0, 3);
#endif
    }

    PlayLayer* layer_ = nullptr;
    int mode_ = 0;
    bool gameplayOnly_ = true;
    bool needsHistory_ = false;
    gdopti::gpu::CustomEffect custom_{};
#ifdef FEATHER_MOBILE_REPLAY
    es::Triangle triangle_;
    GLuint program_ = 0, output_ = 0;
    GLint frameSize_ = -1;
#else
    GLuint program_ = 0, vao_ = 0;
#endif
    GLint origin_ = -1, excludeRect_ = -1, modeUniform_ = -1, time_ = -1, pulse_ = -1, history_ = -1;
    GLint customALoc_ = -1, customBLoc_ = -1, customCLoc_ = -1, customDLoc_ = -1;
    GLuint fbo_ = 0, depthStencil_ = 0, frameColor_ = 0, prevColor_ = 0, attachedColor_ = 0;
    GLsizei width_ = 0, height_ = 0;
    std::optional<double> lastDiffTime_;
    bool capturing_ = false, historyValid_ = false;
};

VisualFilter filter;
std::string activeFilterLabel;

std::array<Hook*, 3> hooks{};
#ifdef GEODE_IS_WINDOWS
using SettingNodeUpdateStateFn = void(SettingNodeV3*, CCNode*);
SettingNodeUpdateStateFn* nativeSettingNodeUpdateState = nullptr;
#endif
bool gpuCapabilitiesProbed = false;

void probeGpuSupportFlags() {
    if (gpuCapabilitiesProbed) return;
    auto* mod = Mod::get();
    if (!mod) return;
#ifdef FEATHER_MOBILE_REPLAY
    const bool gpuReplaySupported = gdopti::gpu::ComputeBackend::capabilities().supported;
    constexpr bool visualFiltersSupported = true;
#else
    gdopti::gl::init();
    const auto& caps = gdopti::gl::capabilities();
    const bool gpuReplaySupported = caps.computeSupported;
    if (gpuReplaySupported && mod->getSettingValue<bool>("enabled")) gdopti::gpu::prewarmUtilityPrograms();
    const bool visualFiltersSupported = caps.major > 3 || (caps.major == 3 && caps.minor >= 3);
#endif
    mod->setSavedValue<bool>("gpu-replay-supported", gpuReplaySupported);
    mod->setSavedValue<bool>("visual-filters-supported", visualFiltersSupported);
    gpuCapabilitiesProbed = true;
}

#ifdef GEODE_IS_WINDOWS
void settingNodeUpdateStateHook(SettingNodeV3* self, CCNode* invoker) {
    nativeSettingNodeUpdateState(self, invoker);
    if (!self) return;
    auto* mod = Mod::get();
    auto setting = self->getSetting();
    if (!mod || !setting || setting->getModID() != mod->getID()) return;
    if (setting->shouldEnable() || !mod->getSettingValue<bool>("enabled")) return;
    auto* status = self->getStatusLabel();
    if (!status) return;
    const auto key = setting->getKey();
    const bool gpuReplaySupported = mod->getSavedValue<bool>("gpu-replay-supported", true);
    const bool visualFiltersSupported = mod->getSavedValue<bool>("visual-filters-supported", true);
    if ((key == "renderer-mode" || key == "live-pixel-diff") && !gpuReplaySupported) {
        status->setText("Requires an OpenGL 4.3+ GPU");
    } else if ((key == "visual-filter" || key == "visual-filter-gameplay-only" || key == "effect-studio") &&
               !visualFiltersSupported) {
        status->setText("Requires an OpenGL 3.3+ GPU");
    }
}

#endif
void registerHook(auto& modification, size_t index) {
    for (auto& [name, hook] : modification.m_hooks) {
        hook->setAutoEnable(false);
        hooks[index] = hook.get();
    }
}

void setHookEnabled(size_t index, bool enabled) {
    auto* hook = hooks[index];
    if (!hook || hook->isEnabled() == enabled) return;
    if (auto res = hook->toggle(enabled); res.isErr()) {
        log::warn("Visual Filters could not toggle {}: {}", hook->getDisplayName(), res.unwrapErr());
    }
}

bool resolveFilter(std::string_view name, int& outMode, const gdopti::gpu::CustomEffect*& outCustom, std::string& outLabel) {
    outMode = 0;
    outCustom = nullptr;
    outLabel.clear();
    if (name.empty() || name == "Off") return false;
    const auto builtIn = std::ranges::find(gdopti::gpu::kBuiltInFilterNames, name);
    if (builtIn != gdopti::gpu::kBuiltInFilterNames.begin() && builtIn != gdopti::gpu::kBuiltInFilterNames.end()) {
        outMode = static_cast<int>(builtIn - gdopti::gpu::kBuiltInFilterNames.begin());
        outLabel = std::string(*builtIn);
        return true;
    }
    if (const auto* custom = gdopti::gpu::findCustomEffect(name)) {
        outMode = customMode;
        outCustom = custom;
        outLabel = custom->name;
        return true;
    }
    return false;
}

void disableAllFilterHooks() {
    setHookEnabled(0, false);
    setHookEnabled(1, false);
    setHookEnabled(2, false);
    activeFilterLabel.clear();
    if (filter.mode() != 0 || filter.hasFrame()) filter.release();
}

void applyFilterState(PlayLayer* layer, std::string_view name, bool gameplayOnly) {
    int mode = 0;
    const gdopti::gpu::CustomEffect* custom = nullptr;
    std::string label;
    const bool active = !gdopti::gpu::isLivePixelDiffActive() && resolveFilter(name, mode, custom, label);
    if (!active || (gameplayOnly && !layer)) {
        disableAllFilterHooks();
        return;
    }
    if (!filter.configure(layer, mode, gameplayOnly, custom)) {
        disableAllFilterHooks();
        return;
    }
    activeFilterLabel = std::move(label);
    setHookEnabled(0, gameplayOnly);
#ifdef FEATHER_MOBILE_REPLAY
    setHookEnabled(1, true);
#else
    setHookEnabled(1, gameplayOnly);
#endif
    setHookEnabled(2, !gameplayOnly);
}

#ifdef FEATHER_MOBILE_REPLAY
class FilterPreviewRenderer : public VisualFilter {
public:
    unsigned render(const gdopti::gpu::CustomEffect& effect, bool hasEffect, int width, int height,
                    const std::function<void()>& drawStage) {
        return renderPreview(effect, hasEffect, width, height, drawStage);
    }
};

#else
class FilterPreviewRenderer {
public:
    unsigned render(const gdopti::gpu::CustomEffect& effect, bool hasEffect, int width, int height,
                    const std::function<void()>& drawStage) {
        if (width <= 0 || height <= 0 || !drawStage) return 0;
        if (!ensureInit(width, height)) return 0;

        const GLint savedDraw = integer(GL_DRAW_FRAMEBUFFER_BINDING);
        const GLint savedRead = integer(GL_READ_FRAMEBUFFER_BINDING);
        std::array<GLint, 4> savedViewport{};
        glGetIntegerv(GL_VIEWPORT, savedViewport.data());
        std::array<GLfloat, 4> savedClear{};
        glGetFloatv(GL_COLOR_CLEAR_VALUE, savedClear.data());
        const GLint savedSrcRgb = integer(GL_BLEND_SRC_RGB);
        const GLint savedDstRgb = integer(GL_BLEND_DST_RGB);
        const GLint savedSrcAlpha = integer(GL_BLEND_SRC_ALPHA);
        const GLint savedDstAlpha = integer(GL_BLEND_DST_ALPHA);
        const GLboolean savedScissor = glIsEnabled(GL_SCISSOR_TEST);
        const CompositeState state;
        const TextureUnits textures({srcColor_, prevValid_ ? prevColor_ : srcColor_});

        if (savedScissor) glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, width_, height_);

        const float t = advanceSmoothedGlobalTime();
        float audio = 0.0f;
        if (auto* fmod = FMODAudioEngine::get()) audio = fmod->m_pulse1;
        if (audio < 0.02f) {
            const float beatPhase = std::fmod(t * (128.0f / 60.0f), 1.0f);
            audio = std::pow(1.0f - beatPhase, 3.0f) * 0.85f;
        }

        if (hasFrame_) {
            std::swap(srcColor_, prevColor_);
            prevValid_ = true;
        }

        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, srcColor_, 0);
        glClearColor(0.08f, 0.25f, 0.65f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

        kmGLPushMatrix();
        kmGLLoadIdentity();
        ccGLBindVAO(0);
        drawStage();
        kmGLPopMatrix();
        hasFrame_ = true;

        GLuint resultTex = srcColor_;
        if (hasEffect) {

            glDisable(GL_BLEND);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, outColor_, 0);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, srcColor_);
            glBindSampler(0, 0);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, prevValid_ ? prevColor_ : srcColor_);
            glBindSampler(1, 0);

            glUseProgram(filterProgram_);
            glUniform2i(origin_, 0, 0);
            glUniform4i(excludeRect_, 0, 0, 0, 0);
            glUniform1i(modeUniform_, customMode);
            glUniform1f(time_, t);
            glUniform1f(pulse_, audio);
            glUniform1i(history_, prevValid_ ? 1 : 0);
            glUniform4f(customALoc_, effect.hueShift / 360.f, effect.rainbowSpeed / 100.f,
                        effect.saturation / 100.f, effect.contrast / 100.f);
            glUniform4f(customBLoc_, static_cast<float>(effect.palette), effect.invert ? 1.f : 0.f,
                        effect.waveHeight / 100.f, effect.waveSpeed / 100.f);
            glUniform4f(customCLoc_, effect.chromatic / 100.f, effect.diffGlitch / 100.f,
                        effect.pixelate / 100.f, effect.neonEdge / 100.f);
            glUniform4f(customDLoc_, effect.scanlines / 100.f, effect.vignette / 100.f,
                        effect.grain / 100.f, effect.audioReact / 100.f);
            glBindVertexArray(vao_);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            resultTex = outColor_;
        }

        glClearColor(savedClear[0], savedClear[1], savedClear[2], savedClear[3]);
        glBlendFuncSeparate(savedSrcRgb, savedDstRgb, savedSrcAlpha, savedDstAlpha);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, savedDraw);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, savedRead);
        glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]);
        if (savedScissor) glEnable(GL_SCISSOR_TEST);
        ccGLBindTexture2D(0);
        ccGLUseProgram(0);
        return resultTex;
    }

    void release() {
        if (fbo_) glDeleteFramebuffers(1, &fbo_);
        if (srcColor_) glDeleteTextures(1, &srcColor_);
        if (prevColor_) glDeleteTextures(1, &prevColor_);
        if (outColor_) glDeleteTextures(1, &outColor_);
        if (filterProgram_) glDeleteProgram(filterProgram_);
        if (vao_) glDeleteVertexArrays(1, &vao_);
        *this = {};
    }

private:
    bool ensureInit(int width, int height) {
        if (!glCreateShader || !glGetIntegeri_v || !glBindSampler ||
            integer(GL_MAJOR_VERSION) * 10 + integer(GL_MINOR_VERSION) < 33) {
            return false;
        }
        if (!filterProgram_) {
            filterProgram_ = createProgram();
            if (!filterProgram_) return false;
            origin_ = glGetUniformLocation(filterProgram_, "origin");
            excludeRect_ = glGetUniformLocation(filterProgram_, "excludeRect");
            modeUniform_ = glGetUniformLocation(filterProgram_, "mode");
            time_ = glGetUniformLocation(filterProgram_, "time");
            pulse_ = glGetUniformLocation(filterProgram_, "pulse");
            history_ = glGetUniformLocation(filterProgram_, "hasHistory");
            customALoc_ = glGetUniformLocation(filterProgram_, "customA");
            customBLoc_ = glGetUniformLocation(filterProgram_, "customB");
            customCLoc_ = glGetUniformLocation(filterProgram_, "customC");
            customDLoc_ = glGetUniformLocation(filterProgram_, "customD");
            const auto savedProg = integer(GL_CURRENT_PROGRAM);
            glUseProgram(filterProgram_);
            glUniform1i(glGetUniformLocation(filterProgram_, "frame"), 0);
            glUniform1i(glGetUniformLocation(filterProgram_, "previousFrame"), 1);
            glUseProgram(savedProg);
        }
        if (!vao_) {
            glGenVertexArrays(1, &vao_);
            if (!vao_) return false;
        }
        if (width != width_ || height != height_ || !fbo_) {
            if (fbo_) glDeleteFramebuffers(1, &fbo_);
            if (srcColor_) glDeleteTextures(1, &srcColor_);
            if (prevColor_) glDeleteTextures(1, &prevColor_);
            if (outColor_) glDeleteTextures(1, &outColor_);
            fbo_ = srcColor_ = prevColor_ = outColor_ = 0;
            hasFrame_ = prevValid_ = false;
            width_ = width;
            height_ = height;

            const auto tex = integer(GL_TEXTURE_BINDING_2D);
            const auto unpack = integer(GL_PIXEL_UNPACK_BUFFER_BINDING);
            if (unpack) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            srcColor_ = allocateColor(width_, height_);
            prevColor_ = allocateColor(width_, height_);
            outColor_ = allocateColor(width_, height_);
            if (unpack) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, unpack);
            glBindTexture(GL_TEXTURE_2D, tex);

            const auto prevDraw = integer(GL_DRAW_FRAMEBUFFER_BINDING);
            glGenFramebuffers(1, &fbo_);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, outColor_, 0);
            const bool ok = fbo_ && srcColor_ && prevColor_ && outColor_ &&
                            glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, prevDraw);
            if (!ok) {
                release();
                return false;
            }
        }
        return true;
    }

    GLuint filterProgram_ = 0, vao_ = 0;
    GLint origin_ = -1, excludeRect_ = -1, modeUniform_ = -1, time_ = -1, pulse_ = -1, history_ = -1;
    GLint customALoc_ = -1, customBLoc_ = -1, customCLoc_ = -1, customDLoc_ = -1;
    GLuint fbo_ = 0, srcColor_ = 0, prevColor_ = 0, outColor_ = 0;
    GLsizei width_ = 0, height_ = 0;
    bool hasFrame_ = false, prevValid_ = false;
};

#endif
FilterPreviewRenderer previewRenderer;
}

unsigned gdopti::gpu::renderFilterPreview(const CustomEffect& effect, bool hasEffect, int width, int height,
                                          const std::function<void()>& drawStage) {
    return previewRenderer.render(effect, hasEffect, width, height, drawStage);
}

void gdopti::gpu::releaseFilterPreview() {
    previewRenderer.release();
}

void gdopti::gpu::excludeRectFromGlobalVisualFilter(int x0, int y0, int x1, int y1) {
    pendingExcludeRect = {x0, y0, x1, y1};
}

class $modify(VisualFilterVisit, GJBaseGameLayer) {
    static void onModify(auto& self) { registerHook(self, 0); }

    void visit() {
        if (filter.gameplayOnly() && static_cast<GJBaseGameLayer*>(filter.layer()) == this &&
            filter.renderPlayLayer(*filter.layer(), [this] { GJBaseGameLayer::visit(); })) {
            return;
        }
        GJBaseGameLayer::visit();
    }
};

#ifdef FEATHER_MOBILE_REPLAY

class $modify(VisualFilterSceneVisit, CCNode) {
    static void onModify(auto& self) { registerHook(self, 2); }

    void visit() {
        if (!filter.capturing() && !filter.gameplayOnly() && filter.mode() &&
            static_cast<CCNode*>(this) == CCDirector::get()->getRunningScene() &&
            filter.renderScene([this] { CCNode::visit(); })) return;
        CCNode::visit();
    }
};

#else

class $modify(VisualFilterSwapBuffers, CCEGLView) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("cocos2d::CCEGLView::swapBuffers", Priority::Last);
        registerHook(self, 2);
    }

    void swapBuffers() {
        if (!filter.gameplayOnly() && filter.mode() != 0) {
            filter.applyToBackbuffer(*this);
        }
        CCEGLView::swapBuffers();
    }
};

#endif
class $modify(VisualFilterMenuProbe, MenuLayer) {
    bool init() {
        probeGpuSupportFlags();
        const bool ok = MenuLayer::init();
        gdopti::gpu::refreshGlobalVisualFilter();
        return ok;
    }
};

class $modify(VisualFilterRenderTextureEnd, CCRenderTexture) {
    static void onModify(auto& self) { registerHook(self, 1); }

    void end() {
        CCRenderTexture::end();
        filter.restoreViewport();
    }
};

std::string_view gdopti::gpu::setVisualFilter(PlayLayer& layer, std::string_view name) {
    const auto* mod = Mod::get();
    const bool gameplayOnly = !mod || mod->getSettingValue<bool>("visual-filter-gameplay-only");
    if (name == "Off" && !gameplayOnly) {

        const bool enabled = mod && mod->getSettingValue<bool>("enabled");
        const auto globalName = enabled ? gdopti::gpu::activeVisualFilterSetting() : std::string{"Off"};
        applyFilterState(nullptr, globalName, false);
        return {};
    }
    applyFilterState(&layer, name, gameplayOnly);
    return activeFilterLabel;
}

void gdopti::gpu::refreshGlobalVisualFilter() {
    const auto* mod = Mod::get();
    if (!mod) return;
    const bool enabled = mod->getSettingValue<bool>("enabled");
    const bool gameplayOnly = mod->getSettingValue<bool>("visual-filter-gameplay-only");
    const auto name = enabled ? gdopti::gpu::activeVisualFilterSetting() : std::string{"Off"};
    PlayLayer* play = PlayLayer::get();
    applyFilterState(play, name, gameplayOnly);
}

void gdopti::gpu::resetVisualFilterHistory(const PlayLayer& layer) {
    if (filter.layer() == &layer) filter.resetHistory();
}

bool gdopti::gpu::visualFilterHasFrame(const PlayLayer& layer) {
    return (filter.layer() == &layer || !filter.gameplayOnly()) && filter.hasFrame();
}

$execute {
#ifdef FEATHER_MOBILE_REPLAY
    probeGpuSupportFlags();
#else
    if (auto* mod = Mod::get()) {
        if (!mod->hasSavedValue("gpu-replay-supported")) mod->setSavedValue<bool>("gpu-replay-supported", true);
        if (!mod->hasSavedValue("visual-filters-supported")) mod->setSavedValue<bool>("visual-filters-supported", true);
    }
    if (auto* geodeMod = GetModuleHandleW(L"Geode.dll")) {
        constexpr auto kUpdateStateSymbol = "?updateState@SettingNodeV3@geode@@UEAAXPEAVCCNode@cocos2d@@@Z";
        if (auto* address = GetProcAddress(geodeMod, kUpdateStateSymbol)) {
            nativeSettingNodeUpdateState = reinterpret_cast<SettingNodeUpdateStateFn*>(address);
            if (auto hook = Mod::get()->hook(
                    reinterpret_cast<void*>(address),
                    &settingNodeUpdateStateHook,
                    "SettingNodeV3::updateState");
                hook.isErr()) {
                log::warn("Visual Filters could not hook SettingNodeV3::updateState: {}", hook.unwrapErr());
            }
        }
    }
#endif
    const auto refreshSoon = [] {
        Loader::get()->queueInMainThread([] { gdopti::gpu::refreshGlobalVisualFilter(); });
    };
    listenForSettingChanges<bool>("enabled", [refreshSoon](bool) { refreshSoon(); });
    listenForSettingChanges<bool>("visual-filter-gameplay-only", [refreshSoon](bool) { refreshSoon(); });
    gdopti::gpu::onVisualFilterConfigChanged(refreshSoon);
}
