// Moves the pixels of two frames halfway to each other. Motions are in texture coordinates, from the
// previous frame to the next, and belong to where things are in the middle of the interval.
#include <metal_stdlib>
using namespace metal;

constexpr sampler smooth(coord::normalized, address::clamp_to_edge, filter::linear);
constant int2 star[] = {{0, 0}, {-1, -1}, {1, -1}, {-1, 1}, {1, 1}, {-2, 0}, {2, 0}, {0, -2}, {0, 2}};

static float2 sizeOf(texture2d<float> texture) { return float2(texture.get_width(), texture.get_height()); }

static float strongest(float3 color) { return max3(color.r, color.g, color.b); }

// How different the two frames are around a point, if what is there has this motion.
static float mismatch(texture2d<float> previous, texture2d<float> next, float2 point, float2 motion)
{
    const float2 pixel = 1 / sizeOf(next);
    float3 sum = 0;
    for (int i = 0; i < 9; ++i) {
        const float2 at = point + float2(star[i]) * pixel;
        sum += abs(previous.sample(smooth, at - motion / 2).rgb - next.sample(smooth, at + motion / 2).rgb);
    }
    return (sum.r + sum.g + sum.b) / 27;
}

// The estimated flows count in their own texels, and belong to where things are in one of the frames.
static float2 flowAt(texture2d<float> flow, float2 point) { return flow.sample(smooth, point).rg / sizeOf(flow); }

// Motion estimation works on smaller frames.
kernel void shrink(texture2d<float> frame [[texture(0)]], texture2d<float, access::write> small [[texture(1)]], uint2 at [[thread_position_in_grid]])
{
    const float2 point = (float2(at) + 0.5) / float2(small.get_width(), small.get_height());
    small.write(float4(frame.sample(smooth, point).rgb, 1), at);
}

// Gives each block of pixels the motion that best explains both frames, among the estimates around it.
kernel void choose(texture2d<float> previous [[texture(0)]], texture2d<float> next [[texture(1)]], texture2d<float> forward [[texture(2)]],
                   texture2d<float> backward [[texture(3)]], texture2d<float, access::write> motions [[texture(4)]],
                   device atomic_uint &unexplained [[buffer(0)]], uint2 at [[thread_position_in_grid]])
{
    const float2 point = (float2(at) + 0.5) / float2(motions.get_width(), motions.get_height());
    // Staying in place wins a near tie: the game's interface, over a moving scene.
    float2 motion = 0;
    float cost = mismatch(previous, next, point, 0) - 0.01;
    for (int i = 0; i < 9; ++i) {
        const float2 near = point + float2(i % 3 - 1, i / 3 - 1) * 1.5 / sizeOf(forward);
        // Look for the estimate where the thing now in the middle was, then where it will be.
        const float2 found[] = {flowAt(forward, near - flowAt(forward, near) / 2), -flowAt(backward, near - flowAt(backward, near) / 2)};
        for (const float2 candidate: found) {
            const float candidateCost = mismatch(previous, next, point, candidate);
            if (candidateCost < cost) {
                cost = candidateCost;
                motion = candidate;
            }
        }
    }
    motions.write(float4(motion, 0, 0), at);
    atomic_fetch_add_explicit(&unexplained, uint(saturate(cost) * 1000), memory_order_relaxed);
}

// Gives each block the motion its neighbors agree on most, so that no block moves alone.
kernel void settle(texture2d<float> motions [[texture(0)]], texture2d<float, access::write> settled [[texture(1)]], uint2 at [[thread_position_in_grid]])
{
    const int2 last = int2(motions.get_width(), motions.get_height()) - 1;
    float2 around[9];
    for (int i = 0; i < 9; ++i)
        around[i] = motions.read(uint2(clamp(int2(at) + int2(i % 3 - 1, i / 3 - 1), int2(0), last))).rg;
    float2 motion = around[4];
    float least = INFINITY;
    for (int i = 0; i < 9; ++i) {
        float distance = 0;
        for (int j = 0; j < 9; ++j)
            distance += abs(around[i].x - around[j].x) + abs(around[i].y - around[j].y);
        if (distance < least) {
            least = distance;
            motion = around[i];
        }
    }
    settled.write(float4(motion, 0, 0), at);
}

// Counts the frames for which a detail stayed in the same place: the game's interface again.
kernel void watch(texture2d<float> previous [[texture(0)]], texture2d<float> next [[texture(1)]], texture2d<uint, access::read_write> still [[texture(2)]],
                  uint2 at [[thread_position_in_grid]])
{
    const int2 last = int2(next.get_width(), next.get_height()) - 1;
    const float3 here = next.read(at).rgb;
    uint count = 0;
    if (strongest(abs(here - previous.read(at).rgb)) < 0.1) {
        float detail = 0;
        for (int i = 1; i < 9; ++i)
            detail = max(detail, strongest(abs(next.read(uint2(clamp(int2(at) + star[i] * 2, int2(0), last))).rgb - here)));
        if (detail > 0.08)
            count = min(still.read(at).r + 1, 4u);
    }
    still.write(count, at);
}

kernel void blend(texture2d<float> previous [[texture(0)]], texture2d<float> next [[texture(1)]], texture2d<float> forward [[texture(2)]],
                  texture2d<float> backward [[texture(3)]], texture2d<float> motions [[texture(4)]], texture2d<uint> still [[texture(5)]],
                  texture2d<float, access::write> image [[texture(6)]], uint2 at [[thread_position_in_grid]])
{
    const float2 size = sizeOf(next);
    const float2 point = (float2(at) + 0.5) / size;
    const int2 block = int2(point * sizeOf(motions)), last = int2(sizeOf(motions)) - 1;
    // Edges of moving things cross blocks: a pixel takes a neighbor's motion when that is clearly better.
    float2 motion = motions.read(uint2(block)).rg;
    float cost = mismatch(previous, next, point, motion) - 0.02;
    for (int i = 0; i < 9; ++i) {
        const float2 candidate = motions.read(uint2(clamp(block + int2(i % 3 - 1, i / 3 - 1), int2(0), last))).rg;
        const float candidateCost = mismatch(previous, next, point, candidate);
        if (candidateCost < cost) {
            cost = candidateCost;
            motion = candidate;
        }
    }
    if (still.read(at).r == 4)
        motion = 0;
    const float2 from = point - motion / 2, to = point + motion / 2;
    float before = 1, after = 1;
    if (any(motion != 0)) {
        // What one frame hides or leaves outside comes from the other: its own flow there disagrees.
        const float2 offBefore = (flowAt(forward, from) - motion) * size, offAfter = (flowAt(backward, to) + motion) * size;
        before = any(from != saturate(from)) ? 0.0001 : 1 / (1 + dot(offBefore, offBefore) / 4);
        after = any(to != saturate(to)) ? 0.0001 : 1 / (1 + dot(offAfter, offAfter) / 4);
    }
    const float3 color = previous.sample(smooth, from).rgb * before + next.sample(smooth, to).rgb * after;
    image.write(float4(color / (before + after), 1), at);
}
