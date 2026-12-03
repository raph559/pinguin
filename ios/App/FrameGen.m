// FrameGen.h: frames made between a game's frames, on the GPU.
//
// The frame halfway between A (previous) and B (latest) is found point by point: for a point p of the new frame, the
// motion d (half the distance moved from A to B) is the one for which A at p - d looks most like B at p + d. The new
// frame is then the mean of the two. This symmetric search leaves no holes, unlike moving A's pixels forward.
//
// The motion is searched on the frames' luminance. At a sixteenth of the size, every motion up to 64 pixels each way is
// tried for 16x16 cells (from a tile in threadgroup memory: neighbouring cells compare the same pixels). With the wide
// search (build 220), every motion up to 128 pixels each way is first tried at a thirty-second of the size, and its
// answer and the 3x3 around it are tried at the sixteenth as well; one beyond the sixteenth's own reach must match
// clearly better to win (FarCost), or on a flat cloud a far motion that happens to match punches holes. At an eighth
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
     "    float wideCell;   // coarse: frame pixels per cell of the wider search's motion, also tried (0: none)\n"
     "    float farCost;    // coarse: cost added to one of those beyond this level's own reach\n"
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
     // The totals (FrameGenerator totalsIn:): match, motion and cells here; [7] the largest motion.
     "static void addTotals(device atomic_uint *totals, float match, float2 d) {\n"
     "    uint moved = uint(min(length(d) * 2.0f, 4096.0f) * 16.0f);\n"
     "    atomic_fetch_add_explicit(&totals[0], uint(clamp(match, 0.0f, 1.0f) * 1024.0f), memory_order_relaxed);\n"
     "    atomic_fetch_add_explicit(&totals[1], moved, memory_order_relaxed);\n"
     "    atomic_fetch_add_explicit(&totals[2], 1u, memory_order_relaxed);\n"
     "    atomic_fetch_max_explicit(&totals[7], moved, memory_order_relaxed);\n"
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
     // The wide search: the thirty-second size's motion for this cell and the 3x3 around it, a pixel of this level
     // apart, compared as consider does; one beyond this level's own reach (Radius pixels) pays s.farCost.
     "static void considerWider(thread Best &best, texture2d<float, access::read> wider, constant Search &s,\n"
     "                          texture2d<float, access::sample> a, texture2d<float, access::sample> b,\n"
     "                          texture2d<float, access::sample> sa, texture2d<float, access::sample> sb,\n"
     "                          float2 at, float here) {\n"
     "    int2 end = int2(wider.get_width() - 1, wider.get_height() - 1);\n"
     "    float2 from = wider.read(uint2(clamp(int2(at / s.wideCell), int2(0), end))).xy;\n"
     "    float step = 1.0f / s.scale, reach = float(Radius) * step;\n"
     "    float2 centre = at * s.scale;\n"
     "    for (int y = -1; y <= 1; y++)\n"
     "        for (int x = -1; x <= 1; x++) {\n"
     "            float2 d = from + float2(float(x), float(y)) * step;\n"
     "            float m = match(a, b, centre, d * s.scale, s.window);\n"
     "            float c = m + s.smooth * (fabs(d.x) + fabs(d.y));\n"
     "            if (s.flat > 0.0f) c += flatLoss(here, kept(sa, sb, centre, d * s.scale), s.flat);\n"
     "            if (d.x == 0.0f && d.y == 0.0f) c -= s.still;\n"
     "            if (max(fabs(d.x), fabs(d.y)) > reach) c += s.farCost;\n"
     "            if (c < best.cost) { best.d = d; best.cost = c; best.match = m; }\n"
     "        }\n"
     "}\n"
     "\n"
     // The cells whose motion reaches 64 pixels or more each way (128 between the frames), where build 219's search
     // stopped: totals[3] (s.stats).
     "static void countFar(device atomic_uint *totals, constant Search &s, float2 d) {\n"
     "    if (s.stats != 0 && max(fabs(d.x), fabs(d.y)) >= float(Radius) * 16.0f)\n"
     "        atomic_fetch_add_explicit(&totals[3], 1u, memory_order_relaxed);\n"
     "}\n"
     "\n"
     // wider: the thirty-second size's motion (read only when s.wideCell is above 0).
     "kernel void coarse(texture2d<float, access::sample> a [[texture(0)]],\n"
     "                   texture2d<float, access::sample> b [[texture(1)]],\n"
     "                   texture2d<float, access::read> wider [[texture(2)]],\n"
     "                   texture2d<float, access::read> past [[texture(3)]],\n"
     "                   texture2d<float, access::write> dest [[texture(4)]],\n"
     "                   constant Search &s [[buffer(0)]],\n"
     "                   device atomic_uint *totals [[buffer(1)]],\n"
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
     "    if (s.wideCell > 0.0f) considerWider(best, wider, s, a, b, a, b, (float2(gid) + 0.5f) * s.cell, 0.0f);\n"
     "    dest.write(float4(best.d, 0.0f, 0.0f), gid);\n"
     "    countFar(totals, s, best.d);\n"
     "}\n"
     "\n"
     // The same with the detail rule (quality): the detail spread over 5x5 pixels (sa, sb) held in two
     // more tiles.
     "kernel void coarseDetail(texture2d<float, access::sample> a [[texture(0)]],\n"
     "                         texture2d<float, access::sample> b [[texture(1)]],\n"
     "                         texture2d<float, access::read> wider [[texture(2)]],\n"
     "                         texture2d<float, access::read> past [[texture(3)]],\n"
     "                         texture2d<float, access::write> dest [[texture(4)]],\n"
     "                         texture2d<float, access::sample> sa [[texture(5)]],\n"
     "                         texture2d<float, access::sample> sb [[texture(6)]],\n"
     "                         constant Search &s [[buffer(0)]],\n"
     "                         device atomic_uint *totals [[buffer(1)]],\n"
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
     "    if (s.wideCell > 0.0f) considerWider(best, wider, s, a, b, sa, sb, (float2(gid) + 0.5f) * s.cell, here);\n"
     "    dest.write(float4(best.d, 0.0f, 0.0f), gid);\n"
     "    countFar(totals, s, best.d);\n"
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

// The shaders' parameter blocks, field for field.
typedef struct {
    float scale, cell, priorCell, pastCell;
    int window;
    float smooth, still, refine;
    int temporal, stats;
    float flat, wideCell, farCost;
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
typedef struct { simd_int2 offset, barOrigin, barSize, barSource, centre, patchOrigin, patchSize, patchSource, patchOffset; } TestParams;
typedef struct { simd_int2 lo, hi, barOrigin, barSize, centre, patchOrigin, patchSize; int band; } RegionParams;

// Mean match cost above which two frames are taken not to show the same scene (compose's cut).
static const float CutCost = 0.12f;
// With hold on, the mean match cost above which the frame is the later game frame too (the same as a cut): the search
// could not follow the motion. On a game frame moved as one by known amounts (a numpy copy of these shaders, on frames
// saved from the iPad), the made frame went from right to scrambled between 260 and 300 pixels of motion, where this
// mean went from 0.017 to 0.029; six frames saved while playing had 0.009 to 0.018.
static const float HoldCost = 0.026f;
// The wide search's extra cost for a motion beyond the sixteenth size's own reach: without it, far motions that
// happened to match punched holes in a flat cloud (the same copy, on a saved frame).
static const float FarCost = 0.015f;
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
    id<MTLTexture> _luma[2][5];  // a half, a quarter, an eighth, a sixteenth and a thirty-second of each frame's size
    // The detail rule (flatLoss, quality), for each frame: the detail under each pixel of each level;
    // spread over 5x5 pixels (at half the size, over refine's 13 of them); and at half the size, over select's cross.
    // Made when the detail rule first needs them for a frame (spreadFor:).
    id<MTLTexture> _detail[2][4], _spreadMap[2][4], _crossMap[2];
    BOOL _spreadMade[2];
    id<MTLTexture> _coarse;      // the coarsest level's motion, one per 16x16 pixels
    id<MTLTexture> _coarse32;    // the wide search's, one per 32x32 pixels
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
        generator->_totals[i] = [device newBufferWithLength:FrameGenTotalsBytes options:MTLResourceStorageModeShared];
        if (!generator->_totals[i]) {
            if (error) *error = @"no memory for the totals";
            return nil;
        }
        memset(generator->_totals[i].contents, 0, FrameGenTotalsBytes);
    }
    generator->_wide = YES;
    generator->_hold = YES;
    generator->_probeOut = [device newBufferWithLength:32 * sizeof(float) options:MTLResourceStorageModePrivate];
    if (!generator->_probeOut) {
        if (error) *error = @"no memory for the probe";
        return nil;
    }
    generator->_past = -1;
    return generator;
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
        for (int level = 0; level < 5; level++) {
            w = (w + 1) / 2;
            h = (h + 1) / 2;
            _luma[slot][level] = [self texture:MTLPixelFormatR16Float width:w height:h usage:rw];
            ok &= _luma[slot][level] != nil;
            if (level == 4) break;  // the detail rule has no thirty-second size
            _detail[slot][level] = [self texture:MTLPixelFormatR16Float width:w height:h usage:rw];
            _spreadMap[slot][level] = [self texture:MTLPixelFormatR16Float width:w height:h usage:rw];
            ok &= _detail[slot][level] && _spreadMap[slot][level];
        }
        _crossMap[slot] = [self texture:MTLPixelFormatR16Float width:_luma[slot][0].width
                                 height:_luma[slot][0].height usage:rw];
        ok &= _crossMap[slot] != nil;
        _spreadMade[slot] = NO;
        _held[slot] = [self texture:MTLPixelFormatR16Float width:(width + 1) / 2 height:(height + 1) / 2 usage:rw];
        ok &= _held[slot] != nil;
    }
    _coarse = [self texture:MTLPixelFormatRG16Float width:(width + 15) / 16 height:(height + 15) / 16 usage:rw];
    _coarse32 = [self texture:MTLPixelFormatRG16Float width:_luma[0][4].width height:_luma[0][4].height usage:rw];
    _mid = [self texture:MTLPixelFormatRG16Float width:(width + 15) / 16 height:(height + 15) / 16 usage:rw];
    ok &= [self allocateFieldsWidth:width height:height];
    _selected = [self texture:MTLPixelFormatRG16Float width:(width + 1) / 2 height:(height + 1) / 2 usage:rw];
    _output = [self texture:MTLPixelFormatBGRA8Unorm width:width height:height usage:rw];
    ok &= _coarse && _coarse32 && _mid && _selected && _output;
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
    for (int level = 1; level < 5; level++) {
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

// A search level's parameters: level is the _luma index (3 is a sixteenth of the size, 4 the wide search's
// thirty-second); cell, priorCell and pastCell (the previous frame's motion) in pixels.
static SearchParams levelParams(int level, float cell, float priorCell, float pastCell) {
    BOOL coarsest = level >= 3;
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
        uint32_t *t = _totals[_totalsIndex].contents;
        memset(t, 0, FrameGenTotalsBytes);
        t[4] = (uint32_t)(_coarse.width * _coarse.height);  // the cells countFar looks at
        t[5] = _hold;                                       // totalsIn: tells a held frame
        int n = 0;
        for (int i = 0; i < 3 && n < 2; i++)
            if (i != _past) _scratch[n++] = i;
        // The wide search first: every motion up to 4 pixels each way at a thirty-second of the size (128 pixels),
        // without the detail rule (it has no maps at that size).
        if (_wide) {
            SearchParams w = levelParams(4, 32, 32, cell);
            w.temporal = _past >= 0;
            [encoder setTexture:_luma[a][4] atIndex:0];
            [encoder setTexture:_luma[b][4] atIndex:1];
            [encoder setTexture:_coarse atIndex:2];  // not read (no wider search for this one)
            [encoder setTexture:past atIndex:3];
            [encoder setTexture:_coarse32 atIndex:4];
            [encoder setBytes:&w length:sizeof(w) atIndex:0];
            [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:1];
            [encoder setComputePipelineState:_coarseSearch];
            [encoder dispatchThreadgroups:MTLSizeMake((_coarse32.width + CoarseTile - 1) / CoarseTile,
                                                      (_coarse32.height + CoarseTile - 1) / CoarseTile, 1)
                    threadsPerThreadgroup:MTLSizeMake(CoarseTile, CoarseTile, 1)];
        }
        SearchParams p = levelParams(3, 16, 16, cell);
        p.temporal = _past >= 0;
        p.flat = flat;
        p.stats = 1;  // countFar
        p.wideCell = _wide ? 32 : 0;
        p.farCost = FarCost;
        [encoder setTexture:_luma[a][3] atIndex:0];
        [encoder setTexture:_luma[b][3] atIndex:1];
        [encoder setTexture:_coarse32 atIndex:2];
        [encoder setTexture:past atIndex:3];
        [encoder setTexture:_coarse atIndex:4];
        [encoder setTexture:rule ? _spreadMap[a][3] : _luma[a][3] atIndex:5];
        [encoder setTexture:rule ? _spreadMap[b][3] : _luma[b][3] atIndex:6];
        [encoder setBytes:&p length:sizeof(p) atIndex:0];
        [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:1];
        [encoder setComputePipelineState:rule ? _coarseDetail : _coarseSearch];
        [encoder dispatchThreadgroups:MTLSizeMake((_coarse.width + CoarseTile - 1) / CoarseTile,
                                                  (_coarse.height + CoarseTile - 1) / CoarseTile, 1)
                threadsPerThreadgroup:MTLSizeMake(CoarseTile, CoarseTile, 1)];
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
            dispatch2D(encoder, _search, dest.width, dest.height);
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
    }
    if (stages & FrameGenCompose) {
        // A frame whose match is too poor is the later game frame: a cut, or with hold one the search could not follow.
        ComposeParams p = {_hold ? HoldCost : CutCost, sharp && _heldValid, HoldFrames, at > 0.0f && at < 1.0f ? at : 0.5f};
        [encoder setTexture:_frames[a] atIndex:0];
        [encoder setTexture:_frames[b] atIndex:1];
        [encoder setTexture:_selected atIndex:2];
        [encoder setTexture:_output atIndex:3];
        [encoder setTexture:_held[_heldIndex] atIndex:4];  // the counts select wrote
        [encoder setBytes:&p length:sizeof(p) atIndex:0];
        [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:1];
        dispatch2D(encoder, _compose, _width, _height);
    }
    [encoder endEncoding];
    return _output;
}

// The words: [0] match x 1024, [1] motion x 16 and [2] cells, added up by the search's last level; [3] coarse cells
// whose motion reached 64 pixels each way (countFar) out of [4]; [5] hold was on; [7] the largest motion x 16.
+ (FrameGenTotals)totalsIn:(id<MTLBuffer>)buffer {
    const uint32_t *t = buffer.contents;
    FrameGenTotals totals = {0};
    if (!t || !t[2]) return totals;
    totals.cost = t[0] / 1024.0 / t[2];
    totals.motion = t[1] / 16.0 / t[2];
    totals.cut = totals.cost > CutCost;
    totals.held = !totals.cut && t[5] && totals.cost > HoldCost;
    totals.far = t[4] ? (double)t[3] / t[4] : 0;
    totals.peak = t[7] / 16.0;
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
    // quickly another way: the band around the patch is where one frame shows what the other does not. The last two
    // move it 200 pixels, beyond build 219's reach of 128: without the wide search (reported, not judged), then with
    // it. The first three run with the wide search, as frames are made by default.
    enum { Tests = 5 };
    const int motions[Tests][2] = {{26, 6}, {-70, 10}, {-6, 0}, {-200, 8}, {-200, 8}};
    const BOOL wideTest[Tests] = {YES, YES, YES, NO, YES};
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
        for (int k = 0; k < Tests; k++) {
            BOOL cover = k == 2, timed = k < 2, judged = wideTest[k];
            self.wide = wideTest[k];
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
            // with the GPU left idle 15 ms before each, as at 60 frames a second (the mean of the last six). The other
            // tests are not timed: one pass.
            for (int round = 0; round < (timed ? 2 : 1); round++) {
                double best[6] = {INFINITY, INFINITY, INFINITY, INFINITY, INFINITY, INFINITY}, sum[6] = {0};
                for (int pass = timed ? 0 : 11; pass < 12; pass++) {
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
                for (int s = 0; s < 6 && timed; s++) {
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
            // must stay as they are; around the patch, it must beat blending. A held frame is the later one: as good
            // as repeating at best, so it fails.
            if (judged && (still > 3.0 || totals.cut)) good[setting] = NO;
            NSString *how = [NSString stringWithFormat:@"%@%@", wideTest[k] ? @"" : @" without the wide search",
                                                       totals.cut ? @" (cut)" : totals.held ? @" (held)" : @""];
            if (cover) {
                if (!(edges < edgesMixed)) good[setting] = NO;
                [report appendFormat:@" %@ patch %d,%d over %d,%d%@: edges %.2f (repeat %.2f, blend %.2f), all %.2f, still "
                                     @"bar and cross %.2f;", name, patchMotion[0], patchMotion[1], motions[k][0],
                                     motions[k][1], how, edges, edgesAgain, edgesMixed, error, still];
            } else {
                if (judged && !(error < again && error < mixed)) good[setting] = NO;
                [report appendFormat:@" %@ motion %d,%d%@: error %.2f (repeat %.2f, blend %.2f), still bar and cross %.2f, "
                                     @"found %.1f px, match %.3f;", name, motions[k][0], motions[k][1], how, error, again,
                                     mixed, still, totals.motion, totals.cost];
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
    self.wide = YES;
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
