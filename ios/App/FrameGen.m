// FrameGen.h: frames made between a game's frames, on the GPU.
//
// The frame halfway between A (previous) and B (latest) is found point by point: for a point p of the new frame, the
// motion d (half the distance moved from A to B) is the one for which A at p - d looks most like B at p + d. The new
// frame is then the mean of the two. This symmetric search leaves no holes, unlike moving A's pixels forward.
//
// The motion is searched on the frames' luminance. At a sixteenth of the size, every motion up to 64 pixels each way is
// tried for 16x16 cells (from a tile in threadgroup memory: neighbouring cells compare the same pixels). At an eighth
// (16x16 cells) and a quarter of the size (8x8 cells, or 16x16 in the balanced and performance presets), cells try the
// coarser answer and its neighbours, the previous frame's motion and no motion, then the steps around the best. At half
// the size, each of those cells steps by two pixels of motion, then one, and ends between steps, so fine textures line
// up. Then each 2x2 pixels blends the four nearest cells'
// motions, or at an edge between motions picks the one that matches best around it, or keeps still if it has not
// changed for three frames (a bar, a cross or text over the game).
#import "FrameGen.h"
#include <simd/simd.h>
#include <string.h>
#include <unistd.h>

static NSString *const FrameGenSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "constexpr sampler bilinear(coord::pixel, address::clamp_to_edge, filter::linear);\n"
     "\n"
     "static float luma(float4 c) { return dot(c.rgb, float3(0.299f, 0.587f, 0.114f)); }\n"
     "\n"
     "kernel void lumaHalf(texture2d<float, access::read> frame [[texture(0)]],\n"
     "                     texture2d<float, access::write> dest [[texture(1)]],\n"
     "                     uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    uint2 last = uint2(frame.get_width() - 1, frame.get_height() - 1);\n"
     "    uint2 p = gid * 2u;\n"
     "    float l00 = luma(frame.read(min(p, last))), l10 = luma(frame.read(min(p + uint2(1, 0), last)));\n"
     "    float l01 = luma(frame.read(min(p + uint2(0, 1), last))), l11 = luma(frame.read(min(p + uint2(1, 1), last)));\n"
     "    dest.write(float4(0.25f * (l00 + l10 + l01 + l11)), gid);\n"
     "}\n"
     "\n"
     "kernel void lumaDown(texture2d<float, access::read> source [[texture(0)]],\n"
     "                     texture2d<float, access::write> dest [[texture(1)]],\n"
     "                     uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    uint2 last = uint2(source.get_width() - 1, source.get_height() - 1);\n"
     "    uint2 p = gid * 2u;\n"
     "    float s00 = source.read(min(p, last)).r, s10 = source.read(min(p + uint2(1, 0), last)).r;\n"
     "    float s01 = source.read(min(p + uint2(0, 1), last)).r, s11 = source.read(min(p + uint2(1, 1), last)).r;\n"
     "    dest.write(float4(0.25f * (s00 + s10 + s01 + s11)), gid);\n"
     "}\n"
     "\n"
     // The detail rule's detail (quality) under each pixel of a level: the differences across the 2x2
     // pixels it covers at the finer level, plus, below half the size, the mean of their own detail, so a patch of
     // leaves is detailed at every level and the sky is not.
     "kernel void detailHalf(texture2d<float, access::read> frame [[texture(0)]],\n"
     "                       texture2d<float, access::write> dest [[texture(1)]],\n"
     "                       uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    uint2 last = uint2(frame.get_width() - 1, frame.get_height() - 1);\n"
     "    uint2 p = gid * 2u;\n"
     "    float l00 = luma(frame.read(min(p, last))), l10 = luma(frame.read(min(p + uint2(1, 0), last)));\n"
     "    float l01 = luma(frame.read(min(p + uint2(0, 1), last))), l11 = luma(frame.read(min(p + uint2(1, 1), last)));\n"
     "    dest.write(float4(0.5f * (fabs(l00 - l11) + fabs(l10 - l01))), gid);\n"
     "}\n"
     "\n"
     "kernel void detailDown(texture2d<float, access::read> source [[texture(0)]],\n"
     "                       texture2d<float, access::read> finer [[texture(1)]],\n"
     "                       texture2d<float, access::write> dest [[texture(2)]],\n"
     "                       uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    uint2 last = uint2(source.get_width() - 1, source.get_height() - 1);\n"
     "    uint2 p = gid * 2u;\n"
     "    uint2 p00 = min(p, last), p10 = min(p + uint2(1, 0), last), p01 = min(p + uint2(0, 1), last);\n"
     "    uint2 p11 = min(p + uint2(1, 1), last);\n"
     "    float s00 = source.read(p00).r, s10 = source.read(p10).r, s01 = source.read(p01).r, s11 = source.read(p11).r;\n"
     "    float below = 0.25f * (finer.read(p00).r + finer.read(p10).r + finer.read(p01).r + finer.read(p11).r);\n"
     "    dest.write(float4(below + 0.5f * (fabs(s00 - s11) + fabs(s10 - s01))), gid);\n"
     "}\n"
     "\n"
     // The detail around each pixel, the mean over the pixels a stage compares there: the 5x5 square (kind 0), the 13
     // of them refine compares (1), or the pixel, counted twice, and the four beside it (2, select's). A motion's cost
     // then looks up the detail it keeps with one sample in each frame: the same as adding it up over the compared
     // samples (both are linear), but at the frame's edges.
     "kernel void spread(texture2d<float, access::read> detail [[texture(0)]],\n"
     "                   texture2d<float, access::write> dest [[texture(1)]],\n"
     "                   constant int &kind [[buffer(0)]],\n"
     "                   uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    int2 last = int2(detail.get_width() - 1, detail.get_height() - 1);\n"
     "    float sum = 0.0f, n = 0.0f;\n"
     "    for (int y = -2; y <= 2; y++)\n"
     "        for (int x = -2; x <= 2; x++) {\n"
     "            int ring = abs(x) + abs(y);\n"
     "            float w = kind == 0 ? 1.0f : kind == 1 ? (((x + y) & 1) == 0 ? 1.0f : 0.0f)\n"
     "                                       : (ring == 0 ? 2.0f : ring == 1 ? 1.0f : 0.0f);\n"
     "            if (w == 0.0f) continue;\n"
     "            sum += w * detail.read(uint2(clamp(int2(gid) + int2(x, y), int2(0), last))).r;\n"
     "            n += w;\n"
     "        }\n"
     "    dest.write(float4(sum / n), gid);\n"
     "}\n"
     "\n"
     // Motions are kept in frame pixels; a level's coordinates are frame coordinates times its scale.
     "struct Search {\n"
     "    float scale;      // this level's pixels per frame pixel\n"
     "    float cell;       // frame pixels per cell written\n"
     "    float priorCell;  // frame pixels per cell of the coarser level's motion\n"
     "    float pastCell;   // frame pixels per cell of the previous frame's motion\n"
     "    int window;       // half the side of the square compared, in this level's pixels\n"
     "    float smooth;     // cost per frame pixel a motion strays from the coarser one\n"
     "    float still;      // cost taken off no motion\n"
     "    float refine;     // steps around the best, in this level's pixels (0: none)\n"
     "    int temporal;     // the previous frame's motion is tried\n"
     "    int stats;        // the frame's totals are added up\n"
     "    float flat;       // cost per unit of detail a motion loses (flatLoss; 0: none)\n"
     "    float unused1;\n"
     "};\n"
     "\n"
     "struct Best { float2 d; float cost; float match; };\n"
     "\n"
     // Where both frames show detail at a point, the frame between them most likely does too: a motion that takes
     // both its samples from flatter places (two patches of sky beside a leaf block) matches well and wipes the detail
     // out, so it pays for what it loses. Near a moving edge one frame is flat at the point, and nothing is paid.
     "static float flatLoss(float here, float there, float flat) { return flat * max(here - there, 0.0f); }\n"
     "\n"
     // The detail a motion keeps: that of the flatter of the two squares it compares, from each frame's spread map.
     "static float kept(texture2d<float, access::sample> sa, texture2d<float, access::sample> sb, float2 centre,\n"
     "                  float2 d) {\n"
     "    return min(sa.sample(bilinear, centre - d).r, sb.sample(bilinear, centre + d).r);\n"
     "}\n"
     "\n"
     "static float match(texture2d<float, access::sample> a, texture2d<float, access::sample> b, float2 centre,\n"
     "                   float2 d, int w) {\n"
     "    float cost = 0.0f;\n"
     "    for (int y = -w; y <= w; y++)\n"
     "        for (int x = -w; x <= w; x++) {\n"
     "            float2 q = centre + float2(float(x), float(y));\n"
     "            cost += fabs(a.sample(bilinear, q - d).r - b.sample(bilinear, q + d).r);\n"
     "        }\n"
     "    return cost / float((2 * w + 1) * (2 * w + 1));\n"
     "}\n"
     "\n"
     // sa and sb: the spread maps (read only when s.flat is above 0); here: the detail at the cell in both frames.
     "static void consider(thread Best &best, float2 d, float2 guide, constant Search &s,\n"
     "                     texture2d<float, access::sample> a, texture2d<float, access::sample> b,\n"
     "                     texture2d<float, access::sample> sa, texture2d<float, access::sample> sb, float2 centre,\n"
     "                     float here) {\n"
     "    float m = match(a, b, centre, d * s.scale, s.window);\n"
     "    float c = m + s.smooth * (fabs(d.x - guide.x) + fabs(d.y - guide.y));\n"
     "    if (s.flat > 0.0f) c += flatLoss(here, kept(sa, sb, centre, d * s.scale), s.flat);\n"
     "    if (d.x == 0.0f && d.y == 0.0f) c -= s.still;\n"
     "    if (c < best.cost) { best.d = d; best.cost = c; best.match = m; }\n"
     "}\n"
     "\n"
     "static void addTotals(device atomic_uint *totals, float match, float2 d) {\n"
     "    atomic_fetch_add_explicit(&totals[0], uint(clamp(match, 0.0f, 1.0f) * 1024.0f), memory_order_relaxed);\n"
     "    atomic_fetch_add_explicit(&totals[1], uint(min(length(d) * 2.0f, 4096.0f) * 16.0f), memory_order_relaxed);\n"
     "    atomic_fetch_add_explicit(&totals[2], 1u, memory_order_relaxed);\n"
     "}\n"
     "\n"
     // The coarsest level: one cell per pixel of a sixteenth of the size, every motion of up to 4 of its pixels each way
     // compared over 5x5 pixels. Each 8x8 group of cells reads the 20x20 pixels around it from each frame once.
     "constant constexpr int Tile = 8;\n"
     "constant constexpr int Radius = 4;\n"
     "constant constexpr int Window = 2;\n"
     "constant constexpr int Reach = Radius + Window;\n"
     "constant constexpr int Span = Tile + 2 * Reach;\n"
     "\n"
     "kernel void coarse(texture2d<float, access::sample> a [[texture(0)]],\n"
     "                   texture2d<float, access::sample> b [[texture(1)]],\n"
     "                   texture2d<float, access::read> past [[texture(3)]],\n"
     "                   texture2d<float, access::write> dest [[texture(4)]],\n"
     "                   constant Search &s [[buffer(0)]],\n"
     "                   uint2 gid [[thread_position_in_grid]],\n"
     "                   uint2 tid [[thread_position_in_threadgroup]],\n"
     "                   uint2 group [[threadgroup_position_in_grid]]) {\n"
     "    threadgroup float ta[Span][Span];\n"
     "    threadgroup float tb[Span][Span];\n"
     "    int2 origin = int2(group) * Tile - Reach;\n"
     "    int2 last = int2(a.get_width() - 1, a.get_height() - 1);\n"
     "    for (int i = int(tid.y) * Tile + int(tid.x); i < Span * Span; i += Tile * Tile) {\n"
     "        uint2 q = uint2(clamp(origin + int2(i % Span, i / Span), int2(0), last));\n"
     "        ta[i / Span][i % Span] = a.read(q).r;\n"
     "        tb[i / Span][i % Span] = b.read(q).r;\n"
     "    }\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    int2 c = int2(tid) + Reach;\n"
     "    const float n = float((2 * Window + 1) * (2 * Window + 1));\n"
     "    Best best = {float2(0.0f), 1e30f, 0.0f};\n"
     "    for (int y = -Radius; y <= Radius; y++)\n"
     "        for (int x = -Radius; x <= Radius; x++) {\n"
     "            float cost = 0.0f;\n"
     "            for (int v = -Window; v <= Window; v++)\n"
     "                for (int u = -Window; u <= Window; u++)\n"
     "                    cost += fabs(ta[c.y + v - y][c.x + u - x] - tb[c.y + v + y][c.x + u + x]);\n"
     "            float m = cost / n;\n"
     "            float2 d = float2(float(x), float(y)) / s.scale;\n"
     "            float total = m + s.smooth * (fabs(d.x) + fabs(d.y));\n"
     "            if (x == 0 && y == 0) total -= s.still;\n"
     "            if (total < best.cost) { best.d = d; best.cost = total; best.match = m; }\n"
     "        }\n"
     "    if (s.temporal != 0) {\n"
     "        float2 at = (float2(gid) + 0.5f) * s.cell;\n"
     "        int2 end = int2(past.get_width() - 1, past.get_height() - 1);\n"
     "        float2 d = past.read(uint2(clamp(int2(at / s.pastCell), int2(0), end))).xy;\n"
     "        consider(best, d, float2(0.0f), s, a, b, a, b, at * s.scale, 0.0f);\n"
     "    }\n"
     "    dest.write(float4(best.d, 0.0f, 0.0f), gid);\n"
     "}\n"
     "\n"
     // The same with the detail rule (quality): the detail spread over 5x5 pixels (sa, sb) held in two
     // more tiles.
     "kernel void coarseDetail(texture2d<float, access::sample> a [[texture(0)]],\n"
     "                         texture2d<float, access::sample> b [[texture(1)]],\n"
     "                         texture2d<float, access::read> past [[texture(3)]],\n"
     "                         texture2d<float, access::write> dest [[texture(4)]],\n"
     "                         texture2d<float, access::sample> sa [[texture(5)]],\n"
     "                         texture2d<float, access::sample> sb [[texture(6)]],\n"
     "                         constant Search &s [[buffer(0)]],\n"
     "                         uint2 gid [[thread_position_in_grid]],\n"
     "                         uint2 tid [[thread_position_in_threadgroup]],\n"
     "                         uint2 group [[threadgroup_position_in_grid]]) {\n"
     "    threadgroup float ta[Span][Span];\n"
     "    threadgroup float tb[Span][Span];\n"
     "    threadgroup float wa[Span][Span];\n"
     "    threadgroup float wb[Span][Span];\n"
     "    int2 origin = int2(group) * Tile - Reach;\n"
     "    int2 last = int2(a.get_width() - 1, a.get_height() - 1);\n"
     "    for (int i = int(tid.y) * Tile + int(tid.x); i < Span * Span; i += Tile * Tile) {\n"
     "        uint2 q = uint2(clamp(origin + int2(i % Span, i / Span), int2(0), last));\n"
     "        ta[i / Span][i % Span] = a.read(q).r;\n"
     "        tb[i / Span][i % Span] = b.read(q).r;\n"
     "        wa[i / Span][i % Span] = sa.read(q).r;\n"
     "        wb[i / Span][i % Span] = sb.read(q).r;\n"
     "    }\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    int2 c = int2(tid) + Reach;\n"
     "    const float n = float((2 * Window + 1) * (2 * Window + 1));\n"
     "    float here = min(wa[c.y][c.x], wb[c.y][c.x]);\n"
     "    Best best = {float2(0.0f), 1e30f, 0.0f};\n"
     "    for (int y = -Radius; y <= Radius; y++)\n"
     "        for (int x = -Radius; x <= Radius; x++) {\n"
     "            float cost = 0.0f;\n"
     "            for (int v = -Window; v <= Window; v++)\n"
     "                for (int u = -Window; u <= Window; u++)\n"
     "                    cost += fabs(ta[c.y + v - y][c.x + u - x] - tb[c.y + v + y][c.x + u + x]);\n"
     "            float m = cost / n;\n"
     "            float2 d = float2(float(x), float(y)) / s.scale;\n"
     "            float total = m + s.smooth * (fabs(d.x) + fabs(d.y)) +\n"
     "                          flatLoss(here, min(wa[c.y - y][c.x - x], wb[c.y + y][c.x + x]), s.flat);\n"
     "            if (x == 0 && y == 0) total -= s.still;\n"
     "            if (total < best.cost) { best.d = d; best.cost = total; best.match = m; }\n"
     "        }\n"
     "    if (s.temporal != 0) {\n"
     "        float2 at = (float2(gid) + 0.5f) * s.cell;\n"
     "        int2 end = int2(past.get_width() - 1, past.get_height() - 1);\n"
     "        float2 d = past.read(uint2(clamp(int2(at / s.pastCell), int2(0), end))).xy;\n"
     "        consider(best, d, float2(0.0f), s, a, b, sa, sb, at * s.scale, here);\n"
     "    }\n"
     "    dest.write(float4(best.d, 0.0f, 0.0f), gid);\n"
     "}\n"
     "\n"
     // A list of the motions a cell has tried: the same one twice costs the same and is not compared again.
     "struct Tried { float2 v[16]; int n; };\n"
     "\n"
     "static bool untried(thread Tried &t, float2 d) {\n"
     "    for (int i = 0; i < t.n; i++)\n"
     "        if (all(fabs(t.v[i] - d) < 0.05f)) return false;\n"
     "    if (t.n < 16) t.v[t.n++] = d;\n"
     "    return true;\n"
     "}\n"
     "\n"
     "kernel void search(texture2d<float, access::sample> a [[texture(0)]],\n"
     "                   texture2d<float, access::sample> b [[texture(1)]],\n"
     "                   texture2d<float, access::read> prior [[texture(2)]],\n"
     "                   texture2d<float, access::read> past [[texture(3)]],\n"
     "                   texture2d<float, access::write> dest [[texture(4)]],\n"
     "                   texture2d<float, access::sample> sa [[texture(5)]],\n"
     "                   texture2d<float, access::sample> sb [[texture(6)]],\n"
     "                   constant Search &s [[buffer(0)]],\n"
     "                   device atomic_uint *totals [[buffer(1)]],\n"
     "                   uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    float2 at = (float2(gid) + 0.5f) * s.cell;\n"
     "    float2 centre = at * s.scale;\n"
     "    Best best = {float2(0.0f), 1e30f, 0.0f};\n"
     "    Tried tried;\n"
     "    tried.n = 0;\n"
     "    int2 last = int2(prior.get_width() - 1, prior.get_height() - 1);\n"
     "    int2 c = clamp(int2(at / s.priorCell), int2(0), last);\n"
     "    float2 guide = prior.read(uint2(c)).xy;\n"
     "    float here = s.flat > 0.0f ? kept(sa, sb, centre, float2(0.0f)) : 0.0f;\n"
     "    const int2 around[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};\n"
     "    for (int i = 0; i < 5; i++) {\n"
     "        float2 d = prior.read(uint2(clamp(c + around[i], int2(0), last))).xy;\n"
     "        if (untried(tried, d)) consider(best, d, guide, s, a, b, sa, sb, centre, here);\n"
     "    }\n"
     "    if (s.temporal != 0) {\n"
     "        int2 end = int2(past.get_width() - 1, past.get_height() - 1);\n"
     "        float2 d = past.read(uint2(clamp(int2(at / s.pastCell), int2(0), end))).xy;\n"
     "        if (untried(tried, d)) consider(best, d, guide, s, a, b, sa, sb, centre, here);\n"
     "    }\n"
     "    if (untried(tried, float2(0.0f))) consider(best, float2(0.0f), guide, s, a, b, sa, sb, centre, here);\n"
     "    if (s.refine > 0.0f) {\n"
     "        float2 from = best.d;\n"
     "        float stride = s.refine / s.scale;\n"
     "        for (int y = -1; y <= 1; y++)\n"
     "            for (int x = -1; x <= 1; x++) {\n"
     "                float2 d = from + float2(float(x), float(y)) * stride;\n"
     "                if ((x != 0 || y != 0) && untried(tried, d)) consider(best, d, guide, s, a, b, sa, sb, centre, here);\n"
     "            }\n"
     "    }\n"
     "    dest.write(float4(best.d, 0.0f, 0.0f), gid);\n"
     "    if (s.stats != 0) addTotals(totals, best.match, best.d);\n"
     "}\n"
     "\n"
     // The cost of a shift grows with its distance, not its square: the fraction of a step comes from two lines of
     // equal slope through the costs on either side.
     "static float between(float before, float at, float after) {\n"
     "    float rise = max(before, after) - at;\n"
     "    return rise > 1e-6f ? clamp(0.5f * (before - after) / rise, -0.5f, 0.5f) : 0.0f;\n"
     "}\n"
     "\n"
     // The 5x5 square's 13 pixels of one colour on a chessboard: as wide, half the samples.
     "static float matchSparse(texture2d<float, access::sample> a, texture2d<float, access::sample> b, float2 centre,\n"
     "                         float2 d) {\n"
     "    float cost = 0.0f;\n"
     "    for (int y = -2; y <= 2; y++)\n"
     "        for (int x = -2; x <= 2; x++)\n"
     "            if (((x + y) & 1) == 0) {\n"
     "                float2 q = centre + float2(float(x), float(y));\n"
     "                cost += fabs(a.sample(bilinear, q - d).r - b.sample(bilinear, q + d).r);\n"
     "            }\n"
     "    return cost / 13.0f;\n"
     "}\n"
     "\n"
     // With the detail rule, sa and sb are spread over the same 13 pixels.
     "static float sparseCost(texture2d<float, access::sample> a, texture2d<float, access::sample> b,\n"
     "                        texture2d<float, access::sample> sa, texture2d<float, access::sample> sb, float2 centre,\n"
     "                        float2 d, float here, float flat) {\n"
     "    float m = matchSparse(a, b, centre, d);\n"
     "    return flat > 0.0f ? m + flatLoss(here, kept(sa, sb, centre, d), flat) : m;\n"
     "}\n"
     "\n"
     // At half the size: from the quarter size's motion, a step of two pixels of motion, then of one (A and B then
     // move a pixel apart here), once more when that one moved; each goes to the best neighbour only when it matches
     // clearly better, so a flat patch keeps the motion the levels above gave it. Then a fraction of a step.
     "kernel void refine(texture2d<float, access::sample> a [[texture(0)]],\n"
     "                   texture2d<float, access::sample> b [[texture(1)]],\n"
     "                   texture2d<float, access::read> field [[texture(2)]],\n"
     "                   texture2d<float, access::write> dest [[texture(4)]],\n"
     "                   texture2d<float, access::sample> sa [[texture(5)]],\n"
     "                   texture2d<float, access::sample> sb [[texture(6)]],\n"
     "                   constant Search &s [[buffer(0)]],\n"
     "                   device atomic_uint *totals [[buffer(1)]],\n"
     "                   uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    float2 centre = (float2(gid) + 0.5f) * s.cell * s.scale;\n"
     "    int2 last = int2(field.get_width() - 1, field.get_height() - 1);\n"
     "    float2 d = field.read(uint2(min(int2(gid), last))).xy;\n"
     "    float stride = s.refine / s.scale;\n"
     "    float here = s.flat > 0.0f ? kept(sa, sb, centre, float2(0.0f)) : 0.0f;\n"
     "    float c = sparseCost(a, b, sa, sb, centre, d * s.scale, here, s.flat);\n"
     "    float cl = 0.0f, cr = 0.0f, cu = 0.0f, cd = 0.0f;\n"
     "    bool fit = false;\n"
     "    for (int i = 0; i < 3 && !fit; i++) {\n"
     "        float reach = i == 0 ? 2.0f * stride : stride;\n"
     "        float2 ex = float2(reach, 0.0f), ey = float2(0.0f, reach);\n"
     "        cl = sparseCost(a, b, sa, sb, centre, (d - ex) * s.scale, here, s.flat);\n"
     "        cr = sparseCost(a, b, sa, sb, centre, (d + ex) * s.scale, here, s.flat);\n"
     "        cu = sparseCost(a, b, sa, sb, centre, (d - ey) * s.scale, here, s.flat);\n"
     "        cd = sparseCost(a, b, sa, sb, centre, (d + ey) * s.scale, here, s.flat);\n"
     "        float low = min(min(cl, cr), min(cu, cd));\n"
     "        bool moved = low < c - s.still;\n"
     "        if (moved) {\n"
     "            if (low == cl) d -= ex;\n"
     "            else if (low == cr) d += ex;\n"
     "            else if (low == cu) d -= ey;\n"
     "            else d += ey;\n"
     "            c = low;\n"
     "        }\n"
     "        fit = i > 0 && !moved;\n"
     "    }\n"
     "    if (fit) d += float2(between(cl, c, cr), between(cu, c, cd)) * stride;\n"
     "    dest.write(float4(d, 0.0f, 0.0f), gid);\n"
     // The totals count the match alone: the cut is a matter of the frames, not of the detail rule.
     "    if (s.stats != 0) addTotals(totals, s.flat > 0.0f ? matchSparse(a, b, centre, d * s.scale) : c, d);\n"
     "}\n"
     "\n"
     // This pixel and the four beside it, this one counting twice.
     "static float matchCross(texture2d<float, access::sample> a, texture2d<float, access::sample> b, float2 centre,\n"
     "                        float2 d) {\n"
     "    const float2 around[4] = {float2(-1.0f, 0.0f), float2(1.0f, 0.0f), float2(0.0f, -1.0f), float2(0.0f, 1.0f)};\n"
     "    float cost = 2.0f * fabs(a.sample(bilinear, centre - d).r - b.sample(bilinear, centre + d).r);\n"
     "    for (int i = 0; i < 4; i++)\n"
     "        cost += fabs(a.sample(bilinear, centre + around[i] - d).r - b.sample(bilinear, centre + around[i] + d).r);\n"
     "    return cost / 6.0f;\n"
     "}\n"
     "\n"
     // d in frame pixels; a and b at half the size. With the rule, sa and sb are spread as matchCross weighs.
     "static float crossCost(texture2d<float, access::sample> a, texture2d<float, access::sample> b,\n"
     "                       texture2d<float, access::sample> sa, texture2d<float, access::sample> sb, float2 centre,\n"
     "                       float2 d, float here, float flat) {\n"
     "    float m = matchCross(a, b, centre, d * 0.5f);\n"
     "    return flat > 0.0f ? m + flatLoss(here, kept(sa, sb, centre, d * 0.5f), flat) : m;\n"
     "}\n"
     "\n"
     "struct Select {\n"
     "    float cell; int window; float still; int sharp; float spread; int fresh; float unchanged; float hold;\n"
     "    float flat;    // as in Search\n"
     "    float verify;  // a motion matching worse than this is checked against no motion and cells further out (0: never)\n"
     "};\n"
     "\n"
     // a and b are the half-size luminance; one motion per half-size pixel. held counts, for each of these pixels, the
     // frames in a row it has not changed (the presets and 201).
     "kernel void choose(texture2d<float, access::sample> a [[texture(0)]],\n"
     "                   texture2d<float, access::sample> b [[texture(1)]],\n"
     "                   texture2d<float, access::read> field [[texture(2)]],\n"
     "                   texture2d<float, access::write> dest [[texture(3)]],\n"
     "                   texture2d<float, access::read> heldBefore [[texture(4)]],\n"
     "                   texture2d<float, access::write> held [[texture(5)]],\n"
     "                   texture2d<float, access::sample> sa [[texture(6)]],\n"
     "                   texture2d<float, access::sample> sb [[texture(7)]],\n"
     "                   constant Select &s [[buffer(0)]],\n"
     "                   uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    float2 centre = float2(gid) + 0.5f;\n"
     "    float2 g = centre * 2.0f / s.cell - 0.5f;\n"
     "    int2 g0 = int2(floor(g));\n"
     "    float2 f = clamp(g - float2(g0), float2(0.0f), float2(1.0f));\n"
     "    int2 last = int2(field.get_width() - 1, field.get_height() - 1);\n"
     "    float2 d00 = field.read(uint2(clamp(g0, int2(0), last))).xy;\n"
     "    float2 d10 = field.read(uint2(clamp(g0 + int2(1, 0), int2(0), last))).xy;\n"
     "    float2 d01 = field.read(uint2(clamp(g0 + int2(0, 1), int2(0), last))).xy;\n"
     "    float2 d11 = field.read(uint2(clamp(g0 + int2(1, 1), int2(0), last))).xy;\n"
     "    float2 mixed = mix(mix(d00, d10, f.x), mix(d01, d11, f.x), f.y);\n"
     "    if (s.sharp == 0) {\n"
     "        float2 tries[6] = {mixed, d00, d10, d01, d11, float2(0.0f)};\n"
     "        float2 best = mixed;\n"
     "        float bestCost = 1e30f;\n"
     "        for (int i = 0; i < 6; i++) {\n"
     "            float c = match(a, b, centre, tries[i] * 0.5f, s.window);\n"
     "            if (i == 5) c -= s.still;\n"
     "            if (c < bestCost) { bestCost = c; best = tries[i]; }\n"
     "        }\n"
     "        dest.write(float4(best, 0.0f, 0.0f), gid);\n"
     "        return;\n"
     "    }\n"
     "    bool same = fabs(a.read(gid).r - b.read(gid).r) < s.unchanged;\n"
     "    float count = same ? min((s.fresh != 0 ? 0.0f : heldBefore.read(gid).r) + 1.0f, 15.0f) : 0.0f;\n"
     "    held.write(float4(count), gid);\n"
     "    if (count >= s.hold) {\n"
     "        dest.write(float4(0.0f), gid);\n"
     "        return;\n"
     "    }\n"
     "    float here = s.flat > 0.0f ? kept(sa, sb, centre, float2(0.0f)) : 0.0f;\n"
     "    float2 lo = min(min(d00, d10), min(d01, d11)), hi = max(max(d00, d10), max(d01, d11));\n"
     "    float2 best = mixed;\n"
     "    float bestCost = 0.0f;\n"
     "    if (all(hi - lo <= s.spread)) {\n"
     "        if (s.verify > 0.0f) bestCost = crossCost(a, b, sa, sb, centre, mixed, here, s.flat);\n"
     "    } else {\n"
     // An edge between motions: the one that matches best on this pixel and the four beside it.
     "        float2 tries[5] = {mixed, d00, d10, d01, d11};\n"
     "        bestCost = 1e30f;\n"
     "        for (int i = 0; i < 5; i++) {\n"
     "            float c = crossCost(a, b, sa, sb, centre, tries[i], here, s.flat);\n"
     "            if (c < bestCost) { bestCost = c; best = tries[i]; }\n"
     "        }\n"
     "    }\n"
     // Still a bad match (a cell's motion carried onto sky beside it, or something only one frame shows): no motion,
     // then the cells two to three away, each kept only if clearly better.
     "    if (s.verify > 0.0f && bestCost > s.verify) {\n"
     "        const int2 wide[9] = {int2(0, 0), int2(-1, -1), int2(2, -1), int2(-1, 2), int2(2, 2), int2(-2, 0), int2(3, 0),\n"
     "                              int2(0, -2), int2(0, 3)};\n"
     "        for (int i = 0; i < 9; i++) {\n"
     "            float2 d = i == 0 ? float2(0.0f) : field.read(uint2(clamp(g0 + wide[i], int2(0), last))).xy;\n"
     "            float c = crossCost(a, b, sa, sb, centre, d, here, s.flat);\n"
     "            if (c < bestCost - 0.002f) { bestCost = c; best = d; }\n"
     "        }\n"
     "    }\n"
     "    dest.write(float4(best, 0.0f, 0.0f), gid);\n"
     "}\n"
     "\n"
     "struct Compose { float cut; int sharp; float hold; float at; };\n"
     "\n"
     // B's share of a made point: as near as its time is to B's, unless one of the two points it is taken from lies
     // outside its frame (what comes into the picture or leaves it at an edge): then the other frame alone, rather than
     // the edge pixel the sampler clamps to, which smeared the sides of the picture.
     "static float weight_b(float at, float2 from, float2 to, float2 size) {\n"
     "    bool inA = all(from >= 0.0f) && all(from <= size);\n"
     "    bool inB = all(to >= 0.0f) && all(to <= size);\n"
     "    return inA == inB ? at : inB ? 1.0f : 0.0f;\n"
     "}\n"
     "\n"
     "kernel void compose(texture2d<float, access::sample> a [[texture(0)]],\n"
     "                    texture2d<float, access::sample> b [[texture(1)]],\n"
     "                    texture2d<float, access::read> field [[texture(2)]],\n"
     "                    texture2d<float, access::write> dest [[texture(3)]],\n"
     "                    texture2d<float, access::read> held [[texture(4)]],\n"
     "                    constant Compose &s [[buffer(0)]],\n"
     "                    device const uint *totals [[buffer(1)]],\n"
     "                    uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    if (totals[2] > 0u && float(totals[0]) / 1024.0f > s.cut * float(totals[2])) {\n"
     "        dest.write(b.read(gid), gid);\n"
     "        return;\n"
     "    }\n"
     // The edge of something still that half a 2x2 block covers: a pixel the same in both frames, next to blocks
     // that have not changed for three frames, stays.
     "    if (s.sharp != 0) {\n"
     "        float4 pa = a.read(gid), pb = b.read(gid);\n"
     "        if (all(pa.rgb == pb.rgb)) {\n"
     "            int2 h = int2(gid / 2u), end = int2(held.get_width() - 1, held.get_height() - 1);\n"
     "            const int2 around[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};\n"
     "            float most = 0.0f;\n"
     "            for (int i = 0; i < 5; i++) most = max(most, held.read(uint2(clamp(h + around[i], int2(0), end))).r);\n"
     "            if (most >= s.hold) {\n"
     "                dest.write(float4(pa.rgb, 1.0f), gid);\n"
     "                return;\n"
     "            }\n"
     "        }\n"
     "    }\n"
     "    uint2 end = uint2(field.get_width() - 1, field.get_height() - 1);\n"
     "    float2 d = field.read(min(gid / 2u, end)).xy;\n"
     "    float2 p = float2(gid) + 0.5f;\n"
     "    float2 size = float2(a.get_width(), a.get_height());\n"
     "    if (s.at == 0.5f) {\n"
     "        float2 from = p - d, to = p + d;\n"
     "        float4 ca = a.sample(bilinear, from);\n"
     "        float4 cb = b.sample(bilinear, to);\n"
     "        dest.write(float4(mix(ca.rgb, cb.rgb, weight_b(0.5f, from, to, size)), 1.0f), gid);\n"
     "        return;\n"
     "    }\n"
     // Another time: d (half the motion from A to B) was found for the points of the frame halfway, and a point at p
     // at time `at` is at p + (1 - 2 at) d halfway, so the motion is read there (one step). A is then taken 2 at d
     // before and B 2 (1 - at) d after, mixed by how near each is.
     "    float2 halfway = p + (1.0f - 2.0f * s.at) * d;\n"
     "    d = field.read(uint2(clamp(int2(floor(halfway * 0.5f)), int2(0), int2(end)))).xy;\n"
     "    float2 from = p - 2.0f * s.at * d, to = p + 2.0f * (1.0f - s.at) * d;\n"
     "    float4 ca = a.sample(bilinear, from);\n"
     "    float4 cb = b.sample(bilinear, to);\n"
     "    dest.write(float4(mix(ca.rgb, cb.rgb, weight_b(s.at, from, to, size)), 1.0f), gid);\n"
     "}\n"
     "\n"
     // A fixed chain of dependent arithmetic: its time follows the GPU's clock.
     "kernel void spin(device float *out [[buffer(0)]], constant uint &steps [[buffer(1)]],\n"
     "                 uint tid [[thread_position_in_grid]]) {\n"
     "    float x = float(tid) * 0.001f;\n"
     "    for (uint i = 0; i < steps; i++) x = fma(x, 0.9999f, 0.0001f);\n"
     "    out[tid] = x;\n"
     "}\n"
     "\n"
     // The check: frames of a picture moved by offset, under a still bar and cross; in the third test a patch of the
     // picture moves its own way over it (shifted by -patchOffset from where it is in the true frame).
     "struct Test {\n"
     "    int2 offset; int2 barOrigin; int2 barSize; int2 barSource; int2 centre;\n"
     "    int2 patchOrigin; int2 patchSize; int2 patchSource; int2 patchOffset;\n"
     "};\n"
     "\n"
     "kernel void makeFrame(texture2d<float, access::read> picture [[texture(0)]],\n"
     "                      texture2d<float, access::write> dest [[texture(1)]],\n"
     "                      constant Test &t [[buffer(0)]],\n"
     "                      uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    int2 last = int2(picture.get_width() - 1, picture.get_height() - 1);\n"
     "    int2 p = int2(gid);\n"
     "    int2 c = abs(p - t.centre);\n"
     "    int2 patch = t.patchOrigin - t.patchOffset;\n"
     "    float4 colour;\n"
     "    if ((c.x < 12 && c.y < 2) || (c.y < 12 && c.x < 2))\n"
     "        colour = float4(1.0f);\n"
     "    else if (all(p >= t.barOrigin) && all(p < t.barOrigin + t.barSize))\n"
     "        colour = picture.read(uint2(clamp(t.barSource + p - t.barOrigin, int2(0), last))) * 0.7f;\n"
     "    else if (all(p >= patch) && all(p < patch + t.patchSize))\n"
     "        colour = picture.read(uint2(clamp(t.patchSource + p - patch, int2(0), last)));\n"
     "    else\n"
     "        colour = picture.read(uint2(clamp(p + t.offset, int2(0), last)));\n"
     "    dest.write(colour, gid);\n"
     "}\n"
     "\n"
     "struct Region { int2 lo; int2 hi; int2 barOrigin; int2 barSize; int2 centre; int2 patchOrigin; int2 patchSize; int band; };\n"
     "\n"
     // Sums of the mean RGB error (0 to 255, times 8): the made frame, B repeated, A and B blended; then the count.
     // The moving picture first, the still bar and cross after, then the band around the patch's edges in the true
     // frame (also counted with the moving picture), where one frame shows what the other does not.
     "kernel void measure(texture2d<float, access::read> g [[texture(0)]],\n"
     "                    texture2d<float, access::read> a [[texture(1)]],\n"
     "                    texture2d<float, access::read> b [[texture(2)]],\n"
     "                    texture2d<float, access::read> m [[texture(3)]],\n"
     "                    constant Region &r [[buffer(0)]],\n"
     "                    device atomic_uint *sums [[buffer(1)]],\n"
     "                    uint2 gid [[thread_position_in_grid]]) {\n"
     "    int2 p = int2(gid);\n"
     "    if (any(p < r.lo) || any(p >= r.hi)) return;\n"
     "    int2 c = abs(p - r.centre);\n"
     "    bool steady = (c.x < 12 && c.y < 2) || (c.y < 12 && c.x < 2) ||\n"
     "                  (all(p >= r.barOrigin) && all(p < r.barOrigin + r.barSize));\n"
     "    float3 truth = m.read(gid).rgb;\n"
     "    float3 ca = a.read(gid).rgb;\n"
     "    float3 cb = b.read(gid).rgb;\n"
     "    float made = dot(fabs(g.read(gid).rgb - truth), float3(85.0f));\n"
     "    float again = dot(fabs(cb - truth), float3(85.0f));\n"
     "    float mixed = dot(fabs(0.5f * (ca + cb) - truth), float3(85.0f));\n"
     "    bool band = !steady && r.patchSize.x > 0 && all(p >= r.patchOrigin - r.band) &&\n"
     "                all(p < r.patchOrigin + r.patchSize + r.band) &&\n"
     "                !(all(p >= r.patchOrigin + r.band) && all(p < r.patchOrigin + r.patchSize - r.band));\n"
     "    for (uint base = steady ? 4u : 0u; base < 12u; base += 8u) {\n"
     "        atomic_fetch_add_explicit(&sums[base], uint(made * 8.0f), memory_order_relaxed);\n"
     "        atomic_fetch_add_explicit(&sums[base + 1u], uint(again * 8.0f), memory_order_relaxed);\n"
     "        atomic_fetch_add_explicit(&sums[base + 2u], uint(mixed * 8.0f), memory_order_relaxed);\n"
     "        atomic_fetch_add_explicit(&sums[base + 3u], 1u, memory_order_relaxed);\n"
     "        if (!band) break;\n"
     "    }\n"
     "}\n";

static NSString *const TurnSource =
     // The camera's turn (built with FrameGenSource in a second library: if it does not build, frames are made without it).
     // A first-person camera turning about its centre moves every far point of the picture by one rotation, with the
     // pixels nearer the sides moving further (more than three times at Minecraft's 70 degrees). The rotation and the
     // focal length are found by lining the two frames up, then offered to the searches and to select as one more motion
     // for every cell and pixel; the pixels that take it are then made along the camera's turn itself.
    @"struct Turn {\n"
     "    float w[3];     // the rotation from A's camera to B's (a rotation vector, radians)\n"
     "    float logf;     // the log of the focal length, in frame pixels\n"
     "    float fits;     // the share of the pixels both frames see that match once turned\n"
     "    int valid;      // the turn is offered\n"
     "    float cost;     // the middle's best shift's mean difference\n"
     "    float shiftX;   // that shift, in frame pixels\n"
     "    float shiftY;\n"
     "    float ra[9];    // the rotation by -w/2 (row by row): from the frame halfway to A\n"
     "    float rb[9];    // by w/2: to B\n"
     "    float g[9];     // from A to B, in pixels from the centre\n"
     "    float cx;       // the frame's centre\n"
     "    float cy;\n"
     "    float f;        // the focal length\n"
     "    atomic_uint taken;  // the pixels (at half the size) select gave the turn\n"
     "    uint pixels;        // the pixels at half the size\n"
     "};\n"
     "\n"
     "struct TurnKeep {\n"
     "    float logRel;   // the log of the focal length over the frame's height, kept from frame to frame\n"
     "    float turns;    // the frames that have updated it\n"
     "    float unused0;\n"
     "    float unused1;\n"
     "};\n"
     "\n"
     "struct TurnFitParams {\n"
     "    int reach;          // the middle's shifts tried, each way, in sixteenth-size pixels\n"
     "    float width;        // the frame's size\n"
     "    float height;\n"
     "    float sigma;        // the difference at which a pixel counts half\n"
     "    int iterations;     // at each of the three sizes\n"
     "    float minFits;      // the share of matching pixels below which the turn is not offered\n"
     "    float minTurn;      // the turn (radians) from which the focal length found is kept\n"
     "    int threads;        // the threadgroup's\n"
     "};\n"
     "\n"
     "struct TurnSelect {\n"
     "    float hold;     // as Compose's\n"
     "    float bias;     // the cost taken off the turn's motion: it is kept unless the local one matches clearly better\n"
     "    float veto;     // a pixel whose own motion matches this much better keeps it\n"
     "    int block;      // the turn is chosen for blocks of block x block pixels (at half the size), by their summed costs\n"
     "    int useHeld;    // the held counts belong to this frame\n"
     "    int unused0;\n"
     "    int unused1;\n"
     "    int unused2;\n"
     "};\n"
     "\n"
     // r: a 3x3 rotation, row by row.
     "static void rodrigues(float3 w, thread float *r) {\n"
     "    float t = sqrt(dot(w, w));\n"
     "    float a = t < 1e-6f ? 1.0f : sin(t) / t;\n"
     "    float b = t < 1e-6f ? 0.5f : (1.0f - cos(t)) / (t * t);\n"
     // r = I + a K + b K K, K the cross product with w.
     "    float k[9] = {0.0f, -w.z, w.y, w.z, 0.0f, -w.x, -w.y, w.x, 0.0f};\n"
     "    for (int i = 0; i < 3; i++)\n"
     "        for (int j = 0; j < 3; j++) {\n"
     "            float kk = k[3 * i] * k[j] + k[3 * i + 1] * k[3 + j] + k[3 * i + 2] * k[6 + j];\n"
     "            r[3 * i + j] = (i == j ? 1.0f : 0.0f) + a * k[3 * i + j] + b * kk;\n"
     "        }\n"
     "}\n"
     "\n"
     // Where a camera turned by r sees the point q of the frame (pixels; c the centre, f the focal length).
     "static float2 seenR(thread const float *r, float2 q, float2 c, float f) {\n"
     "    float3 x = float3((q.x - c.x) / f, (q.y - c.y) / f, 1.0f);\n"
     "    float px = r[0] * x.x + r[1] * x.y + r[2];\n"
     "    float py = r[3] * x.x + r[4] * x.y + r[5];\n"
     "    float pz = r[6] * x.x + r[7] * x.y + r[8];\n"
     "    return pz > 0.05f ? float2(px / pz * f + c.x, py / pz * f + c.y) : float2(-1e6f);\n"
     "}\n"
     "\n"
     "static float2 seenT(threadgroup const float *r, float2 q, float2 c, float f) {\n"
     "    float3 x = float3((q.x - c.x) / f, (q.y - c.y) / f, 1.0f);\n"
     "    float px = r[0] * x.x + r[1] * x.y + r[2];\n"
     "    float py = r[3] * x.x + r[4] * x.y + r[5];\n"
     "    float pz = r[6] * x.x + r[7] * x.y + r[8];\n"
     "    return pz > 0.05f ? float2(px / pz * f + c.x, py / pz * f + c.y) : float2(-1e6f);\n"
     "}\n"
     "\n"
     "static float2 seenTurn(device const float *m, float2 q, float2 c, float f) {\n"
     "    float r[9];\n"
     "    for (int i = 0; i < 9; i++) r[i] = m[i];\n"
     "    return seenR(r, q, c, f);\n"
     "}\n"
     "\n"
     // The generator's motion d at the point q (frame pixels): A's point p and B's G(p) have q halfway between them, so
     // p + G(p) = 2q, found by Newton's steps from p = q; d = q - p.
     "static float2 turnMotion(device const Turn &t, float2 q) {\n"
     "    float2 c = float2(t.cx, t.cy);\n"
     "    float2 m = q - c;\n"
     "    float2 p = m;\n"
     "    for (int i = 0; i < 5; i++) {\n"
     "        float w = t.g[6] * p.x + t.g[7] * p.y + t.g[8];\n"
     "        float u = (t.g[0] * p.x + t.g[1] * p.y + t.g[2]) / w;\n"
     "        float v = (t.g[3] * p.x + t.g[4] * p.y + t.g[5]) / w;\n"
     "        float fx = p.x + u - 2.0f * m.x, fy = p.y + v - 2.0f * m.y;\n"
     "        float ja = 1.0f + (t.g[0] - u * t.g[6]) / w, jb = (t.g[1] - u * t.g[7]) / w;\n"
     "        float jc = (t.g[3] - v * t.g[6]) / w, je = 1.0f + (t.g[4] - v * t.g[7]) / w;\n"
     "        float det = ja * je - jb * jc;\n"
     "        if (fabs(det) < 1e-6f) break;\n"
     "        p = p - float2(je * fx - jb * fy, -jc * fx + ja * fy) / det;\n"
     "    }\n"
     "    return m - p;\n"
     "}\n"
     "\n"
     // matchCross with A's and B's points apart (both at half the size).
     "static float matchCrossPair(texture2d<float, access::sample> a, texture2d<float, access::sample> b, float2 pa,\n"
     "                            float2 pb) {\n"
     "    const float2 around[4] = {float2(-1.0f, 0.0f), float2(1.0f, 0.0f), float2(0.0f, -1.0f), float2(0.0f, 1.0f)};\n"
     "    float cost = 2.0f * fabs(a.sample(bilinear, pa).r - b.sample(bilinear, pb).r);\n"
     "    for (int i = 0; i < 4; i++) cost += fabs(a.sample(bilinear, pa + around[i]).r - b.sample(bilinear, pb + around[i]).r);\n"
     "    return cost / 6.0f;\n"
     "}\n"
     "\n"
     // Every shift of the middle of the frame (a quarter to three quarters across, 15% to 70% down: clear of most bars and
     // of a held item) at a sixteenth of the size, the differences capped so a few odd pixels do not decide. One thread a
     // shift; costs[(y + reach) * side + x + reach].
     "kernel void turnShift(texture2d<float, access::read> a [[texture(0)]],\n"
     "                      texture2d<float, access::read> b [[texture(1)]],\n"
     "                      device float *costs [[buffer(0)]],\n"
     "                      constant int &reach [[buffer(1)]],\n"
     "                      uint2 gid [[thread_position_in_grid]]) {\n"
     "    int side = 2 * reach + 1;\n"
     "    if (int(gid.x) >= side || int(gid.y) >= side) return;\n"
     "    int tx = int(gid.x) - reach, ty = int(gid.y) - reach;\n"
     "    int hx = int(floor(float(tx) * 0.5f)), hy = int(floor(float(ty) * 0.5f));\n"
     "    int w = int(a.get_width()), h = int(a.get_height());\n"
     "    int x0 = w / 4, x1 = (3 * w) / 4, y0 = (15 * h) / 100, y1 = (70 * h) / 100;\n"
     "    float sum = 0.0f;\n"
     "    int n = 0, total = 0;\n"
     "    for (int y = y0; y < y1; y++)\n"
     "        for (int x = x0; x < x1; x++) {\n"
     "            total++;\n"
     "            int ax = x - hx, ay = y - hy, bx = ax + tx, by = ay + ty;\n"
     "            if (ax < 0 || ay < 0 || bx < 0 || by < 0 || ax >= w || ay >= h || bx >= w || by >= h) continue;\n"
     "            sum += min(fabs(a.read(uint2(ax, ay)).r - b.read(uint2(bx, by)).r), 0.1f);\n"
     "            n++;\n"
     "        }\n"
     "    costs[gid.y * uint(side) + gid.x] = 2 * n > total ? sum / float(n) : 1e30f;\n"
     "}\n"
     "\n"
     // The pixels of one size, each thread its share: the sums of Gauss-Newton's normal equations for (pitch, yaw, roll,
     // log f), each pixel weighed by how well it matches (a Cauchy weight: what moves on its own counts little).
     // sets: 9 parameter sets (the current one, then each parameter a step up and down), each R(-w/2), R(w/2) and f.
     "static void addUp(texture2d<float, access::sample> la, texture2d<float, access::sample> lb, float2 c, float s,\n"
     "                  threadgroup const float *sets, float sigma, uint tid, int threads, thread float *acc) {\n"
     "    const float steps[4] = {1e-3f, 1e-3f, 1e-3f, 1e-2f};\n"
     "    int w = int(la.get_width()), h = int(la.get_height());\n"
     "    for (int i = int(tid); i < w * h; i += threads) {\n"
     "        float2 q = float2(float(i % w) + 0.5f, float(i / w) + 0.5f) / s;\n"
     "        float2 pos[18];\n"
     "        for (int k = 0; k < 9; k++) {\n"
     "            float f = sets[19 * k + 18];\n"
     "            pos[2 * k] = seenT(sets + 19 * k, q, c, f) * s;\n"
     "            pos[2 * k + 1] = seenT(sets + 19 * k + 9, q, c, f) * s;\n"
     "        }\n"
     "        float2 pa = pos[0], pb = pos[1];\n"
     "        if (pa.x <= 0.0f || pa.y <= 0.0f || pa.x >= float(w) || pa.y >= float(h) || pb.x <= 0.0f || pb.y <= 0.0f ||\n"
     "            pb.x >= float(w) || pb.y >= float(h))\n"
     "            continue;\n"
     "        float va = la.sample(bilinear, pa).r, vb = lb.sample(bilinear, pb).r;\n"
     "        float2 ga = 0.5f * float2(la.sample(bilinear, pa + float2(1.0f, 0.0f)).r - la.sample(bilinear, pa - float2(1.0f, 0.0f)).r,\n"
     "                                  la.sample(bilinear, pa + float2(0.0f, 1.0f)).r - la.sample(bilinear, pa - float2(0.0f, 1.0f)).r);\n"
     "        float2 gb = 0.5f * float2(lb.sample(bilinear, pb + float2(1.0f, 0.0f)).r - lb.sample(bilinear, pb - float2(1.0f, 0.0f)).r,\n"
     "                                  lb.sample(bilinear, pb + float2(0.0f, 1.0f)).r - lb.sample(bilinear, pb - float2(0.0f, 1.0f)).r);\n"
     "        float r = va - vb;\n"
     "        float j[4];\n"
     "        for (int k = 0; k < 4; k++) {\n"
     "            float2 da = pos[2 + 4 * k] - pos[4 + 4 * k], db = pos[3 + 4 * k] - pos[5 + 4 * k];\n"
     "            j[k] = (ga.x * da.x + ga.y * da.y - gb.x * db.x - gb.y * db.y) / (2.0f * steps[k]);\n"
     "        }\n"
     "        float e = r / sigma;\n"
     "        float wgt = 1.0f / (1.0f + e * e);\n"
     "        int n = 0;\n"
     "        for (int x = 0; x < 4; x++)\n"
     "            for (int y = x; y < 4; y++) acc[n++] += wgt * j[x] * j[y];\n"
     "        for (int x = 0; x < 4; x++) acc[10 + x] += wgt * j[x] * r;\n"
     "        acc[14] += 1.0f;\n"
     "        acc[15] += fabs(r) < 0.03f ? 1.0f : 0.0f;\n"
     "    }\n"
     "}\n"
     "\n"
     // The whole fit in one threadgroup: the best shift of the middle gives the start (with the focal length kept from
     // earlier frames), then Gauss-Newton at a sixteenth, an eighth and a quarter of the size. Writes the turn, and keeps
     // the focal length found when the turn is large enough to show it.
     "kernel void turnFit(texture2d<float, access::sample> a1 [[texture(0)]],\n"
     "                    texture2d<float, access::sample> b1 [[texture(1)]],\n"
     "                    texture2d<float, access::sample> a2 [[texture(2)]],\n"
     "                    texture2d<float, access::sample> b2 [[texture(3)]],\n"
     "                    texture2d<float, access::sample> a3 [[texture(4)]],\n"
     "                    texture2d<float, access::sample> b3 [[texture(5)]],\n"
     "                    device const float *costs [[buffer(0)]],\n"
     "                    device TurnKeep &keep [[buffer(1)]],\n"
     "                    device Turn &out [[buffer(2)]],\n"
     "                    constant TurnFitParams &tp [[buffer(3)]],\n"
     "                    uint tid [[thread_index_in_threadgroup]],\n"
     "                    uint lane [[thread_index_in_simdgroup]],\n"
     "                    uint group [[simdgroup_index_in_threadgroup]],\n"
     "                    uint groups [[simdgroups_per_threadgroup]]) {\n"
     "    threadgroup float p[4];\n"
     "    threadgroup float sets[9 * 19];\n"
     "    threadgroup float partial[32 * 16];\n"
     "    threadgroup int failed[1];\n"
     "    const float steps[4] = {1e-3f, 1e-3f, 1e-3f, 1e-2f};\n"
     "    float2 c = float2(tp.width * 0.5f, tp.height * 0.5f);\n"
     "    if (tid == 0) {\n"
     "        int side = 2 * tp.reach + 1;\n"
     "        int bi = 0;\n"
     "        float bc = 1e30f;\n"
     "        for (int i = 0; i < side * side; i++)\n"
     "            if (costs[i] < bc) {\n"
     "                bc = costs[i];\n"
     "                bi = i;\n"
     "            }\n"
     "        int bx = bi % side, by = bi / side;\n"
     "        float l = bx > 0 ? min(costs[bi - 1], 1.0f) : bc, r = bx < side - 1 ? min(costs[bi + 1], 1.0f) : bc;\n"
     "        float u = by > 0 ? min(costs[bi - side], 1.0f) : bc, d = by < side - 1 ? min(costs[bi + side], 1.0f) : bc;\n"
     "        float tx = (float(bx - tp.reach) + between(l, bc, r)) * 16.0f;\n"
     "        float ty = (float(by - tp.reach) + between(u, bc, d)) * 16.0f;\n"
     "        float lr = keep.logRel;\n"
     "        float f0 = exp(lr > -3.0f && lr < 4.0f ? lr : 0.223f) * tp.height;\n"
     "        p[0] = -2.0f * atan(ty / (2.0f * f0));\n"
     "        p[1] = 2.0f * atan(tx / (2.0f * f0));\n"
     "        p[2] = 0.0f;\n"
     "        p[3] = log(f0);\n"
     "        out.cost = bc;\n"
     "        out.shiftX = tx;\n"
     "        out.shiftY = ty;\n"
     "        failed[0] = bc >= 1e29f ? 1 : 0;\n"
     "    }\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    float acc[16];\n"
     "    for (int pass = 0; pass < 3 * tp.iterations + 1; pass++) {\n"
     "        int level = pass >= 3 * tp.iterations ? 1 : 3 - pass / tp.iterations;\n"
     "        float s = 1.0f / float(2 << level);\n"
     "        if (tid == 0) {\n"
     "            for (int k = 0; k < 9; k++) {\n"
     "                float q[4] = {p[0], p[1], p[2], p[3]};\n"
     "                if (k > 0) q[(k - 1) / 2] += ((k - 1) % 2 == 0 ? 1.0f : -1.0f) * steps[(k - 1) / 2];\n"
     "                float3 w = float3(q[0], q[1], q[2]);\n"
     "                float r[9];\n"
     "                rodrigues(w * -0.5f, r);\n"
     "                for (int i = 0; i < 9; i++) sets[19 * k + i] = r[i];\n"
     "                rodrigues(w * 0.5f, r);\n"
     "                for (int i = 0; i < 9; i++) sets[19 * k + 9 + i] = r[i];\n"
     "                sets[19 * k + 18] = exp(q[3]);\n"
     "            }\n"
     "        }\n"
     "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "        for (int i = 0; i < 16; i++) acc[i] = 0.0f;\n"
     "        if (level == 3) addUp(a3, b3, c, s, sets, tp.sigma, tid, tp.threads, acc);\n"
     "        else if (level == 2) addUp(a2, b2, c, s, sets, tp.sigma, tid, tp.threads, acc);\n"
     "        else addUp(a1, b1, c, s, sets, tp.sigma, tid, tp.threads, acc);\n"
     "        for (int i = 0; i < 16; i++) {\n"
     "            float v = simd_sum(acc[i]);\n"
     "            if (lane == 0) partial[16 * group + i] = v;\n"
     "        }\n"
     "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "        if (tid == 0) {\n"
     "            float m[16];\n"
     "            for (int i = 0; i < 16; i++) m[i] = 0.0f;\n"
     "            for (uint g = 0; g < groups; g++)\n"
     "                for (int i = 0; i < 16; i++) m[i] += partial[16 * g + i];\n"
     "            if (pass == 3 * tp.iterations) {\n"
     // The last pass only counts: the share of the pixels both frames see that match.
     "                out.fits = m[14] > 0.0f ? m[15] / m[14] : 0.0f;\n"
     "            } else {\n"
     "                float a[4][5];\n"
     "                int n = 0;\n"
     "                for (int x = 0; x < 4; x++)\n"
     "                    for (int y = x; y < 4; y++) {\n"
     "                        a[x][y] = m[n];\n"
     "                        a[y][x] = m[n];\n"
     "                        n++;\n"
     "                    }\n"
     "                for (int x = 0; x < 4; x++) {\n"
     "                    a[x][x] = a[x][x] * 1.01f + 1e-9f;\n"
     "                    a[x][4] = -m[10 + x];\n"
     "                }\n"
     // Gaussian elimination with partial pivoting.
     "                bool ok = true;\n"
     "                for (int col = 0; col < 4 && ok; col++) {\n"
     "                    int piv = col;\n"
     "                    for (int row = col + 1; row < 4; row++)\n"
     "                        if (fabs(a[row][col]) > fabs(a[piv][col])) piv = row;\n"
     "                    if (fabs(a[piv][col]) < 1e-20f) {\n"
     "                        ok = false;\n"
     "                        break;\n"
     "                    }\n"
     "                    for (int k = 0; k < 5; k++) {\n"
     "                        float t = a[col][k];\n"
     "                        a[col][k] = a[piv][k];\n"
     "                        a[piv][k] = t;\n"
     "                    }\n"
     "                    for (int row = col + 1; row < 4; row++) {\n"
     "                        float fct = a[row][col] / a[col][col];\n"
     "                        for (int k = col; k < 5; k++) a[row][k] -= fct * a[col][k];\n"
     "                    }\n"
     "                }\n"
     "                if (ok) {\n"
     "                    float x[4];\n"
     "                    for (int row = 3; row >= 0; row--) {\n"
     "                        float v = a[row][4];\n"
     "                        for (int k = row + 1; k < 4; k++) v -= a[row][k] * x[k];\n"
     "                        x[row] = v / a[row][row];\n"
     "                    }\n"
     "                    for (int k = 0; k < 3; k++) p[k] += clamp(x[k], -0.05f, 0.05f);\n"
     "                    p[3] = clamp(p[3] + clamp(x[3], -0.3f, 0.3f), log(100.0f), log(20000.0f));\n"
     "                    for (int k = 0; k < 4; k++)\n"
     "                        if (isnan(p[k])) failed[0] = 1;\n"
     "                }\n"
     "            }\n"
     "        }\n"
     "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    }\n"
     "    if (tid == 0) {\n"
     "        float3 w = float3(p[0], p[1], p[2]);\n"
     "        float f = exp(p[3]);\n"
     "        for (int k = 0; k < 3; k++) out.w[k] = p[k];\n"
     "        out.logf = p[3];\n"
     "        out.f = f;\n"
     "        out.cx = c.x;\n"
     "        out.cy = c.y;\n"
     "        float r[9];\n"
     "        rodrigues(w * -0.5f, r);\n"
     "        for (int i = 0; i < 9; i++) out.ra[i] = r[i];\n"
     "        rodrigues(w * 0.5f, r);\n"
     "        for (int i = 0; i < 9; i++) out.rb[i] = r[i];\n"
     // From A to B about the centre: diag(f, f, 1) R(w) diag(1/f, 1/f, 1), scaled so g[8] is 1.
     "        rodrigues(w, r);\n"
     "        float g[9] = {r[0], r[1], r[2] * f, r[3], r[4], r[5] * f, r[6] / f, r[7] / f, r[8]};\n"
     "        for (int i = 0; i < 9; i++) out.g[i] = g[i] / g[8];\n"
     "        bool good = failed[0] == 0 && out.fits >= tp.minFits && !isnan(out.fits);\n"
     "        out.valid = good ? 1 : 0;\n"
     "        atomic_store_explicit(&out.taken, 0u, memory_order_relaxed);\n"
     "        float turned = sqrt(dot(w, w));\n"
     "        if (good && turned >= tp.minTurn) {\n"
     "            float rel = p[3] - log(tp.height);\n"
     "            keep.logRel = keep.turns > 0.0f ? 0.7f * keep.logRel + 0.3f * rel : rel;\n"
     "            keep.turns += 1.0f;\n"
     "        }\n"
     "    }\n"
     "}\n"
     "\n"
     // The search of the eighth and quarter sizes with the turn's motion tried for each cell as well, its cost lowered by
     // bias (no pull towards the coarser motion: it is the camera's).
     "kernel void searchTurn(texture2d<float, access::sample> a [[texture(0)]],\n"
     "                       texture2d<float, access::sample> b [[texture(1)]],\n"
     "                       texture2d<float, access::read> prior [[texture(2)]],\n"
     "                       texture2d<float, access::read> past [[texture(3)]],\n"
     "                       texture2d<float, access::write> dest [[texture(4)]],\n"
     "                       texture2d<float, access::sample> sa [[texture(5)]],\n"
     "                       texture2d<float, access::sample> sb [[texture(6)]],\n"
     "                       constant Search &s [[buffer(0)]],\n"
     "                       device atomic_uint *totals [[buffer(1)]],\n"
     "                       device const Turn &turn [[buffer(2)]],\n"
     "                       constant float &bias [[buffer(3)]],\n"
     "                       uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    float2 at = (float2(gid) + 0.5f) * s.cell;\n"
     "    float2 centre = at * s.scale;\n"
     "    Best best = {float2(0.0f), 1e30f, 0.0f};\n"
     "    Tried tried;\n"
     "    tried.n = 0;\n"
     "    int2 last = int2(prior.get_width() - 1, prior.get_height() - 1);\n"
     "    int2 c = clamp(int2(at / s.priorCell), int2(0), last);\n"
     "    float2 guide = prior.read(uint2(c)).xy;\n"
     "    float here = s.flat > 0.0f ? kept(sa, sb, centre, float2(0.0f)) : 0.0f;\n"
     "    const int2 around[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};\n"
     "    for (int i = 0; i < 5; i++) {\n"
     "        float2 d = prior.read(uint2(clamp(c + around[i], int2(0), last))).xy;\n"
     "        if (untried(tried, d)) consider(best, d, guide, s, a, b, sa, sb, centre, here);\n"
     "    }\n"
     "    if (s.temporal != 0) {\n"
     "        int2 end = int2(past.get_width() - 1, past.get_height() - 1);\n"
     "        float2 d = past.read(uint2(clamp(int2(at / s.pastCell), int2(0), end))).xy;\n"
     "        if (untried(tried, d)) consider(best, d, guide, s, a, b, sa, sb, centre, here);\n"
     "    }\n"
     "    if (untried(tried, float2(0.0f))) consider(best, float2(0.0f), guide, s, a, b, sa, sb, centre, here);\n"
     "    if (turn.valid != 0) {\n"
     "        float2 d = turnMotion(turn, at);\n"
     "        if (untried(tried, d)) {\n"
     "            float m = match(a, b, centre, d * s.scale, s.window);\n"
     "            float cost = m - bias;\n"
     "            if (s.flat > 0.0f) cost += flatLoss(here, kept(sa, sb, centre, d * s.scale), s.flat);\n"
     "            if (cost < best.cost) {\n"
     "                best.d = d;\n"
     "                best.cost = cost;\n"
     "                best.match = m;\n"
     "            }\n"
     "        }\n"
     "    }\n"
     "    if (s.refine > 0.0f) {\n"
     "        float2 from = best.d;\n"
     "        float stride = s.refine / s.scale;\n"
     "        for (int y = -1; y <= 1; y++)\n"
     "            for (int x = -1; x <= 1; x++) {\n"
     "                float2 d = from + float2(float(x), float(y)) * stride;\n"
     "                if ((x != 0 || y != 0) && untried(tried, d)) consider(best, d, guide, s, a, b, sa, sb, centre, here);\n"
     "            }\n"
     "    }\n"
     "    dest.write(float4(best.d, 0.0f, 0.0f), gid);\n"
     "    if (s.stats != 0) addTotals(totals, best.match, best.d);\n"
     "}\n"
     "\n"
     // After select: for each pixel (half size), how much worse the turn's points match than select's motion (1: not
     // offered, held still, or outside both frames).
     "kernel void chooseTurn(texture2d<float, access::sample> a [[texture(0)]],\n"
     "                       texture2d<float, access::sample> b [[texture(1)]],\n"
     "                       texture2d<float, access::read> selected [[texture(2)]],\n"
     "                       texture2d<float, access::read> held [[texture(3)]],\n"
     "                       texture2d<float, access::write> diff [[texture(4)]],\n"
     "                       device const Turn &turn [[buffer(0)]],\n"
     "                       constant TurnSelect &s [[buffer(1)]],\n"
     "                       uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= diff.get_width() || gid.y >= diff.get_height()) return;\n"
     "    if (turn.valid == 0 || (s.useHeld != 0 && held.read(gid).r >= s.hold)) {\n"
     "        diff.write(float4(1.0f), gid);\n"
     "        return;\n"
     "    }\n"
     "    float2 centre = float2(gid) + 0.5f;\n"
     "    float2 d = selected.read(gid).xy;\n"
     "    float own = matchCross(a, b, centre, d * 0.5f);\n"
     "    float2 q = centre * 2.0f, c = float2(turn.cx, turn.cy);\n"
     "    float2 pa = seenTurn(turn.ra, q, c, turn.f), pb = seenTurn(turn.rb, q, c, turn.f);\n"
     "    float2 size = float2(float(a.get_width()), float(a.get_height())) * 2.0f;\n"
     "    bool inA = all(pa >= 0.0f) && all(pa <= size), inB = all(pb >= 0.0f) && all(pb <= size);\n"
     "    if (!inA && !inB) {\n"
     "        diff.write(float4(1.0f), gid);\n"
     "        return;\n"
     "    }\n"
     "    diff.write(float4(matchCrossPair(a, b, pa * 0.5f, pb * 0.5f) - own), gid);\n"
     "}\n"
     "\n"
     // Gives the turn to whole blocks whose pixels match it, together, about as well as their own motions (and not to a
     // pixel of them that matches it much worse): its motion goes into select's field, and flag marks the pixel for
     // composeTurn.
     "kernel void takeTurn(texture2d<float, access::read> diff [[texture(0)]],\n"
     "                     texture2d<float, access::write> selected [[texture(1)]],\n"
     "                     texture2d<float, access::write> flag [[texture(2)]],\n"
     "                     device Turn &turn [[buffer(0)]],\n"
     "                     constant TurnSelect &s [[buffer(1)]],\n"
     "                     uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= diff.get_width() || gid.y >= diff.get_height()) return;\n"
     "    if (gid.x == 0 && gid.y == 0) turn.pixels = diff.get_width() * diff.get_height();\n"
     "    if (turn.valid == 0) {\n"
     "        flag.write(float4(0.0f), gid);\n"
     "        return;\n"
     "    }\n"
     "    int2 last = int2(diff.get_width() - 1, diff.get_height() - 1);\n"
     "    int2 origin = (int2(gid) / s.block) * s.block;\n"
     "    float sum = 0.0f;\n"
     "    for (int y = 0; y < s.block; y++)\n"
     "        for (int x = 0; x < s.block; x++) sum += diff.read(uint2(min(origin + int2(x, y), last))).r;\n"
     "    float own = diff.read(gid).r;\n"
     "    bool take = sum / float(s.block * s.block) - s.bias <= 0.0f && own <= s.veto;\n"
     "    if (take) {\n"
     "        selected.write(float4(turnMotion(turn, (float2(gid) + 0.5f) * 2.0f), 0.0f, 0.0f), gid);\n"
     "        atomic_fetch_add_explicit(&turn.taken, 1u, memory_order_relaxed);\n"
     "    }\n"
     "    flag.write(float4(take ? 1.0f : 0.0f), gid);\n"
     "}\n"
     "\n"
     // compose, with the pixels given to the turn made where the turned camera sees them: at time `at` the camera has
     // turned by at w from A's, so A shows the point turned back by at w and B turned on by (1 - at) w.
     "kernel void composeTurn(texture2d<float, access::sample> a [[texture(0)]],\n"
     "                        texture2d<float, access::sample> b [[texture(1)]],\n"
     "                        texture2d<float, access::read> field [[texture(2)]],\n"
     "                        texture2d<float, access::write> dest [[texture(3)]],\n"
     "                        texture2d<float, access::read> held [[texture(4)]],\n"
     "                        texture2d<float, access::read> flag [[texture(5)]],\n"
     "                        constant Compose &s [[buffer(0)]],\n"
     "                        device const uint *totals [[buffer(1)]],\n"
     "                        device const Turn &turn [[buffer(2)]],\n"
     "                        uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    if (totals[2] > 0u && float(totals[0]) / 1024.0f > s.cut * float(totals[2])) {\n"
     "        dest.write(b.read(gid), gid);\n"
     "        return;\n"
     "    }\n"
     "    if (s.sharp != 0) {\n"
     "        float4 pa = a.read(gid), pb = b.read(gid);\n"
     "        if (all(pa.rgb == pb.rgb)) {\n"
     "            int2 h = int2(gid / 2u), end = int2(held.get_width() - 1, held.get_height() - 1);\n"
     "            const int2 around[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};\n"
     "            float most = 0.0f;\n"
     "            for (int i = 0; i < 5; i++) most = max(most, held.read(uint2(clamp(h + around[i], int2(0), end))).r);\n"
     "            if (most >= s.hold) {\n"
     "                dest.write(float4(pa.rgb, 1.0f), gid);\n"
     "                return;\n"
     "            }\n"
     "        }\n"
     "    }\n"
     "    float2 p = float2(gid) + 0.5f;\n"
     "    float2 size = float2(float(a.get_width()), float(a.get_height()));\n"
     "    if (turn.valid != 0) {\n"
     "        float2 c = float2(turn.cx, turn.cy);\n"
     "        float3 w = float3(turn.w[0], turn.w[1], turn.w[2]);\n"
     "        float r[9];\n"
     "        rodrigues(w * (0.5f - s.at), r);\n"
     "        float2 h = seenR(r, p, c, turn.f);\n"
     "        int2 fend = int2(flag.get_width() - 1, flag.get_height() - 1);\n"
     "        if (flag.read(uint2(clamp(int2(floor(h * 0.5f)), int2(0), fend))).r > 0.5f) {\n"
     "            rodrigues(w * -s.at, r);\n"
     "            float2 from = seenR(r, p, c, turn.f);\n"
     "            rodrigues(w * (1.0f - s.at), r);\n"
     "            float2 to = seenR(r, p, c, turn.f);\n"
     "            float4 ca = a.sample(bilinear, from);\n"
     "            float4 cb = b.sample(bilinear, to);\n"
     "            dest.write(float4(mix(ca.rgb, cb.rgb, weight_b(s.at, from, to, size)), 1.0f), gid);\n"
     "            return;\n"
     "        }\n"
     "    }\n"
     "    uint2 end = uint2(field.get_width() - 1, field.get_height() - 1);\n"
     "    float2 d = field.read(min(gid / 2u, end)).xy;\n"
     "    if (s.at == 0.5f) {\n"
     "        float2 from = p - d, to = p + d;\n"
     "        float4 ca = a.sample(bilinear, from);\n"
     "        float4 cb = b.sample(bilinear, to);\n"
     "        dest.write(float4(mix(ca.rgb, cb.rgb, weight_b(0.5f, from, to, size)), 1.0f), gid);\n"
     "        return;\n"
     "    }\n"
     "    float2 halfway = p + (1.0f - 2.0f * s.at) * d;\n"
     "    d = field.read(uint2(clamp(int2(floor(halfway * 0.5f)), int2(0), int2(end)))).xy;\n"
     "    float2 from = p - 2.0f * s.at * d, to = p + 2.0f * (1.0f - s.at) * d;\n"
     "    float4 ca = a.sample(bilinear, from);\n"
     "    float4 cb = b.sample(bilinear, to);\n"
     "    dest.write(float4(mix(ca.rgb, cb.rgb, weight_b(s.at, from, to, size)), 1.0f), gid);\n"
     "}\n";

// The shaders' parameter blocks, field for field.
typedef struct {
    float scale, cell, priorCell, pastCell;
    int window;
    float smooth, still, refine;
    int temporal, stats;
    float flat, unused1;
} SearchParams;
typedef struct {
    float cell;
    int window;
    float still;
    int sharp;
    float spread;
    int fresh;
    float unchanged, hold;
    float flat, verify;
} SelectParams;
typedef struct {
    float cut;
    int sharp;
    float hold, at;
} ComposeParams;
// The turn's (TurnSource), field for field.
typedef struct {
    float w[3], logf, fits;
    int32_t valid;
    float cost, shiftX, shiftY;
    float ra[9], rb[9], g[9];
    float cx, cy, f;
    uint32_t taken, pixels;
} TurnState;
typedef struct { float logRel, turns, unused0, unused1; } TurnKeepState;
typedef struct {
    int32_t reach;
    float width, height, sigma;
    int32_t iterations;
    float minFits, minTurn;
    int32_t threads;
} TurnFitParams;
typedef struct {
    float hold, bias, veto;
    int32_t block, useHeld, unused0, unused1, unused2;
} TurnSelectParams;
typedef struct { simd_int2 offset, barOrigin, barSize, barSource, centre, patchOrigin, patchSize, patchSource, patchOffset; } TestParams;
typedef struct { simd_int2 lo, hi, barOrigin, barSize, centre, patchOrigin, patchSize; int band; } RegionParams;

// Mean match cost above which two frames are taken not to show the same scene (compose's cut).
static const float CutCost = 0.12f;
// The detail rule's cost per unit of detail a motion loses (flatLoss), and the match above which select looks
// further (Select.verify). Both were chosen on frames saved from the game, with a copy of these shaders.
static const float FlatCost = 1.0f;
static const float VerifyCost = 0.03f;
// The coarse kernel's cells per threadgroup side (Tile in the shader).
static const NSUInteger CoarseTile = 8;
// The probe's chain of multiply-adds.
static const uint32_t ProbeSteps = 32768;
// Frames in a row a 2x2 block must not have changed for to be kept still (the presets).
static const float HoldFrames = 3;
// The camera's turn (turn): the middle's shifts tried each way, in sixteenth-size pixels (192 frame pixels); the
// difference at which a pixel counts half in the fit; Gauss-Newton's steps at each size; the share of the pixels that
// must match once turned; the turn from which the focal length found is kept (about 3 degrees); the cost taken off the
// turn's motion and the per-pixel veto in select; select's blocks. Chosen on the 213 play frames and frames turned on
// the PC, with a copy of these shaders.
static const int32_t TurnReach = 12;
static const float TurnSigma = 0.04f, TurnMinFits = 0.4f, TurnMinTurn = 0.05f, TurnBias = 0.01f, TurnVeto = 0.04f;
static const int32_t TurnIterations = 4, TurnBlock = 4;

// The side in pixels of the cells the quarter and half sizes find a motion for: larger cells are fewer to search.
static unsigned fieldCell(FrameGenSetting setting) {
    return setting == FrameGenSettingBalanced || setting == FrameGenSettingPerformance ? 16 : 8;
}

static void dispatch2D(id<MTLComputeCommandEncoder> encoder, id<MTLComputePipelineState> pipeline, NSUInteger width,
                       NSUInteger height) {
    NSUInteger side = 8;
    while (side > 1 && side * side > pipeline.maxTotalThreadsPerThreadgroup) side /= 2;
    [encoder setComputePipelineState:pipeline];
    [encoder dispatchThreads:MTLSizeMake(width, height, 1) threadsPerThreadgroup:MTLSizeMake(side, side, 1)];
}

@implementation FrameGenerator {
    id<MTLDevice> _device;
    id<MTLComputePipelineState> _lumaHalf, _lumaDown, _coarseSearch, _search, _refine, _choose, _compose, _spin;
    id<MTLComputePipelineState> _makeFrame, _measure, _coarseDetail, _detailHalf, _detailDown, _spread;
    unsigned _width, _height;
    id<MTLTexture> _frames[2];
    id<MTLTexture> _luma[2][4];  // a half, a quarter, an eighth and a sixteenth of each frame's size
    // The detail rule (flatLoss, quality), for each frame: the detail under each pixel of each level;
    // spread over 5x5 pixels (at half the size, over refine's 13 of them); and at half the size, over select's cross.
    // Made when the detail rule first needs them for a frame (spreadFor:).
    id<MTLTexture> _detail[2][4], _spreadMap[2][4], _crossMap[2];
    BOOL _spreadMade[2];
    id<MTLTexture> _coarse;      // the coarsest level's motion, one per 16x16 pixels
    id<MTLTexture> _mid;         // the eighth size's, one per 16x16 pixels (all but 199)
    id<MTLTexture> _fields[3];   // the finer levels' motion, one per _cell pixels square; one holds the previous frame's
    unsigned _cell;              // fieldCell of the setting _fields were made for
    id<MTLTexture> _selected;    // one motion per 2x2 pixels
    id<MTLTexture> _held[2];     // per 2x2 pixels, the frames in a row they have not changed: last frame's, this one's
    id<MTLTexture> _output;
    id<MTLBuffer> _probeOut;
    int _latest;                 // slot of the latest frame
    int _count;                  // frames added since the last reset, up to 2
    int _past;                   // _fields index of the previous frame's motion, -1 when there is none
    int _final;                  // _fields index of this frame's motion
    int _scratch[2];             // _fields indices this frame's levels write, in turn
    int _heldIndex;              // _held index of the last frame's counts
    BOOL _heldValid;             // they belong to the frame before this one
    id<MTLBuffer> _totals[4];
    unsigned _totalsIndex, _encodes;
    // The camera's turn: its pipelines (nil when they did not build), the middle's shift costs, the focal length kept
    // from frame to frame, the turn found for each of the four last frames (with _totals' index), and at half the size
    // how much worse the turn matches than select's motion and which pixels took it.
    id<MTLComputePipelineState> _turnShift, _turnFit, _searchTurn, _chooseTurn, _takeTurn, _composeTurn;
    NSUInteger _turnThreads;
    id<MTLBuffer> _turnCosts, _turnKeep, _turnStates[4];
    id<MTLTexture> _turnDiff, _turnFlag;
    NSString *_turnError;
    BOOL _turnUsed;  // the last frame searched with the turn (its compositions follow it)
    id<MTLComputePipelineState> _motionOut;  // encodeMotion:'s, made at its first use
    BOOL _motionFailed;
}

+ (instancetype)generatorWithDevice:(id<MTLDevice>)device error:(NSString **)error {
    NSError *failure = nil;
    id<MTLLibrary> library = device ? [device newLibraryWithSource:FrameGenSource options:nil error:&failure] : nil;
    if (!library) {
        if (error) *error = [@"the shaders did not compile: " stringByAppendingString:failure.localizedDescription ?: @"no device"];
        return nil;
    }
    NSArray<NSString *> *names = @[@"lumaHalf", @"lumaDown", @"coarse", @"search", @"refine", @"choose", @"compose",
                                   @"spin", @"makeFrame", @"measure", @"coarseDetail", @"detailHalf", @"detailDown",
                                   @"spread"];
    NSMutableArray<id<MTLComputePipelineState>> *states = [NSMutableArray array];
    for (NSString *name in names) {
        id<MTLFunction> function = [library newFunctionWithName:name];
        id<MTLComputePipelineState> state = function ? [device newComputePipelineStateWithFunction:function error:&failure] : nil;
        if (!state) {
            if (error) *error = [NSString stringWithFormat:@"no pipeline for %@: %@", name, failure.localizedDescription ?: @"no function"];
            return nil;
        }
        [states addObject:state];
    }
    for (int i = 2; i <= 10; i += 8)
        if (states[i].maxTotalThreadsPerThreadgroup < CoarseTile * CoarseTile) {
            if (error) *error = [NSString stringWithFormat:@"the %@ search takes %lu threads a group, not %lu", names[i],
                                 (unsigned long)states[i].maxTotalThreadsPerThreadgroup,
                                 (unsigned long)(CoarseTile * CoarseTile)];
            return nil;
        }
    FrameGenerator *generator = [self new];
    generator->_device = device;
    generator->_lumaHalf = states[0];
    generator->_lumaDown = states[1];
    generator->_coarseSearch = states[2];
    generator->_search = states[3];
    generator->_refine = states[4];
    generator->_choose = states[5];
    generator->_compose = states[6];
    generator->_spin = states[7];
    generator->_makeFrame = states[8];
    generator->_measure = states[9];
    generator->_coarseDetail = states[10];
    generator->_detailHalf = states[11];
    generator->_detailDown = states[12];
    generator->_spread = states[13];
    for (int i = 0; i < 4; i++) {
        generator->_totals[i] = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
        if (!generator->_totals[i]) {
            if (error) *error = @"no memory for the totals";
            return nil;
        }
        memset(generator->_totals[i].contents, 0, 16);
    }
    generator->_probeOut = [device newBufferWithLength:32 * sizeof(float) options:MTLResourceStorageModePrivate];
    if (!generator->_probeOut) {
        if (error) *error = @"no memory for the probe";
        return nil;
    }
    generator->_past = -1;
    [generator buildTurn];
    return generator;
}

// The turn's shaders, in a library of their own (with the generator's, whose helpers they use): when they do not
// build, frames are made as before and turnError says why.
- (void)buildTurn {
    NSError *failure = nil;
    id<MTLLibrary> library = [_device newLibraryWithSource:[FrameGenSource stringByAppendingString:TurnSource]
                                                   options:nil error:&failure];
    if (!library) {
        _turnError = [@"did not compile: " stringByAppendingString:failure.localizedDescription ?: @"?"];
        return;
    }
    NSArray<NSString *> *names = @[@"turnShift", @"turnFit", @"searchTurn", @"chooseTurn", @"takeTurn", @"composeTurn"];
    id<MTLComputePipelineState> states[6];
    for (int i = 0; i < 6; i++) {
        id<MTLFunction> function = [library newFunctionWithName:names[i]];
        states[i] = function ? [_device newComputePipelineStateWithFunction:function error:&failure] : nil;
        if (!states[i]) {
            _turnError = [NSString stringWithFormat:@"no pipeline for %@: %@", names[i],
                                                    failure.localizedDescription ?: @"no function"];
            return;
        }
    }
    // turnFit is one threadgroup adding up per SIMD group, at most 32 of them.
    NSUInteger width = MAX(states[1].threadExecutionWidth, (NSUInteger)1);
    NSUInteger threads = MIN(MIN(states[1].maxTotalThreadsPerThreadgroup, (NSUInteger)1024), 32 * width) / width * width;
    if (threads < 64) {
        _turnError = [NSString stringWithFormat:@"turnFit takes %lu threads a group", (unsigned long)threads];
        return;
    }
    NSUInteger side = 2 * TurnReach + 1;
    _turnCosts = [_device newBufferWithLength:side * side * sizeof(float) options:MTLResourceStorageModePrivate];
    _turnKeep = [_device newBufferWithLength:sizeof(TurnKeepState) options:MTLResourceStorageModeShared];
    BOOL ok = _turnCosts && _turnKeep;
    for (int i = 0; i < 4 && ok; i++) {
        _turnStates[i] = [_device newBufferWithLength:sizeof(TurnState) options:MTLResourceStorageModeShared];
        ok = _turnStates[i] != nil;
        if (ok) memset(_turnStates[i].contents, 0, sizeof(TurnState));
    }
    if (!ok) {
        _turnError = @"no memory for its buffers";
        _turnCosts = _turnKeep = nil;
        for (int i = 0; i < 4; i++) _turnStates[i] = nil;
        return;
    }
    // The first frames' focal length: 1.25 times the height (about 500 px at 402), where the PC's tests started. The fit
    // moves it from there (Minecraft's 70 degrees up and down are 0.71 times the height, 287 px at 402).
    TurnKeepState keep = {logf(1.25f), 0, 0, 0};
    memcpy(_turnKeep.contents, &keep, sizeof(keep));
    _turnShift = states[0];
    _turnFit = states[1];
    _searchTurn = states[2];
    _chooseTurn = states[3];
    _takeTurn = states[4];
    _composeTurn = states[5];
    _turnThreads = threads;
}

// encodeMotion:'s shader: select's motion (one per 2x2 pixels) for every pixel, scaled; none on a cut (compose's test).
static NSString *const MotionSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void motionOut(texture2d<float, access::read> field [[texture(0)]],\n"
     "                      texture2d<float, access::write> dest [[texture(1)]],\n"
     "                      constant float2 &k [[buffer(0)]],\n"
     "                      device const uint *totals [[buffer(1)]],\n"
     "                      uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    bool cut = totals[2] > 0u && float(totals[0]) / 1024.0f > k.y * float(totals[2]);\n"
     "    uint2 end = uint2(field.get_width() - 1, field.get_height() - 1);\n"
     "    float2 d = cut ? float2(0.0f) : field.read(min(gid / 2u, end)).xy * k.x;\n"
     "    dest.write(float4(d, 0.0f, 0.0f), gid);\n"
     "}\n";

- (BOOL)encodeMotion:(id<MTLTexture>)dest scale:(float)scale in:(id<MTLCommandBuffer>)buffer {
    if (!dest || dest.width != _width || dest.height != _height || !_width) return NO;
    if (!_motionOut && !_motionFailed) {
        NSError *failure = nil;
        id<MTLLibrary> library = [_device newLibraryWithSource:MotionSource options:nil error:&failure];
        id<MTLFunction> function = [library newFunctionWithName:@"motionOut"];
        _motionOut = function ? [_device newComputePipelineStateWithFunction:function error:&failure] : nil;
        _motionFailed = _motionOut == nil;
    }
    if (!_motionOut) return NO;
    id<MTLComputeCommandEncoder> encoder = [buffer computeCommandEncoder];
    if (!encoder) return NO;
    simd_float2 k = {scale, CutCost};
    [encoder setTexture:_selected atIndex:0];
    [encoder setTexture:dest atIndex:1];
    [encoder setBytes:&k length:sizeof(k) atIndex:0];
    [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:1];
    dispatch2D(encoder, _motionOut, dest.width, dest.height);
    [encoder endEncoding];
    return YES;
}

- (BOOL)turnAvailable { return _composeTurn != nil; }
- (NSString *)turnError { return _turnError; }
- (id<MTLBuffer>)lastTurn { return _turnUsed ? _turnStates[_totalsIndex] : nil; }

+ (FrameGenTurn)turnIn:(id<MTLBuffer>)buffer {
    FrameGenTurn turn = {0};
    if (!buffer || buffer.length < sizeof(TurnState)) return turn;
    const TurnState *t = buffer.contents;
    const double degrees = 180.0 / M_PI;
    turn.found = YES;
    turn.valid = t->valid != 0;
    turn.pitch = t->w[0] * degrees;
    turn.yaw = t->w[1] * degrees;
    turn.roll = t->w[2] * degrees;
    turn.focal = t->f;
    turn.fits = t->fits;
    turn.taken = t->pixels ? (double)t->taken / t->pixels : 0;
    return turn;
}

- (id<MTLTexture>)texture:(MTLPixelFormat)format width:(NSUInteger)width height:(NSUInteger)height
                    usage:(MTLTextureUsage)usage {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:MAX(width, 1)
                                                                                height:MAX(height, 1) mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = usage;
    return [_device newTextureWithDescriptor:d];
}

- (BOOL)allocateWidth:(unsigned)width height:(unsigned)height {
    const MTLTextureUsage rw = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    _width = _height = 0;
    BOOL ok = YES;
    for (int slot = 0; slot < 2; slot++) {
        _frames[slot] = [self texture:MTLPixelFormatBGRA8Unorm width:width height:height usage:MTLTextureUsageShaderRead];
        ok &= _frames[slot] != nil;
        NSUInteger w = width, h = height;
        for (int level = 0; level < 4; level++) {
            w = (w + 1) / 2;
            h = (h + 1) / 2;
            _luma[slot][level] = [self texture:MTLPixelFormatR16Float width:w height:h usage:rw];
            _detail[slot][level] = [self texture:MTLPixelFormatR16Float width:w height:h usage:rw];
            _spreadMap[slot][level] = [self texture:MTLPixelFormatR16Float width:w height:h usage:rw];
            ok &= _luma[slot][level] && _detail[slot][level] && _spreadMap[slot][level];
        }
        _crossMap[slot] = [self texture:MTLPixelFormatR16Float width:_luma[slot][0].width
                                 height:_luma[slot][0].height usage:rw];
        ok &= _crossMap[slot] != nil;
        _spreadMade[slot] = NO;
        _held[slot] = [self texture:MTLPixelFormatR16Float width:(width + 1) / 2 height:(height + 1) / 2 usage:rw];
        ok &= _held[slot] != nil;
    }
    _coarse = [self texture:MTLPixelFormatRG16Float width:(width + 15) / 16 height:(height + 15) / 16 usage:rw];
    _mid = [self texture:MTLPixelFormatRG16Float width:(width + 15) / 16 height:(height + 15) / 16 usage:rw];
    ok &= [self allocateFieldsWidth:width height:height];
    _selected = [self texture:MTLPixelFormatRG16Float width:(width + 1) / 2 height:(height + 1) / 2 usage:rw];
    _output = [self texture:MTLPixelFormatBGRA8Unorm width:width height:height usage:rw];
    ok &= _coarse && _mid && _selected && _output;
    // The turn's, at select's size (without them frames are made without the turn).
    _turnDiff = _turnFlag = nil;
    if (self.turnAvailable) {
        _turnDiff = [self texture:MTLPixelFormatR16Float width:(width + 1) / 2 height:(height + 1) / 2 usage:rw];
        _turnFlag = [self texture:MTLPixelFormatR8Unorm width:(width + 1) / 2 height:(height + 1) / 2 usage:rw];
    }
    if (ok) {
        _width = width;
        _height = height;
    }
    return ok;
}

// The finer levels' motion, one per cell of the setting's size. Every kernel stops at its texture's edge, so a
// texture made for smaller cells would leave stale cells past the right and bottom of the larger ones.
- (BOOL)allocateFieldsWidth:(unsigned)width height:(unsigned)height {
    const MTLTextureUsage rw = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    unsigned cell = fieldCell(_setting);
    BOOL ok = YES;
    for (int i = 0; i < 3; i++) {
        _fields[i] = [self texture:MTLPixelFormatRG16Float width:(width + cell - 1) / cell
                            height:(height + cell - 1) / cell usage:rw];
        ok &= _fields[i] != nil;
    }
    _cell = cell;
    _past = -1;
    return ok;
}

// A setting with cells of another size remakes the motion textures and forgets the previous frame's motion; the frames
// added so far stay.
- (void)setSetting:(FrameGenSetting)setting {
    _setting = setting;
    if (_width && fieldCell(setting) != _cell && ![self allocateFieldsWidth:_width height:_height]) {
        [self reset];
        _width = _height = 0;  // the next frame allocates everything again
    }
}

- (void)reset {
    _count = 0;
    _past = -1;
    _heldValid = NO;
    _spreadMade[0] = _spreadMade[1] = NO;
}

- (BOOL)ready { return _count >= 2; }
- (id<MTLTexture>)latest { return _count ? _frames[_latest] : nil; }
- (id<MTLTexture>)previous { return _count >= 2 ? _frames[_latest ^ 1] : nil; }
- (id<MTLTexture>)output { return _output; }

- (BOOL)addFrame:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height in:(id<MTLCommandBuffer>)buffer {
    if (width != _width || height != _height) {
        [self reset];
        if (![self allocateWidth:width height:height]) return NO;
    }
    int slot = _latest ^ 1;
    id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
    if (!blit) return NO;
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(width, height, 1) toTexture:_frames[slot] destinationSlice:0
         destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    id<MTLComputeCommandEncoder> encoder = [buffer computeCommandEncoder];
    if (!encoder) {
        [self reset];
        return NO;
    }
    [encoder setTexture:_frames[slot] atIndex:0];
    [encoder setTexture:_luma[slot][0] atIndex:1];
    dispatch2D(encoder, _lumaHalf, _luma[slot][0].width, _luma[slot][0].height);
    for (int level = 1; level < 4; level++) {
        [encoder setTexture:_luma[slot][level - 1] atIndex:0];
        [encoder setTexture:_luma[slot][level] atIndex:1];
        dispatch2D(encoder, _lumaDown, _luma[slot][level].width, _luma[slot][level].height);
    }
    [encoder endEncoding];
    _latest = slot;
    _count = MIN(_count + 1, 2);
    _spreadMade[slot] = NO;
    return YES;
}

// Encodes the detail rule's detail and spread maps for the frame in slot, unless they are made already (a frame's
// serve twice: as the later frame, then as the earlier one).
- (void)spreadFor:(int)slot in:(id<MTLComputeCommandEncoder>)encoder {
    if (_spreadMade[slot]) return;
    [encoder setTexture:_frames[slot] atIndex:0];
    [encoder setTexture:_detail[slot][0] atIndex:1];
    dispatch2D(encoder, _detailHalf, _detail[slot][0].width, _detail[slot][0].height);
    for (int level = 1; level < 4; level++) {
        [encoder setTexture:_luma[slot][level - 1] atIndex:0];
        [encoder setTexture:_detail[slot][level - 1] atIndex:1];
        [encoder setTexture:_detail[slot][level] atIndex:2];
        dispatch2D(encoder, _detailDown, _detail[slot][level].width, _detail[slot][level].height);
    }
    for (int map = 0; map < 5; map++) {
        int level = map < 4 ? map : 0;
        int kind = map == 4 ? 2 : level == 0 ? 1 : 0;  // select's cross; refine's 13 pixels; the 5x5 square
        id<MTLTexture> dest = map == 4 ? _crossMap[slot] : _spreadMap[slot][level];
        [encoder setTexture:_detail[slot][level] atIndex:0];
        [encoder setTexture:dest atIndex:1];
        [encoder setBytes:&kind length:sizeof(kind) atIndex:0];
        dispatch2D(encoder, _spread, dest.width, dest.height);
    }
    _spreadMade[slot] = YES;
}

- (id<MTLBuffer>)lastTotals { return _totals[_totalsIndex]; }

// A search level's parameters: level is the _luma index (3 is a sixteenth of the size); cell, priorCell and pastCell
// (the previous frame's motion) in pixels.
static SearchParams levelParams(int level, float cell, float priorCell, float pastCell) {
    BOOL coarsest = level == 3;
    SearchParams p = {0};
    p.scale = 1.0f / (float)(2 << level);
    p.cell = cell;
    p.priorCell = priorCell;
    p.pastCell = pastCell;
    p.window = 2;
    p.smooth = coarsest ? 0.0003f : 0.002f;
    p.still = 0.002f;
    p.refine = coarsest ? 0 : 1;
    return p;
}

- (id<MTLTexture>)encode:(FrameGenStage)stages in:(id<MTLCommandBuffer>)buffer {
    return [self encode:stages at:0.5f in:buffer];
}

- (id<MTLTexture>)encode:(FrameGenStage)stages at:(float)at in:(id<MTLCommandBuffer>)buffer {
    if (!self.ready) return nil;
    int a = _latest ^ 1, b = _latest;
    BOOL sharp = _setting != FrameGenSetting199;  // a preset or build 201's setting
    // Quality has both checks, balanced only select's (the cheaper one, which tries no motion: things that stay put on
    // the screen, as a held item does), performance neither.
    float flat = _setting == FrameGenSettingQuality ? FlatCost : 0;
    float verify = _setting == FrameGenSettingQuality || _setting == FrameGenSettingBalanced ? VerifyCost : 0;
    float cell = (float)_cell;
    id<MTLComputeCommandEncoder> encoder = [buffer computeCommandEncoder];
    if (!encoder) return nil;
    id<MTLTexture> past = _past >= 0 ? _fields[_past] : _selected;  // unread without a previous frame's motion
    // The rule's maps, made in the first stage that needs them (timed with it); without the rule the stages read none,
    // and the luminance stands in for them.
    BOOL rule = flat > 0;
    if (rule && (stages & (FrameGenCoarse | FrameGenFine | FrameGenRefine | FrameGenSelect))) {
        [self spreadFor:a in:encoder];
        [self spreadFor:b in:encoder];
    }
    if (stages & FrameGenCoarse) {
        _totalsIndex = _encodes++ % 4;
        memset(_totals[_totalsIndex].contents, 0, 16);
        int n = 0;
        for (int i = 0; i < 3 && n < 2; i++)
            if (i != _past) _scratch[n++] = i;
        SearchParams p = levelParams(3, 16, 16, cell);
        p.temporal = _past >= 0;
        p.flat = flat;
        [encoder setTexture:_luma[a][3] atIndex:0];
        [encoder setTexture:_luma[b][3] atIndex:1];
        [encoder setTexture:past atIndex:3];
        [encoder setTexture:_coarse atIndex:4];
        [encoder setTexture:rule ? _spreadMap[a][3] : _luma[a][3] atIndex:5];
        [encoder setTexture:rule ? _spreadMap[b][3] : _luma[b][3] atIndex:6];
        [encoder setBytes:&p length:sizeof(p) atIndex:0];
        [encoder setComputePipelineState:rule ? _coarseDetail : _coarseSearch];
        [encoder dispatchThreadgroups:MTLSizeMake((_coarse.width + CoarseTile - 1) / CoarseTile,
                                                  (_coarse.height + CoarseTile - 1) / CoarseTile, 1)
                threadsPerThreadgroup:MTLSizeMake(CoarseTile, CoarseTile, 1)];
        // The camera's turn: the middle's shift, then the fit from it. The later stages of this frame follow it.
        _turnUsed = _turn && sharp && _turnDiff && _turnFlag && self.turnAvailable;
        if (_turnUsed) {
            int32_t reach = TurnReach, side = 2 * TurnReach + 1;
            [encoder setTexture:_luma[a][3] atIndex:0];
            [encoder setTexture:_luma[b][3] atIndex:1];
            [encoder setBuffer:_turnCosts offset:0 atIndex:0];
            [encoder setBytes:&reach length:sizeof(reach) atIndex:1];
            dispatch2D(encoder, _turnShift, side, side);
            TurnFitParams tp = {TurnReach, (float)_width, (float)_height, TurnSigma, TurnIterations, TurnMinFits,
                                TurnMinTurn, (int32_t)_turnThreads};
            for (int level = 1; level <= 3; level++) {
                [encoder setTexture:_luma[a][level] atIndex:2 * (level - 1)];
                [encoder setTexture:_luma[b][level] atIndex:2 * (level - 1) + 1];
            }
            [encoder setBuffer:_turnCosts offset:0 atIndex:0];
            [encoder setBuffer:_turnKeep offset:0 atIndex:1];
            [encoder setBuffer:_turnStates[_totalsIndex] offset:0 atIndex:2];
            [encoder setBytes:&tp length:sizeof(tp) atIndex:3];
            [encoder setComputePipelineState:_turnFit];
            [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(_turnThreads, 1, 1)];
        }
    }
    if (stages & FrameGenFine) {
        // The eighth size, then the quarter. The presets keep 16x16 cells at the eighth size (a quarter of the work);
        // build 199's used 8x8 cells at both.
        id<MTLTexture> prior = _coarse;
        float priorCell = 16;
        for (int i = 0; i < 2; i++) {
            int level = 2 - i;
            BOOL wide = sharp && i == 0;
            SearchParams p = levelParams(level, wide ? 16 : cell, priorCell, cell);
            p.temporal = _past >= 0;
            p.stats = !sharp && i == 1;
            p.flat = flat;
            id<MTLTexture> dest = wide ? _mid : _fields[_scratch[sharp ? 0 : i]];
            [encoder setTexture:_luma[a][level] atIndex:0];
            [encoder setTexture:_luma[b][level] atIndex:1];
            [encoder setTexture:prior atIndex:2];
            [encoder setTexture:past atIndex:3];
            [encoder setTexture:dest atIndex:4];
            [encoder setTexture:rule ? _spreadMap[a][level] : _luma[a][level] atIndex:5];
            [encoder setTexture:rule ? _spreadMap[b][level] : _luma[b][level] atIndex:6];
            [encoder setBytes:&p length:sizeof(p) atIndex:0];
            [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:1];
            if (_turnUsed) {
                float bias = TurnBias;
                [encoder setBuffer:_turnStates[_totalsIndex] offset:0 atIndex:2];
                [encoder setBytes:&bias length:sizeof(bias) atIndex:3];
            }
            dispatch2D(encoder, _turnUsed ? _searchTurn : _search, dest.width, dest.height);
            prior = dest;
            priorCell = p.cell;
        }
        _final = sharp ? _scratch[0] : _scratch[1];
        if (!sharp) _past = _final;
    }
    if ((stages & FrameGenRefine) && sharp) {
        SearchParams p = {0};
        p.scale = 0.5f;
        p.cell = cell;
        p.window = 2;
        p.still = 0.002f;  // the least gain in match a step must bring
        p.refine = 0.5f;   // one frame pixel of motion
        p.stats = 1;
        p.flat = flat;
        [encoder setTexture:_luma[a][0] atIndex:0];
        [encoder setTexture:_luma[b][0] atIndex:1];
        [encoder setTexture:_fields[_scratch[0]] atIndex:2];
        [encoder setTexture:_fields[_scratch[1]] atIndex:4];
        [encoder setTexture:rule ? _spreadMap[a][0] : _luma[a][0] atIndex:5];
        [encoder setTexture:rule ? _spreadMap[b][0] : _luma[b][0] atIndex:6];
        [encoder setBytes:&p length:sizeof(p) atIndex:0];
        [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:1];
        dispatch2D(encoder, _refine, _fields[_scratch[1]].width, _fields[_scratch[1]].height);
        _final = _scratch[1];
        _past = _final;
    }
    if (stages & FrameGenSelect) {
        SelectParams p = {cell, 0, 0.002f, sharp, 0.75f, !_heldValid, 0.002f, HoldFrames, flat, verify};
        [encoder setTexture:_luma[a][0] atIndex:0];
        [encoder setTexture:_luma[b][0] atIndex:1];
        [encoder setTexture:_fields[_final] atIndex:2];
        [encoder setTexture:_selected atIndex:3];
        [encoder setTexture:_held[_heldIndex] atIndex:4];
        [encoder setTexture:_held[_heldIndex ^ 1] atIndex:5];
        [encoder setTexture:rule ? _crossMap[a] : _luma[a][0] atIndex:6];
        [encoder setTexture:rule ? _crossMap[b] : _luma[b][0] atIndex:7];
        [encoder setBytes:&p length:sizeof(p) atIndex:0];
        dispatch2D(encoder, _choose, _selected.width, _selected.height);
        if (sharp) {
            _heldIndex ^= 1;
            _heldValid = YES;
        } else {
            _heldValid = NO;
        }
        if (_turnUsed) {
            // How much worse the turn matches than select's motion at each pixel, then the blocks that take it.
            TurnSelectParams ts = {HoldFrames, TurnBias, TurnVeto, TurnBlock, 1, 0, 0, 0};
            [encoder setTexture:_luma[a][0] atIndex:0];
            [encoder setTexture:_luma[b][0] atIndex:1];
            [encoder setTexture:_selected atIndex:2];
            [encoder setTexture:_held[_heldIndex] atIndex:3];  // the counts select wrote
            [encoder setTexture:_turnDiff atIndex:4];
            [encoder setBuffer:_turnStates[_totalsIndex] offset:0 atIndex:0];
            [encoder setBytes:&ts length:sizeof(ts) atIndex:1];
            dispatch2D(encoder, _chooseTurn, _turnDiff.width, _turnDiff.height);
            [encoder setTexture:_turnDiff atIndex:0];
            [encoder setTexture:_selected atIndex:1];
            [encoder setTexture:_turnFlag atIndex:2];
            dispatch2D(encoder, _takeTurn, _turnDiff.width, _turnDiff.height);
        }
    }
    if (stages & FrameGenCompose) {
        ComposeParams p = {CutCost, sharp && _heldValid, HoldFrames, at > 0.0f && at < 1.0f ? at : 0.5f};
        [encoder setTexture:_frames[a] atIndex:0];
        [encoder setTexture:_frames[b] atIndex:1];
        [encoder setTexture:_selected atIndex:2];
        [encoder setTexture:_output atIndex:3];
        [encoder setTexture:_held[_heldIndex] atIndex:4];  // the counts select wrote
        [encoder setBytes:&p length:sizeof(p) atIndex:0];
        [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:1];
        if (_turnUsed) {
            [encoder setTexture:_turnFlag atIndex:5];
            [encoder setBuffer:_turnStates[_totalsIndex] offset:0 atIndex:2];
        }
        dispatch2D(encoder, _turnUsed ? _composeTurn : _compose, _width, _height);
    }
    [encoder endEncoding];
    return _output;
}

+ (FrameGenTotals)totalsIn:(id<MTLBuffer>)buffer {
    const uint32_t *t = buffer.contents;
    FrameGenTotals totals = {0};
    if (!t || !t[2]) return totals;
    totals.cost = t[0] / 1024.0 / t[2];
    totals.motion = t[1] / 16.0 / t[2];
    totals.cut = totals.cost > CutCost;
    return totals;
}

- (void)encodeProbe:(id<MTLCommandBuffer>)buffer {
    id<MTLComputeCommandEncoder> encoder = [buffer computeCommandEncoder];
    if (!encoder) return;
    uint32_t steps = ProbeSteps;
    [encoder setComputePipelineState:_spin];
    [encoder setBuffer:_probeOut offset:0 atIndex:0];
    [encoder setBytes:&steps length:sizeof(steps) atIndex:1];
    [encoder dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [encoder endEncoding];
}

// The picture at width x height, BGRA: the saved frame, or blocks of noise when there is none.
- (id<MTLTexture>)pictureTexture:(CGImageRef)picture width:(unsigned)width height:(unsigned)height {
    NSMutableData *pixels = [NSMutableData dataWithLength:(size_t)width * height * 4];
    uint8_t *bytes = pixels.mutableBytes;
    if (picture) {
        CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
        CGContextRef context = CGBitmapContextCreate(bytes, width, height, 8, (size_t)width * 4, rgb,
                                                     kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
        CGColorSpaceRelease(rgb);
        if (!context) return nil;
        CGContextDrawImage(context, CGRectMake(0, 0, width, height), picture);
        CGContextRelease(context);
    } else {
        for (unsigned y = 0; y < height; y++)
            for (unsigned x = 0; x < width; x++) {
                uint32_t block = (x / 16) * 2654435761u ^ (y / 16) * 40503u;
                uint32_t grain = (x * 73856093u) ^ (y * 19349663u);
                uint8_t *p = bytes + ((size_t)y * width + x) * 4;
                for (int c = 0; c < 3; c++) p[c] = (uint8_t)(((block >> (c * 8)) & 0xbf) + ((grain >> (c * 5)) & 0x3f));
                p[3] = 255;
            }
    }
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                 width:width height:height mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [_device newTextureWithDescriptor:d];
    [texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0 withBytes:bytes bytesPerRow:(size_t)width * 4];
    return texture;
}

static double run(id<MTLCommandBuffer> buffer) {
    [buffer commit];
    [buffer waitUntilCompleted];
    if (buffer.status != MTLCommandBufferStatusCompleted) return -1;
    return buffer.GPUEndTime > buffer.GPUStartTime ? (buffer.GPUEndTime - buffer.GPUStartTime) * 1e3 : 0;
}

static NSString *stageList(const double ms[6]) {
    return [NSString stringWithFormat:@"luminance %.2f, coarse %.2f, fine %.2f, refine %.2f, select %.2f, compose %.2f = %.2f ms",
                                      ms[0], ms[1], ms[2], ms[3], ms[4], ms[5], ms[0] + ms[1] + ms[2] + ms[3] + ms[4] + ms[5]];
}

- (NSString *)checkWithQueue:(id<MTLCommandQueue>)queue width:(unsigned)width height:(unsigned)height
                     picture:(CGImageRef)picture budget:(double)budget passed:(BOOL *)passed {
    *passed = NO;
    const MTLTextureUsage rw = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> source = [self pictureTexture:picture width:width height:height];
    id<MTLTexture> frames[4], truth = [self texture:MTLPixelFormatBGRA8Unorm width:width height:height usage:rw];
    BOOL made = source && truth;
    for (int t = 0; t < 4; t++) made &= (frames[t] = [self texture:MTLPixelFormatBGRA8Unorm width:width height:height usage:rw]) != nil;
    id<MTLBuffer> sums = [_device newBufferWithLength:48 options:MTLResourceStorageModeShared];
    if (!made || !sums || ![self allocateWidth:width height:height])
        return @"frame generation check: no memory for its textures";
    // A bar like a hotbar near the bottom, showing another part of the picture, and a cross in the middle.
    simd_int2 barSize = {(int)(width * 0.4), (int)(height * 0.09)};
    simd_int2 barOrigin = {(int)(width - barSize.x) / 2, (int)(height - barSize.y - height * 0.03)};
    simd_int2 centre = {(int)width / 2, (int)height / 2};
    simd_int2 barSource = {(int)width / 4, (int)height / 4};
    // Pixels moved from one frame to the next, even, and not multiples of 4 (build 199's steps). The third test moves
    // the picture slowly and a patch of it (from lower down, over the top of the picture, where the sky usually is)
    // quickly another way: the band around the patch is where one frame shows what the other does not.
    const int motions[3][2] = {{26, 6}, {-70, 10}, {-6, 0}};
    const int patchMotion[2] = {24, 8};
    simd_int2 patchSize = {(int)(width * 0.13), (int)(height * 0.22)};
    simd_int2 patchOrigin = {(int)(width * 0.36), (int)(height * 0.13)};
    simd_int2 patchSource = {(int)(width * 0.46), (int)(height * 0.45)};
    const int band = 24;
    NSMutableString *report = [NSMutableString stringWithFormat:@"frame generation check at %ux%u:", width, height];
    // The presets, then build 201's setting to compare with.
    enum { Settings = 4 };
    const FrameGenSetting settings[Settings] = {FrameGenSettingQuality, FrameGenSettingBalanced,
                                                FrameGenSettingPerformance, FrameGenSetting201};
    NSString *const names[Settings] = {@"quality", @"balanced", @"performance", @"201"};
    double hotTotal[Settings] = {0};
    BOOL good[Settings] = {YES, YES, YES, YES};
    const FrameGenStage stages[5] = {FrameGenCoarse, FrameGenFine, FrameGenRefine, FrameGenSelect, FrameGenCompose};
    for (int setting = 0; setting < Settings; setting++) {
        self.setting = settings[setting];
        NSString *name = names[setting];
        double hotMs[6] = {0}, pacedMs[6] = {0};
        for (int k = 0; k < 3; k++) {
            BOOL cover = k == 2;
            // Frame t shows the picture moved by (t - 2.5) motions: the truth is halfway between frames 2 and 3.
            id<MTLCommandBuffer> make = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [make computeCommandEncoder];
            for (int t = 0; t <= 4; t++) {
                int steps = t == 4 ? 0 : 5 - 2 * t;  // offset in half motions
                TestParams p = {{steps * motions[k][0] / 2, steps * motions[k][1] / 2}, barOrigin, barSize, barSource, centre,
                                patchOrigin, cover ? patchSize : (simd_int2){0, 0}, patchSource,
                                {steps * patchMotion[0] / 2, steps * patchMotion[1] / 2}};
                [encoder setTexture:source atIndex:0];
                [encoder setTexture:t == 4 ? truth : frames[t] atIndex:1];
                [encoder setBytes:&p length:sizeof(p) atIndex:0];
                dispatch2D(encoder, _makeFrame, width, height);
            }
            [encoder endEncoding];
            if (run(make) < 0) return @"frame generation check: the GPU failed making the test frames";
            // Twelve passes back to back, so the GPU's clock rises (the fastest of the last three counts); then twelve
            // with the GPU left idle 15 ms before each, as at 60 frames a second (the mean of the last six). The third
            // test is not timed: one pass.
            for (int round = 0; round < (cover ? 1 : 2); round++) {
                double best[6] = {INFINITY, INFINITY, INFINITY, INFINITY, INFINITY, INFINITY}, sum[6] = {0};
                for (int pass = cover ? 11 : 0; pass < 12; pass++) {
                    [self reset];
                    id<MTLCommandBuffer> warm = [queue commandBuffer];
                    BOOL ok = [self addFrame:frames[0] width:width height:height in:warm] &&
                              [self addFrame:frames[1] width:width height:height in:warm] &&
                              [self encode:FrameGenAll in:warm] &&
                              [self addFrame:frames[2] width:width height:height in:warm] &&
                              [self encode:FrameGenAll in:warm];
                    if (!ok || run(warm) < 0) return @"frame generation check: the GPU failed on the first frames";
                    if (round == 1) usleep(15000);
                    double ms[6] = {0};
                    id<MTLCommandBuffer> last = [queue commandBuffer];
                    if (![self addFrame:frames[3] width:width height:height in:last] || (ms[0] = run(last)) < 0)
                        return @"frame generation check: the GPU failed on the last frame";
                    for (int s = 0; s < 5; s++) {
                        if (stages[s] == FrameGenRefine && settings[setting] == FrameGenSetting199) continue;
                        id<MTLCommandBuffer> step = [queue commandBuffer];
                        if (![self encode:stages[s] in:step] || (ms[s + 1] = run(step)) < 0)
                            return [NSString stringWithFormat:@"frame generation check: the GPU failed on stage %d", s];
                    }
                    for (int s = 0; s < 6; s++) {
                        if (pass >= 9) best[s] = MIN(best[s], ms[s]);
                        if (pass >= 6) sum[s] += ms[s] / 6;
                    }
                }
                for (int s = 0; s < 6 && !cover; s++) {
                    if (round == 0) hotMs[s] = MAX(hotMs[s], best[s]);
                    else pacedMs[s] = MAX(pacedMs[s], sum[s]);
                }
            }
            memset(sums.contents, 0, 48);
            int margin = MAX(abs(motions[k][0]), abs(motions[k][1])) + 16;
            RegionParams r = {{margin, margin}, {(int)width - margin, (int)height - margin}, barOrigin, barSize, centre,
                              patchOrigin, cover ? patchSize : (simd_int2){0, 0}, band};
            id<MTLCommandBuffer> check = [queue commandBuffer];
            encoder = [check computeCommandEncoder];
            [encoder setTexture:_output atIndex:0];
            [encoder setTexture:frames[2] atIndex:1];
            [encoder setTexture:frames[3] atIndex:2];
            [encoder setTexture:truth atIndex:3];
            [encoder setBytes:&r length:sizeof(r) atIndex:0];
            [encoder setBuffer:sums offset:0 atIndex:1];
            dispatch2D(encoder, _measure, width, height);
            [encoder endEncoding];
            if (run(check) < 0) return @"frame generation check: the GPU failed measuring";
            const uint32_t *v = sums.contents;
            double n = MAX(v[3], 1), ns = MAX(v[7], 1), nb = MAX(v[11], 1);
            double error = v[0] / 8.0 / n, again = v[1] / 8.0 / n, mixed = v[2] / 8.0 / n, still = v[4] / 8.0 / ns;
            double edges = v[8] / 8.0 / nb, edgesAgain = v[9] / 8.0 / nb, edgesMixed = v[10] / 8.0 / nb;
            FrameGenTotals totals = [FrameGenerator totalsIn:self.lastTotals];
            // On a picture moved as one, the made frame must beat both repeating and blending, and the bar and cross
            // must stay as they are; around the patch, it must beat blending.
            if (still > 3.0 || totals.cut) good[setting] = NO;
            if (cover) {
                if (!(edges < edgesMixed)) good[setting] = NO;
                [report appendFormat:@" %@ patch %d,%d over %d,%d: edges %.2f (repeat %.2f, blend %.2f), all %.2f, still bar "
                                     @"and cross %.2f;", name, patchMotion[0], patchMotion[1], motions[k][0], motions[k][1],
                                     edges, edgesAgain, edgesMixed, error, still];
            } else {
                if (!(error < again && error < mixed)) good[setting] = NO;
                [report appendFormat:@" %@ motion %d,%d: error %.2f (repeat %.2f, blend %.2f), still bar and cross %.2f, "
                                     @"found %.1f px;", name, motions[k][0], motions[k][1], error, again, mixed, still,
                                     totals.motion];
            }
        }
        hotTotal[setting] = hotMs[0] + hotMs[1] + hotMs[2] + hotMs[3] + hotMs[4] + hotMs[5];
        [report appendFormat:@" %@ GPU back to back: %@; paced at 60/s: %@;", name, stageList(hotMs), stageList(pacedMs)];
    }
    // The probe: its fastest of five back to back, then of five each after 15 ms idle.
    double probe[2] = {INFINITY, INFINITY};
    for (int round = 0; round < 2; round++)
        for (int i = 0; i < 5; i++) {
            if (round == 1) usleep(15000);
            id<MTLCommandBuffer> buffer = [queue commandBuffer];
            [self encodeProbe:buffer];
            double ms = run(buffer);
            if (ms > 0) probe[round] = MIN(probe[round], ms * 1e3);
        }
    _checkProbeUs = isfinite(probe[0]) ? probe[0] : 0;
    [report appendFormat:@" clock probe %.0f us back to back, %.0f us paced;", probe[0], probe[1]];
    [self reset];
    self.setting = FrameGenSettingQuality;
    NSMutableArray<NSString *> *wrong = [NSMutableArray array];
    for (int setting = 0; setting < 3; setting++)
        if (!good[setting]) [wrong addObject:names[setting]];
    if (!wrong.count && hotTotal[0] <= budget) {
        *passed = YES;
        [report appendFormat:@" PASSED: the presets%@", good[3] ? @"" : @" (201's failed)"];
    } else {
        [report appendFormat:@" FAILED: %@", wrong.count ? [@"made frames wrong with "
                                                              stringByAppendingString:[wrong componentsJoinedByString:@", "]]
                                                         : @"quality too slow"];
    }
    return report;
}

@end
