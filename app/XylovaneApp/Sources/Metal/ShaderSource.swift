// Metal shaders, kept as source and compiled at runtime.
//
// Why not a .metal file: the same sources are built two ways here - a Swift
// Package executable on macOS and an Xcode project on macOS and iOS - and only
// one of those compiles .metal files into the default library. Compiling this
// string with device.makeLibrary(source:) gives both builds the same pipeline
// and makes the shader part of the repository's Swift, not of a build system.
//
// Two stages:
//   decimate - one thread per on-screen column scans its slice of the visible
//              window and writes the min and max it saw. This is what keeps a
//              two-million-point curve at 120 Hz: the GPU touches every sample
//              once per frame, but only ever draws two vertices per column.
//   bandVertex/bandFragment - a triangle strip from those min/max pairs, i.e.
//              the filled band you see; each column's pair becomes an edge.
let xylovaneShaderSource = """
#include <metal_stdlib>
using namespace metal;

kernel void decimate(device const float*  samples [[buffer(0)]],
                     device float2*      band    [[buffer(1)]],
                     constant uint&      sampleCount [[buffer(2)]],
                     constant uint&      columns     [[buffer(3)]],
                     constant float2&    window      [[buffer(4)]],
                     uint gid [[thread_position_in_grid]]) {
    if (gid >= columns || sampleCount < 2) {
        if (gid < columns) { band[gid] = float2(0.0); }
        return;
    }
    uint start = uint(clamp(window.x, 0.0, 1.0) * float(sampleCount - 1));
    uint end   = uint(clamp(window.y, 0.0, 1.0) * float(sampleCount - 1));
    if (end <= start) { end = min(sampleCount - 1, start + 1); }
    uint span = end - start + 1;
    uint a = start + (gid * span) / columns;
    uint b = start + ((gid + 1) * span) / columns;
    if (b <= a) { b = min(end + 1, a + 1); }
    float lo = samples[a];
    float hi = lo;
    for (uint i = a + 1; i < b; ++i) {
        float v = samples[i];
        lo = min(lo, v);
        hi = max(hi, v);
    }
    band[gid] = float2(lo, hi);
}

struct BandVertexOut {
    float4 position [[position]];
    float4 color;
};

vertex BandVertexOut bandVertex(device const float2* band   [[buffer(0)]],
                                constant uint&       columns [[buffer(1)]],
                                constant float2&     yRange  [[buffer(2)]],
                                constant float4&     tint    [[buffer(3)]],
                                uint vid [[vertex_id]]) {
    uint column = min(vid / 2, columns - 1);
    float2 cell = band[column];
    float value = (vid % 2 == 0) ? cell.x : cell.y;
    float x = (columns > 1) ? (float(column) / float(columns - 1)) * 2.0 - 1.0 : 0.0;
    float denom = max(1e-12, yRange.y - yRange.x);
    float y = (value - yRange.x) / denom * 2.0 - 1.0;
    BandVertexOut out;
    out.position = float4(x, y, 0.0, 1.0);
    out.color = tint;
    return out;
}

fragment float4 bandFragment(BandVertexOut in [[stage_in]]) {
    return in.color;
}
"""
