

#pragma once

#include <string>

namespace gdopti::gpu::shaders {

inline void appendReplayMath(std::string& source, bool fp32) {

    if (fp32) {
        source += R"GLSL(#define GDOPTI_FP32_MATH
#ifdef GDOPTI_FP32_MATH
vec2 replaySinCos(float rotation, bool nativeFloatTrig) {
    if (rotation == 0.0) return vec2(-rotation, 1.0);
    float rad = -rotation * 0.01745329238474369;
    return vec2(sin(rad), cos(rad));
}
#ifdef GDOPTI_ROTATED_SCALE
float replayAtan2(float y, float x) {
    if (y == 0.0) return (floatBitsToUint(x) & 0x80000000u) != 0u
        ? ((floatBitsToUint(y) & 0x80000000u) != 0u ? -3.14159265 : 3.14159265) : y;
    if (x == 0.0) return sign(y) * 1.57079633;
    return atan(y, x);
}
#endif
#else
)GLSL";
    }
    source += R"GLSL(
vec2 replaySinCos(float rotation, bool nativeFloatTrig) {
    // Preserve sin(-0) for atan2 when a Scale crosses through a reflection.
    if (rotation == 0.0) return vec2(-rotation, 1.0);
    precise float rad = -rotation * 0.01745329238474369;
    double inputAngle = double(rad);
    // The Win64 CRT short polynomials apply to the original argument
    // below 2^-7. Even a single rounded cosine persists through pivot
    // decomposition in the following command.
    if ((u_shaderFlags.x & sfSmallAngles) != 0u && nativeFloatTrig && abs(rad) < 0.0078125) {
        if (abs(rad) < 0.0001220703125) return vec2(rad, 1.0);
        precise double cubic = (inputAngle * inputAngle) * inputAngle;
        return vec2(fma(-cubic, 1.0LF / 6.0LF, inputAngle), fma(-0.5LF * inputAngle, inputAngle, 1.0LF));
    }
    double turns = round(inputAngle * 0.63661977236758134308LF);
    if (abs(turns) > 2147483647.0LF || isinf(rad) || isnan(rad)) return vec2(sin(rad), cos(rad));
    // Evaluate sinf/cosf in double precision before returning their float values.
    double x = inputAngle - turns * 1.57079632679489661923LF;
    double x2 = x * x;
    double s = x + x * x2 * (-1.0LF/6.0LF + x2 * (1.0LF/120.0LF + x2 * (-1.0LF/5040.0LF
        + x2 * (1.0LF/362880.0LF + x2 * (-1.0LF/39916800.0LF + x2 / 6227020800.0LF)))));
    double c = 1.0LF + x2 * (-1.0LF/2.0LF + x2 * (1.0LF/24.0LF + x2 * (-1.0LF/720.0LF
        + x2 * (1.0LF/40320.0LF + x2 * (-1.0LF/3628800.0LF + x2 * (1.0LF/479001600.0LF
        - x2 / 87178291200.0LF))))));
    if (nativeFloatTrig) {
        // Cocos uses float trig for its affine. Its rounding can move a quad
        // corner by one float step and change which pixels the GPU samples.
        precise double reduced = fma(-turns, 1.5707963267341256LF, inputAngle) - turns * 6.077100506506192e-11LF;
        precise double squared = reduced * reduced;
        s = fma(reduced * squared, fma(squared, fma(squared, fma(squared, 1.0LF/362880.0LF, -1.0LF/5040.0LF),
            1.0LF/120.0LF), -1.0LF/6.0LF), reduced);
        c = fma(squared * squared, fma(squared, fma(squared, fma(squared, -1.0LF/3628800.0LF, 1.0LF/40320.0LF),
            -1.0LF/720.0LF), 1.0LF/24.0LF), 1.0LF - 0.5LF * squared);
    }
    int quadrant = int(turns) & 3;
    if (quadrant == 1) return vec2(c, -s);
    if (quadrant == 2) return vec2(-s, -c);
    if (quadrant == 3) return vec2(-c, s);
    return vec2(s, c);
}
#ifdef GDOPTI_ROTATED_SCALE
// atan(k / 256) for k = 16..256, rounded toward zero, as the Windows CRT's
// atan2f tabulates it. Stored as bit patterns: a double array initializer can
// lose precision in the driver's constant folding.
const uvec2 kAtanSteps[241] = uvec2[](
    uvec2(0xb72cfde9u, 0x3faff55bu), uvec2(0xa71d52a6u, 0x3fb0f99eu), uvec2(0xbf082d58u, 0x3fb1f86du), uvec2(0x318a4a9au, 0x3fb2f719u),
    uvec2(0x0e7c559du, 0x3fb3f59fu), uvec2(0x677292fbu, 0x3fb4f3fdu), uvec2(0x4fd2d7b2u, 0x3fb5f232u), uvec2(0xdcea4b0cu, 0x3fb6f03bu),
    uvec2(0x2602f10eu, 0x3fb7ee18u), uvec2(0x4478fb28u, 0x3fb8ebc5u), uvec2(0x53cfdcf1u, 0x3fb9e941u), uvec2(0x71c722b8u, 0x3fbae68au),
    uvec2(0xbe6f07c3u, 0x3fbbe39eu), uvec2(0x5c3cca32u, 0x3fbce07cu), uvec2(0x701eba6eu, 0x3fbddd21u), uvec2(0x2190043au, 0x3fbed98cu),
    uvec2(0x9aac2f6du, 0x3fbfd5bau), uvec2(0x84212b3du, 0x3fc068d5u), uvec2(0xccf40881u, 0x3fc0e6adu), uvec2(0x41060850u, 0x3fc16465u),
    uvec2(0xfb043726u, 0x3fc1e1fau), uvec2(0x171a535cu, 0x3fc25f6eu), uvec2(0xb2fba1ffu, 0x3fc2dcbdu), uvec2(0xedeb99a3u, 0x3fc359e8u),
    uvec2(0xe8c6626cu, 0x3fc3d6eeu), uvec2(0xc6092a9eu, 0x3fc453ceu), uvec2(0xa9da4f17u, 0x3fc4d087u), uvec2(0xba11570au, 0x3fc54d18u),
    uvec2(0x1e3ec269u, 0x3fc5c981u), uvec2(0xffb3aa73u, 0x3fc645bfu), uvec2(0x898933d8u, 0x3fc6c1d4u), uvec2(0xe8a7d201u, 0x3fc73dbdu),
    uvec2(0x4bce5b02u, 0x3fc7b97bu), uvec2(0xe398ebc7u, 0x3fc8350bu), uvec2(0xe2879c28u, 0x3fc8b06eu), uvec2(0x7d050271u, 0x3fc92ba3u),
    uvec2(0xe96c8626u, 0x3fc9a6a8u), uvec2(0x601081a5u, 0x3fca217eu), uvec2(0x1b403279u, 0x3fca9c23u), uvec2(0x574d780bu, 0x3fcb1696u),
    uvec2(0x529260a2u, 0x3fcb90d7u), uvec2(0x4d768466u, 0x3fcc0ae5u), uvec2(0x8a742e6du, 0x3fcc84bfu), uvec2(0x4e1d5395u, 0x3fccfe65u),
    uvec2(0xdf205736u, 0x3fcd77d5u), uvec2(0x864c9d9du, 0x3fcdf110u), uvec2(0x8e96ec4du, 0x3fce6a14u), uvec2(0x451d980cu, 0x3fcee2e1u),
    uvec2(0xf92c80ddu, 0x3fcf5b75u), uvec2(0xfc40dbe4u, 0x3fcfd3d1u), uvec2(0x510665b5u, 0x3fd025fau), uvec2(0xa03d6290u, 0x3fd061eeu),
    uvec2(0x97d86362u, 0x3fd09dc5u), uvec2(0xe509acb3u, 0x3fd0d97eu), uvec2(0x362431c9u, 0x3fd1151au), uvec2(0x3a9ce546u, 0x3fd15097u),
    uvec2(0xa30bf178u, 0x3fd18bf5u), uvec2(0x212dd883u, 0x3fd1c735u), uvec2(0x67e47c95u, 0x3fd20255u), uvec2(0x2b381041u, 0x3fd23d56u),
    uvec2(0x2057ef45u, 0x3fd27837u), uvec2(0xfd9b5fe2u, 0x3fd2b2f7u), uvec2(0x7a823cfeu, 0x3fd2ed98u), uvec2(0x4fb58951u, 0x3fd32818u),
    uvec2(0x3707ebcbu, 0x3fd36277u), uvec2(0xeb76157bu, 0x3fd39cb4u), uvec2(0x29271134u, 0x3fd3d6d1u), uvec2(0xad6c7d32u, 0x3fd410cbu),
    uvec2(0x36c2af09u, 0x3fd44aa4u), uvec2(0x84d0c21bu, 0x3fd4845au), uvec2(0x586890e6u, 0x3fd4bdeeu), uvec2(0x73869978u, 0x3fd4f75fu),
    uvec2(0x9951cd49u, 0x3fd530adu), uvec2(0x8e1b4cd7u, 0x3fd569d8u), uvec2(0x175e0f4eu, 0x3fd5a2e0u), uvec2(0xfbbe768du, 0x3fd5dbc3u),
    uvec2(0x0309cfe1u, 0x3fd61484u), uvec2(0xf635c1c5u, 0x3fd64d1fu), uvec2(0x9f5fa6fdu, 0x3fd68597u), uvec2(0xc9cbd76cu, 0x3fd6bdeau),
    uvec2(0x41e4def0u, 0x3fd6f619u), uvec2(0xd53aa2a9u, 0x3fd72e22u), uvec2(0x52817501u, 0x3fd76607u), uvec2(0x899118d1u, 0x3fd79dc6u),
    uvec2(0x4b63b3f7u, 0x3fd7d560u), uvec2(0x6a14b1d0u, 0x3fd80cd4u), uvec2(0xb8df95d7u, 0x3fd84422u), uvec2(0x0c1ebedbu, 0x3fd87b4bu),
    uvec2(0x394a1b25u, 0x3fd8b24du), uvec2(0x16f5cde8u, 0x3fd8e929u), uvec2(0x7cd0c662u, 0x3fd91fdeu), uvec2(0x43a34907u, 0x3fd9566du),
    uvec2(0x454d6b18u, 0x3fd98cd5u), uvec2(0x5cc58107u, 0x3fd9c316u), uvec2(0x66168001u, 0x3fd9f930u), uvec2(0x3e5e530bu, 0x3fda2f23u),
    uvec2(0xc3cc23fcu, 0x3fda64eeu), uvec2(0xd59e98cfu, 0x3fda9a92u), uvec2(0x5422058bu, 0x3fdad00fu), uvec2(0x20ae9343u, 0x3fdb0564u),
    uvec2(0x1da65c6cu, 0x3fdb3a91u), uvec2(0x2e737efbu, 0x3fdb6f96u), uvec2(0x378624a5u, 0x3fdba473u), uvec2(0x1e528191u, 0x3fdbd928u),
    uvec2(0xc94ec9efu, 0x3fdc0db4u), uvec2(0x1ff11eb6u, 0x3fdc4219u), uvec2(0x0aad71f8u, 0x3fdc7655u), uvec2(0x72f3631bu, 0x3fdcaa68u),
    uvec2(0x432c1350u, 0x3fdcde53u), uvec2(0x66b7f2adu, 0x3fdd1215u), uvec2(0xc9ec862bu, 0x3fdd45aeu), uvec2(0x5a1226f4u, 0x3fdd791fu),
    uvec2(0x0561bb4fu, 0x3fddac67u), uvec2(0xbb026974u, 0x3fdddf85u), uvec2(0x6b0744afu, 0x3fde127bu), uvec2(0x066cf51au, 0x3fde4548u),
    uvec2(0x7f175a34u, 0x3fde77ebu), uvec2(0xc7cf28c4u, 0x3fdeaa65u), uvec2(0xd43f8434u, 0x3fdedcb6u), uvec2(0x98f393cfu, 0x3fdf0edeu),
    uvec2(0x0b541417u, 0x3fdf40ddu), uvec2(0x21a4e495u, 0x3fdf72b2u), uvec2(0xd3029258u, 0x3fdfa45du), uvec2(0x175fdf83u, 0x3fdfd5e0u),
    uvec2(0x73c1a40bu, 0x3fe0039cu), uvec2(0x1e82422du, 0x3fe01c34u), uvec2(0x09250488u, 0x3fe034b7u), uvec2(0x314342e5u, 0x3fe04d25u),
    uvec2(0x94db30cfu, 0x3fe0657eu), uvec2(0x324e9b38u, 0x3fe07dc3u), uvec2(0x0861a58fu, 0x3fe095f3u), uvec2(0x1639866cu, 0x3fe0ae0eu),
    uvec2(0x5b5b43dau, 0x3fe0c614u), uvec2(0xd7aa6f7cu, 0x3fe0de05u), uvec2(0x8b67e295u, 0x3fe0f5e2u), uvec2(0x77307a0du, 0x3fe10daau),
    uvec2(0x9bfbd2a8u, 0x3fe1255du), uvec2(0xfb1b056eu, 0x3fe13cfbu), uvec2(0x96376469u, 0x3fe15485u), uvec2(0x6f5137e1u, 0x3fe16bfau),
    uvec2(0x88be7c13u, 0x3fe1835au), uvec2(0xe5299f99u, 0x3fe19aa5u), uvec2(0x87904284u, 0x3fe1b1dcu), uvec2(0x7341f64fu, 0x3fe1c8feu),
    uvec2(0xabdefeb3u, 0x3fe1e00bu), uvec2(0x3557138au, 0x3fe1f704u), uvec2(0x13e823b1u, 0x3fe20de8u), uvec2(0x4c1d192au, 0x3fe224b7u),
    uvec2(0xe2cc9e6au, 0x3fe23b71u), uvec2(0xdd17e501u, 0x3fe25217u), uvec2(0x40696da6u, 0x3fe268a9u), uvec2(0x1273d1b3u, 0x3fe27f26u),
    uvec2(0x59308e30u, 0x3fe2958eu), uvec2(0x1aded073u, 0x3fe2abe2u), uvec2(0x5e024465u, 0x3fe2c221u), uvec2(0x2961e48bu, 0x3fe2d84cu),
    uvec2(0x8406cbcau, 0x3fe2ee62u), uvec2(0x753b090au, 0x3fe30464u), uvec2(0x048874beu, 0x3fe31a52u), uvec2(0x39b78856u, 0x3fe3302bu),
    uvec2(0x1cce37bbu, 0x3fe345f0u), uvec2(0xb60eccceu, 0x3fe35ba0u), uvec2(0x0df6c503u, 0x3fe3713du), uvec2(0x2d3db11eu, 0x3fe386c5u),
    uvec2(0x1cd41719u, 0x3fe39c39u), uvec2(0xe5e2564au, 0x3fe3b198u), uvec2(0x91c78dc4u, 0x3fe3c6e4u), uvec2(0x2a188504u, 0x3fe3dc1cu),
    uvec2(0xb89e96f4u, 0x3fe3f13fu), uvec2(0x47569f48u, 0x3fe4064fu), uvec2(0xe06fea41u, 0x3fe41b4au), uvec2(0x8e4b26d5u, 0x3fe43032u),
    uvec2(0x5b795b55u, 0x3fe44506u), uvec2(0x52badc7fu, 0x3fe459c6u), uvec2(0x7efe4715u, 0x3fe46e72u), uvec2(0xeb5f7bfdu, 0x3fe4830au),
    uvec2(0xa3269ee1u, 0x3fe4978fu), uvec2(0xb1c71762u, 0x3fe4ac00u), uvec2(0x22de94e4u, 0x3fe4c05eu), uvec2(0x023414e8u, 0x3fe4d4a8u),
    uvec2(0x5bb6ec04u, 0x3fe4e8deu), uvec2(0x3b7dd17eu, 0x3fe4fd01u), uvec2(0xadc5ed81u, 0x3fe51110u), uvec2(0xbef1e9fau, 0x3fe5250cu),
    uvec2(0x7b89061eu, 0x3fe538f5u), uvec2(0xf0362c8fu, 0x3fe54ccau), uvec2(0x29c70c34u, 0x3fe5608du), uvec2(0x352b33b9u, 0x3fe5743cu),
    uvec2(0x1f732fbau, 0x3fe587d8u), uvec2(0xf5cfab9du, 0x3fe59b60u), uvec2(0xc5909517u, 0x3fe5aed6u), uvec2(0x9c244260u, 0x3fe5c239u),
    uvec2(0x87169b18u, 0x3fe5d589u), uvec2(0x941043cfu, 0x3fe5e8c6u), uvec2(0xd0d5cc49u, 0x3fe5fbf0u), uvec2(0x4b46e05eu, 0x3fe60f08u),
    uvec2(0x115d7b8du, 0x3fe6220du), uvec2(0x312d1f3bu, 0x3fe634ffu), uvec2(0xb8e20b8fu, 0x3fe647deu), uvec2(0xb6c07b02u, 0x3fe65aabu),
    uvec2(0x3923e086u, 0x3fe66d66u), uvec2(0x4e7e2857u, 0x3fe6800eu), uvec2(0x0556fb6au, 0x3fe692a4u), uvec2(0x6c4b0575u, 0x3fe6a527u),
    uvec2(0x920b3d98u, 0x3fe6b798u), uvec2(0x855c3198u, 0x3fe6c9f7u), uvec2(0x551553aeu, 0x3fe6dc44u), uvec2(0x10204aefu, 0x3fe6ee7fu),
    uvec2(0xc5784633u, 0x3fe700a7u), uvec2(0x84295198u, 0x3fe712beu), uvec2(0x5b4fae7bu, 0x3fe724c3u), uvec2(0x5a172dffu, 0x3fe736b6u),
    uvec2(0x8fba8e0fu, 0x3fe74897u), uvec2(0x0b82d8d8u, 0x3fe75a67u), uvec2(0xdcc6c6c0u, 0x3fe76c24u), uvec2(0x12ea22c7u, 0x3fe77dd1u),
    uvec2(0xbd5d315eu, 0x3fe78f6bu), uvec2(0xeb9c19a2u, 0x3fe7a0f4u), uvec2(0xad2e50fdu, 0x3fe7b26cu), uvec2(0x11a6092bu, 0x3fe7c3d3u),
    uvec2(0x289fa093u, 0x3fe7d528u), uvec2(0x01c114fdu, 0x3fe7e66cu), uvec2(0xacb97898u, 0x3fe7f79eu), uvec2(0x3940694au, 0x3fe808c0u),
    uvec2(0xb7158a4cu, 0x3fe819d0u), uvec2(0x36000005u, 0x3fe82ad0u), uvec2(0xc5cdee22u, 0x3fe83bbeu), uvec2(0x7653f7eau, 0x3fe84c9cu),
    uvec2(0x576cc2c5u, 0x3fe85d69u), uvec2(0x78f87ae5u, 0x3fe86e25u), uvec2(0xeadc5a2au, 0x3fe87ed0u), uvec2(0xbd023118u, 0x3fe88f6bu),
    uvec2(0xff57f1f7u, 0x3fe89ff5u), uvec2(0xc1cf3dfeu, 0x3fe8b06fu), uvec2(0x145cf49du, 0x3fe8c0d9u), uvec2(0x06f8c4cau, 0x3fe8d132u),
    uvec2(0xa99cc05du, 0x3fe8e17au), uvec2(0x0c44f167u, 0x3fe8f1b3u), uvec2(0x3eeef187u, 0x3fe901dbu), uvec2(0x5199833bu, 0x3fe911f3u),
    uvec2(0x54442d18u, 0x3fe921fbu)
);

// atan2f as the Windows CRT evaluates it in double: the nearest 1/256 table
// step plus a cubic correction, or an odd polynomial below 1/16. Its result
// is not always the correctly rounded float.
float replayAtan2(float y, float x) {
    const double halfPi = 1.5707963267948966LF;
    const double pi = 3.141592653589793LF;
    const bool negativeX = (floatBitsToUint(x) & 0x80000000u) != 0u;
    const bool negativeY = (floatBitsToUint(y) & 0x80000000u) != 0u;
    if (isnan(x) || isnan(y)) return x + y;
    if (y == 0.0) return negativeX ? (negativeY ? -float(pi) : float(pi)) : y;
    if (x == 0.0 || (isinf(y) && !isinf(x))) return negativeY ? -float(halfPi) : float(halfPi);
    if (isinf(x)) {
        const float corner = isinf(y) ? (negativeX ? float(0.75LF * pi) : float(0.25LF * pi))
                                      : (negativeX ? float(pi) : 0.0);
        return negativeY ? -corner : corner;
    }
    int exponentY = 0;
    int exponentX = 0;
    frexp(double(y), exponentY);
    frexp(double(x), exponentX);
    const int exponentDelta = exponentY - exponentX;
    if (exponentDelta > 26) return negativeY ? -float(halfPi) : float(halfPi);
    if (exponentDelta < -13 && !negativeX) return float(double(y) / double(x));
    if (exponentDelta < -26) return negativeY ? -float(pi) : float(pi);
    const double absX = abs(double(x));
    const double absY = abs(double(y));
    const bool swapped = absY > absX;
    const double large = swapped ? absY : absX;
    const double small = swapped ? absX : absY;
    const double ratio = small / large;
    precise double result;
    if (ratio > 0.0625LF) {
        precise double nearest = fma(ratio, 256.0LF, 0.5LF);
        const int step = int(nearest);
        const double stepValue = double(step);
        precise double scaledLarge = large * stepValue;
        precise double numerator = fma(small, 256.0LF, -scaledLarge);
        precise double denominator = fma(small, stepValue, large * 256.0LF);
        precise double reduced = numerator / denominator;
        precise double cube = (reduced * reduced) * reduced;
        result = fma(-cube, 0.33333333333224097LF, reduced + packDouble2x32(kAtanSteps[step - 16]));
    } else if (ratio < 0.0001LF) {
        result = ratio;
    } else {
        precise double squared = ratio * ratio;
        precise double series = fma(-squared, 0.1428571356180717LF, 0.19999999999393223LF);
        series = fma(-squared, series, 0.3333333333333317LF);
        result = fma(-(squared * ratio), series, ratio);
    }
    if (swapped) result = halfPi - result;
    if (negativeX) result = pi - result;
    return negativeY ? -float(result) : float(result);
}
#endif

)GLSL";
    if (fp32) source += "#endif\n";
}

}
