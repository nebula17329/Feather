#pragma once

namespace gdopti::gpu::shaders {

inline constexpr char kDetailOrder[] = R"GLSL(
#version 430 core
layout(local_size_x = 128) in;
struct DrawCmd { uint count; uint instanceCount; uint firstIndex; int baseVertex; uint baseInstance; };
layout(std430, binding = 0) readonly buffer Commands { DrawCmd commands[]; };
layout(std430, binding = 1) readonly buffer Ranges { uvec4 ranges[]; };
layout(std430, binding = 2) writeonly buffer Stitched { DrawCmd stitched[]; };
layout(std430, binding = 3) coherent buffer Indices { uvec2 indices[]; };
layout(std430, binding = 7) readonly buffer Arrivals { uint state[]; };
uniform uint u_start;
shared uvec4 keys[1024];

uvec4 key(uint arrivalSlot, uint vertexQuad) {
    uint addr = state[arrivalSlot >> 7u] + (arrivalSlot & 127u) * 4u;
    uint src = state[addr + 3u];
    return uvec4(state[src], state[src+1u], state[src+2u], vertexQuad);
}

bool before(uvec4 a, uvec4 b) {
    if (a.x != b.x) return a.x < b.x;
    if (a.y != b.y) return a.y < b.y;
    if (a.z != b.z) return a.z < b.z;
    return a.w < b.w;
}

void emitQuad(uint dst, uint src) {
    uint vertex = src * 4u;
    indices[dst * 3u] = vertex + uvec2(0u, 1u);
    indices[dst * 3u + 1u] = vertex + uvec2(2u, 3u);
    indices[dst * 3u + 2u] = vertex + uvec2(2u, 1u);
}

void main() {
    uint lane = gl_LocalInvocationID.x;
    uvec4 r = ranges[u_start + gl_WorkGroupID.x];
    uint total = 0u;
    for (uint c = r.x; c < r.x + r.y; ++c) {
        DrawCmd cmd = commands[c];
        uint n = cmd.count / 6u;
        if (lane < n && total + lane < 1024u)
            keys[total + lane] = key(cmd.baseInstance + lane, uint(cmd.baseVertex) / 4u + lane);
        total += n;
    }
    if (lane == 0u) stitched[r.w] = DrawCmd(total * 6u, 1u, r.z * 6u, 0, 0u);
    if (total > 1024u) {
        // Merge whole runs across tile boundaries. The three uvec2s
        // already reserved for each final quad supply both scratch lanes.
        uint offset = 0u;
        for (uint c = r.x; c < r.x + r.y; ++c) {
            DrawCmd cmd = commands[c];
            if (lane < cmd.count / 6u)
                indices[(r.z + offset + lane) * 3u] = uvec2(uint(cmd.baseVertex) / 4u + lane, cmd.baseInstance + lane);
            offset += cmd.count / 6u;
        }
        memoryBarrierBuffer();
        barrier();
        uint side = 0u;
        for (uint run = 1u; run < total; run *= 2u) {
            for (uint i = lane; i < total; i += 128u) {
                uint base = i & ~(run - 1u);
                uint other = base ^ run;
                uint lo = other, hi = min(other + run, total);
                uvec2 src = indices[(r.z + i) * 3u + side];
                uvec4 item = key(src.y, src.x);
                while (lo < hi) {
                    uint mid = (lo + hi) >> 1u;
                    uvec2 peer = indices[(r.z + mid) * 3u + side];
                    if (before(key(peer.y, peer.x), item)) lo = mid + 1u;
                    else hi = mid;
                }
                uint dst = min(base, other) + (i - base) + (lo - other);
                indices[(r.z + dst) * 3u + (side ^ 1u)] = src;
            }
            memoryBarrierBuffer();
            barrier();
            side ^= 1u;
        }
        for (uint i = lane; i < total; i += 128u) {
            uint src = indices[(r.z + i) * 3u + side].x;
            emitQuad(r.z + i, src);
        }
        return;
    }
    uint size = 1u;
    while (size < total) size *= 2u;
    for (uint i = total + lane; i < size; i += 128u) keys[i] = uvec4(0xffffffffu);
    barrier();
    for (uint span = 2u; span <= size; span *= 2u) {
        for (uint step = span / 2u; step > 0u; step /= 2u) {
            for (uint pair = lane; pair < size / 2u; pair += 128u) {
                uint i = pair + (pair & ~(step - 1u));
                uvec4 a = keys[i], b = keys[i + step];
                if (before(b, a) != ((i & span) != 0u)) {
                    keys[i] = b;
                    keys[i + step] = a;
                }
            }
            barrier();
        }
    }
    for (uint i = lane; i < total; i += 128u) emitQuad(r.z + i, keys[i].w);
}
)GLSL";

}
