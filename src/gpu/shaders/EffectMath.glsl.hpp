

#pragma once

#include <string>

namespace gdopti::gpu::shaders {

inline void appendEffectMath(std::string& source, bool fp32) {
    source += R"GLSL(
#if defined(GDOPTI_ENTER) || defined(GDOPTI_AREA)
float effectProgress(float distance, float length, float deadzone) {
)GLSL";
    source += fp32 ? "    precise float fraction = distance / float(int(length));\n"
                   : R"GLSL(    // Keep GD's float round trip after each division. GLSL float division can
    // round differently from SSE divss and change the final color byte.
    precise float fraction = float(double(distance) / double(float(int(length))));
)GLSL";
    source += R"GLSL(    if (deadzone == 0.0) return clamp(fraction, 0.0, 1.0);
    precise float numerator = fraction - deadzone;
    precise float denominator = 1.0 - deadzone;
)GLSL";
    source += fp32 ? "    return clamp(numerator / denominator, 0.0, 1.0);\n"
                   : "    return clamp(float(double(numerator) / double(denominator)), 0.0, 1.0);\n";
    source += R"GLSL(}

float enterBounce(float time) {
    precise float t = time;
    float added = 0.0;
    // GD compares a promoted float with double breakpoints.
)GLSL";
    source += fp32 ? "    if (time >= 2.5 / 2.75) {\n"
                   : "    if (double(time) >= 2.5LF / 2.75LF) {\n";
    source += R"GLSL(        t -= 2.625 / 2.75;
        added = 0.984375;
)GLSL";
    source += fp32 ? "    } else if (time >= 2.0 / 2.75) {\n"
                   : "    } else if (double(time) >= 2.0LF / 2.75LF) {\n";
    source += R"GLSL(        t -= 2.25 / 2.75;
        added = 0.9375;
)GLSL";
    source += fp32 ? "    } else if (time >= 1.0 / 2.75) {\n"
                   : "    } else if (double(time) >= 1.0LF / 2.75LF) {\n";
    source += R"GLSL(        t -= 1.5 / 2.75;
        added = 0.75;
    }
    precise float sq = (t * 7.5625) * t;
    precise float result = sq + added;
    return result;
}

float easeDirect(float progress, float easing, float rate) {
    // GD evaluates these modes directly instead of using its interpolation table.
    if (easing == -3.0) {
        // A native float sqrt can round one ULP away from GD's powf(x, 0.5f).
)GLSL";
    source += fp32 ? "        if (rate <= 0.0 || rate == 2.0) return sqrt(progress);\n"
                   : "        if (rate <= 0.0 || rate == 2.0) return float(sqrt(double(progress)));\n";
    source += R"GLSL(
        return pow(progress, 1.0 / rate);
    }
    if (easing == -7.0) {
        precise float time = progress * 2.0;
        precise float result = progress < 0.5 ? (1.0 - enterBounce(1.0 - time)) * 0.5
            : enterBounce(time - 1.0) * 0.5 + 0.5;
        return result;
    }
    if (easing == -8.0) return 1.0 - enterBounce(1.0 - progress);
    if (easing == -9.0) return enterBounce(progress);
    return progress;
}
#endif

#ifdef GDOPTI_AREA
struct AreaStep {
    vec4 range;
    vec4 shape;
    vec3 values;
    uint flags;
    vec4 variance;
    vec4 easingAndFactorVariance;
    ivec4 sections;
};
layout(std430, binding = 8) readonly buffer AreaBuffer {
    vec4 b_area[];
};

const uint areaScaleBit = 4u;

#ifdef GDOPTI_ROTATED_SCALE
vec4 linkedScaleDelta(AreaStep step, vec2 angles, vec2 scale) {
    vec2 scX = replaySinCos(angles.x, true);
    vec2 scY = replaySinCos(angles.y, true);
    precise vec2 xBasis = scY.yx * scale.x;
    precise vec2 yBasis = vec2(-scX.x, scX.y) * scale.y;
    precise vec2 x0 = step.shape.xy * xBasis.x;
    precise vec2 x1 = step.shape.zw * xBasis.y;
    precise vec2 xAxis = x0 + x1;
    precise vec2 y0 = step.shape.xy * yBasis.x;
    precise vec2 y1 = step.shape.zw * yBasis.y;
    precise vec2 yAxis = y0 + y1;
    precise vec2 l0 = vec2(xAxis.x * xAxis.x, yAxis.x * yAxis.x);
    precise vec2 l1 = vec2(xAxis.y * xAxis.y, yAxis.y * yAxis.y);
    precise vec2 lengths = l0 + l1;
)GLSL";
    source += fp32 ? "    precise vec2 scaleDelta = sqrt(lengths) - scale;\n"
                   : "    precise vec2 scaleDelta = vec2(sqrt(dvec2(lengths))) - scale;\n";
    source += R"GLSL(    precise vec2 transformedAngles = vec2(90.0 - replayAtan2(yAxis.y, yAxis.x) * 57.29577951308232,
                                           -replayAtan2(xAxis.y, xAxis.x) * 57.29577951308232);
    return vec4(scaleDelta, transformedAngles - angles);
}
#endif

AreaStep loadAreaStep(uint index) {
    uint first = uint(b_area[0].x) + 6u * index;
    vec4 values = b_area[first + 2u];
    return AreaStep(b_area[first], b_area[first + 1u], values.xyz, floatBitsToUint(values.w),
                    b_area[first + 3u], b_area[first + 4u], floatBitsToInt(b_area[first + 5u]));
}

// Native geometry visits active objects unconditionally and tests
// inclusive section limits on inactive targets before computing falloff.
)GLSL";
    source += fp32 ? "bool visitsArea(AreaStep step, vec2 center, uint state, vec2 sectionFactor) {\n"
                   : "bool visitsArea(AreaStep step, dvec2 center, uint state, vec2 sectionFactor) {\n";
    source += R"GLSL(    if ((step.flags & 128u) == 0u || (state & (1u << 29u)) != 0u) return true;
)GLSL";
    source += fp32 ? "    ivec2 section = ivec2(max(center, vec2(0.0)) * sectionFactor);\n"
                   : "    ivec2 section = ivec2(max(center, dvec2(0.0LF)) * dvec2(sectionFactor));\n";
    source += R"GLSL(    return all(greaterThanEqual(section, step.sections.xy)) && all(lessThanEqual(section, step.sections.zw));
}

float areaVariation(float amount, uint index) {
#ifdef GDOPTI_AREA_VARIANCE
    if (amount != 0.0) return amount * b_area[1u + index / 4u][index % 4u];
#endif
    return 0.0;
}

float areaProgress(vec2 position, AreaStep step, uint varianceIndex) {
    precise vec2 center = step.range.xy;
    precise float offset = areaVariation(step.variance.y, varianceIndex + 1u);
    // Radial variance moves the center. Axial variance offsets the signed distance.
    if (step.shape.w == 0.0) {
        center.x += offset;
        center.y += areaVariation(step.variance.z, varianceIndex + 2u);
    }
    precise vec2 delta = position - center;
    precise float distance = 0.0;
    float axis = step.shape.w == 2.0 ? position.y : position.x;
    float origin = step.shape.w == 2.0 ? step.range.y : step.range.x;
    if (step.shape.w == 0.0) {
        precise float dx2 = delta.x * delta.x;
        precise float dy2 = delta.y * delta.y;
        precise float distanceSquared = dx2 + dy2;
)GLSL";
    source += fp32 ? "        distance = sqrt(distanceSquared);\n"
                   : "        distance = float(sqrt(double(distanceSquared)));\n";
    source += R"GLSL(    }
    else {
        precise float shifted = (axis - origin) + offset;
        distance = shifted * (shifted < 0.0 ? step.shape.x : step.shape.y);
    }
    precise float length = step.range.z + areaVariation(step.variance.x, varianceIndex);
    if (int(length) == 0) {
        // Stock divides by the integer range. At the center 0/0 causes the
        // geometry comparison to reject the sample in either direction.
        if (distance == 0.0) return uintBitsToFloat(0x7fc00000u);
        float progress = distance < 0.0 ? 0.0 : 1.0;
        return (step.flags & 1u) != 0u ? 1.0 - progress : progress;
    }
    precise float progress;
    if (step.range.w == 1.0) {
        // The deadzone collapses the interval at a normalized distance of 1.
)GLSL";
    source += fp32 ? "        precise float distanceRatio = distance / float(int(length));\n"
                   : "        precise float distanceRatio = float(double(distance) / double(float(int(length))));\n";
    source += R"GLSL(        if (distanceRatio == 1.0) return uintBitsToFloat(0x7fc00000u);
        progress = distanceRatio < 1.0 ? 0.0 : 1.0;
    } else {
        progress = effectProgress(distance, length, step.range.w);
    }
    return (step.flags & 1u) != 0u ? 1.0 - progress : progress;
}

float areaEaseSample(uint index) {
    return b_area[uint(b_area[0].y) + index / 4u][index % 4u];
}

float easeAreaMoveOut(float progress, float rate) {
    if (progress <= 0.0 || progress >= 1.0) return progress;
)GLSL";
    source += fp32 ? "    return pow(progress, 1.0 / rate);\n"
                   : R"GLSL(    // GD calls powf with a rounded float reciprocal. GLSL's native pow
    // loses enough precision to move a rasterized edge by a pixel.
    precise float exponent = float(1.0LF / double(rate));
    int power;
    precise double mantissa = frexp(double(progress), power);
    if (mantissa < 0.7071067811865475244LF) {
        mantissa *= 2.0LF;
        --power;
    }
    precise double z = (mantissa - 1.0LF) / (mantissa + 1.0LF);
    precise double z2 = z * z;
    precise double logMantissa = 1.0LF / 21.0LF;
    for (int term = 19; term >= 1; term -= 2)
        logMantissa = fma(logMantissa, z2, 1.0LF / double(term));
    const double ln2 = 0.6931471805599453094LF;
    precise double exponentLn = (2.0LF * z * logMantissa + double(power) * ln2) * double(exponent);
    if (exponentLn < -104.0LF) return 0.0;
    int shift = int(floor(exponentLn / ln2 + 0.5LF));
    precise double remainder = exponentLn - double(shift) * ln2;
    precise double e = 1.0LF;
    for (int term = 14; term >= 1; --term)
        e = fma(e, remainder / double(term), 1.0LF);
    return float(ldexp(e, shift));
)GLSL";
    source += R"GLSL(}

float easeArea(float progress, vec2 easing) {
    if (easing.x == -3.0 && easing.y > 0.0 && easing.y != 2.0)
        return easeAreaMoveOut(progress, easing.y);
    if (easing.x < 0.0) return easeDirect(progress, easing.x, easing.y);
    // Use the same sample interval and operation order as GD's Area interpolation.
    precise float scaled = progress * 100.0;
    int sampleIndex = int(scaled);
    uint index = uint(int(easing.x) + sampleIndex);
    precise float base = areaEaseSample(index);
    precise float stepBase = float(sampleIndex) * 0.01;
    precise float fraction = progress - stepBase;
    precise float span = areaEaseSample(index + 1u) - base;
    precise float scaledSpan = (fraction * span) * 100.0;
    precise float result = scaledSpan + base;
    return result;
}

vec2 areaMoveDelta(AreaStep step, vec2 center, uint varianceIndex, float weight) {
    precise vec2 move;
    if ((step.flags & 2u) != 0u) {
        move = step.values.xy + vec2(areaVariation(step.easingAndFactorVariance.z, varianceIndex + 8u),
                                     areaVariation(step.easingAndFactorVariance.w, varianceIndex + 9u));
        move *= weight;
    } else {
        precise float amount = step.values.x + areaVariation(step.easingAndFactorVariance.z, varianceIndex + 10u);
        precise vec2 direction = step.values.yz;
        if ((step.flags & 4u) != 0u) {
            precise vec2 delta = center - step.range.xy;
            precise float dx2 = delta.x * delta.x;
            precise float dy2 = delta.y * delta.y;
            precise float distanceSquared = dx2 + dy2;
)GLSL";
    source += fp32 ? "            precise float distance = sqrt(distanceSquared);\n"
                   : "            precise float distance = float(sqrt(double(distanceSquared)));\n";
    source += R"GLSL(            if (distance == 0.0) return vec2(0.0);
)GLSL";
    source += fp32 ? R"GLSL(            if (distance < step.values.y) amount *= distance / step.values.y;
            direction = delta / distance;
)GLSL"
                   : R"GLSL(            if (distance < step.values.y) amount *= distance * float(double(1.0) / double(step.values.y));
            direction = vec2(dvec2(delta) / double(distance));
)GLSL";
    source += R"GLSL(        } else if ((step.flags & 8u) != 0u) {
            precise float angle = step.values.y +
                areaVariation(step.easingAndFactorVariance.w, varianceIndex + 11u);
            direction = replaySinCos(90.0 - angle, true).yx;
        }
        move = (weight * amount) * direction;
    }
    return move;
}

vec2 areaScaleDelta(AreaStep step, uint varianceIndex, vec2 scale, float weight) {
    precise vec2 factors = step.values.xy +
        vec2(areaVariation(step.easingAndFactorVariance.z, varianceIndex + 12u),
             areaVariation(step.easingAndFactorVariance.w, varianceIndex + 13u));
    if (all(equal(factors, vec2(0.0)))) return vec2(0.0);
    precise vec2 scaledWeight = (factors - 1.0) * weight;
    precise vec2 multiplier = scaledWeight + 1.0;
    precise vec2 delta = (multiplier - 1.0) * scale;
    return delta;
}
#endif
)GLSL";
}

}
