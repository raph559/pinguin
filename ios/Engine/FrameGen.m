// FrameGen.h: frames made between a game's frames, on the GPU.
//
// The frame halfway between A (previous) and B (latest) is found point by point: for a point p of the new frame, the
// motion d (half the distance moved from A to B) is the one for which A at p - d looks most like B at p + d. The new
// frame is then the mean of the two. This symmetric search leaves no holes, unlike moving A's pixels forward.
//
// Each frame is built into a five-level RGBA8Unorm pyramid storing (Y, Co, Cg, detail): colour stops wood, grass and
// sky of matching luminance from swapping, and the propagated detail channel penalises motions that wipe out textured
// surfaces without extra passes. A lighting pass then sets each level against the local mean luminance, so a light that
// flickers between the two frames (a torch) does not tear what it lights; whether nothing changed (still HUD pixels)
// and how well the frames matched (cut, hold) are still judged on the features as built. At a thirty-second and
// sixteenth of the size, every motion up to 4 level pixels each way is compared over a 5x5 OOB-masked patch from FP16
// threadgroup tiles. A GPU 5-parameter perspective camera model is fitted via IRLS on confident moving interior cells
// and paired with spatial median propagation so repetitive textures and screen-border exits/entries stay coherent
// instead of tearing. Finer levels (eighth, quarter, half) refine with sparse/3x3 FP16 YCoCgD matching, select sharp
// flow boundaries per 2x2 pixels (keeping unchanged HUD still), and compose with edge-preserving bilinear/nearest flow
// sampling and smooth border visibility ramps.
//
// The lighting pass applies only to pairs whose light changed (a torch): it costs precision everywhere else. With the
// game's depth buffers (copyFrame:...depth:), the camera's turn, step and focal length are fitted on points matched
// around the motions found, and select takes the camera's motion wherever it matches as well: everything that stands
// still then moves exactly, where the search slips on a texture's period, guesses on a flat surface or misses the
// screen's corners. tools/framegen's bench measures each against scenes whose truth is known.
#import "FrameGen.h"
#import <QuartzCore/QuartzCore.h>
#include <simd/simd.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

static NSString *const FrameGenSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "\n"
     "constexpr sampler bilinear(coord::pixel, address::clamp_to_edge, filter::linear);\n"
     "\n"
     "constant half4 FeatW = half4(0.65h, 0.50h, 0.50h, 0.25h);\n"
     "\n"
     "static inline half lumaH(half3 c) { return dot(c, half3(0.299h, 0.587h, 0.114h)); }\n"
     "\n"
     "static inline half4 featOf(half3 c, half det) {\n"
     "    half y = lumaH(c);\n"
     "    half co = 0.5h + 0.5h * (c.r - c.b);\n"
     "    half cg = 0.5h + 0.5h * (c.g - 0.5h * (c.r + c.b));\n"
     "    return saturate(half4(y, co, cg, det));\n"
     "}\n"
     "\n"
     "kernel void featHalf(texture2d<half, access::read> frame [[texture(0)]],\n"
     "                     texture2d<half, access::write> dest [[texture(1)]],\n"
     "                     uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    uint2 last = uint2(frame.get_width() - 1, frame.get_height() - 1);\n"
     "    uint2 p = gid * 2u;\n"
     "    half3 c00 = frame.read(min(p, last)).rgb;\n"
     "    half3 c10 = frame.read(min(p + uint2(1, 0), last)).rgb;\n"
     "    half3 c01 = frame.read(min(p + uint2(0, 1), last)).rgb;\n"
     "    half3 c11 = frame.read(min(p + uint2(1, 1), last)).rgb;\n"
     "    half l00 = lumaH(c00), l10 = lumaH(c10), l01 = lumaH(c01), l11 = lumaH(c11);\n"
     "    half det = 1.5h * (abs(l00 - l11) + abs(l10 - l01));\n"
     "    dest.write(featOf(0.25h * (c00 + c10 + c01 + c11), det), gid);\n"
     "}\n"
     "\n"
     "kernel void featDown(texture2d<half, access::read> source [[texture(0)]],\n"
     "                     texture2d<half, access::write> dest [[texture(1)]],\n"
     "                     uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    uint2 last = uint2(source.get_width() - 1, source.get_height() - 1);\n"
     "    uint2 p = gid * 2u;\n"
     "    half4 s00 = source.read(min(p, last));\n"
     "    half4 s10 = source.read(min(p + uint2(1, 0), last));\n"
     "    half4 s01 = source.read(min(p + uint2(0, 1), last));\n"
     "    half4 s11 = source.read(min(p + uint2(1, 1), last));\n"
     "    half4 avg = 0.25h * (s00 + s10 + s01 + s11);\n"
     "    avg.a = saturate(0.65h * avg.a + (abs(s00.r - s11.r) + abs(s10.r - s01.r)));\n"
     "    dest.write(avg, gid);\n"
     "}\n"
     "\n"
     "#if FG_LIGHT\n"
     "// Lighting taken out of the features when it changed between the two frames: each value set against the local mean\n"
     "// luminance (the level two coarser, 3x3 around it), so a surface a flickering light makes brighter or darker still\n"
     "// matches itself. The values are compressed rather than clipped (x / (|x| + mean)), so detail brighter than its\n"
     "// surroundings is kept, and dark places keep a floor, so their noise is not blown up. When the light did not change\n"
     "// (lightChange, lightShare), the features stay as built: the pass costs precision on everything else (tools/framegen's\n"
     "// bench: a turn, a walk, foliage 13 to 32% worse).\n"
     "constant float LightFloor = 0.08f;\n"
     "\n"
     "// How the light changed around each cell of the coarsest level (a thirty-second of the size), as a gain (log): the\n"
     "// cell's luminance and the 8 around it are matched against the later frame's at offsets up to 2 cells each way, with\n"
     "// the gain between the two left out, so a turn or a walk that moves the picture finds its match at no gain and a torch\n"
     "// that flickers or moves its light does not. A gain is taken only where it explains the match better than no gain\n"
     "// does (LightPrefer), so a smooth gradient moved along itself does not count as light. Cells within 2 of the edges,\n"
     "// where the picture comes in, give none.\n"
     "constant float LightPrefer = 2.0f;\n"
     "\n"
     "kernel void lightChange(texture2d<half, access::read> rawA [[texture(0)]],\n"
     "                        texture2d<half, access::read> rawB [[texture(1)]],\n"
     "                        texture2d<half, access::write> dest [[texture(2)]],\n"
     "                        uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    int2 last = int2(rawA.get_width() - 1, rawA.get_height() - 1);\n"
     "    int2 c = int2(gid);\n"
     "    if (any(c < 2) || any(c > last - 2)) {\n"
     "        dest.write(half4(0.0h), gid);\n"
     "        return;\n"
     "    }\n"
     "    float la[9];\n"
     "    for (int k = 0; k < 9; k++)\n"
     "        la[k] = log(float(rawA.read(uint2(clamp(c + int2(k % 3 - 1, k / 3 - 1), int2(0), last))).r) + 0.02f);\n"
     "    float best = 1e30f, gain = 0.0f;\n"
     "    for (int oy = -2; oy <= 2; oy++)\n"
     "        for (int ox = -2; ox <= 2; ox++) {\n"
     "            float lb[9], g = 0.0f;\n"
     "            for (int k = 0; k < 9; k++) {\n"
     "                int2 p = clamp(c + int2(ox + k % 3 - 1, oy + k / 3 - 1), int2(0), last);\n"
     "                lb[k] = log(float(rawB.read(uint2(p)).r) + 0.02f);\n"
     "                g += lb[k] - la[k];\n"
     "            }\n"
     "            g *= 1.0f / 9.0f;\n"
     "            float cost = LightPrefer * fabs(g);\n"
     "            for (int k = 0; k < 9; k++) cost += fabs(lb[k] - la[k] - g);\n"
     "            if (cost < best) { best = cost; gain = g; }\n"
     "        }\n"
     "    dest.write(half4(half(clamp(gain, -0.5f, 0.5f))), gid);\n"
     "}\n"
     "\n"
     "// The pass applies to the whole picture or not, by how the light changed over it on the whole (lightChange): a surface\n"
     "// must get the same features in both frames wherever it moved to, and a weight that varied over the screen would give\n"
     "// it two (on the bench, a weight per cell made the turn 17% worse with the pass on 7% of it). A light that flickers or\n"
     "// moves makes much of the picture brighter, or darker, together; what comes into view or is uncovered changes cells\n"
     "// either way and cancels out (on the bench, a mean gain of 0.023 to 0.054 under a flickering torch, at most 0.0085\n"
     "// elsewhere). Half applied, the features match worse than either way: the step is short. Written as (weight, mean\n"
     "// gain), and the weight into the totals (in 1024ths). One SIMD group.\n"
     "constant float ShareLow = 0.012f, ShareHigh = 0.015f;\n"
     "\n"
     "kernel void lightShare(texture2d<half, access::read> change [[texture(0)]],\n"
     "                       texture2d<half, access::write> dest [[texture(1)]],\n"
     "                       device uint *totals [[buffer(0)]],\n"
     "                       uint tid [[thread_index_in_threadgroup]]) {\n"
     "    uint w = change.get_width(), h = change.get_height();\n"
     "    float sum = 0.0f;\n"
     "    for (uint i = tid; i < w * h; i += 32u) sum += float(change.read(uint2(i % w, i / w)).r);\n"
     "    sum = simd_sum(sum);\n"
     "    float inside = float(max(int(w) - 4, 1) * max(int(h) - 4, 1)), mean = sum / inside;\n"
     "    float weight = smoothstep(ShareLow, ShareHigh, fabs(mean));\n"
     "    if (tid == 0) {\n"
     "        dest.write(half4(half(weight), half(mean), 0.0h, 0.0h), uint2(0));\n"
     "        totals[6] = uint(weight * 1024.0f);\n"
     "    }\n"
     "}\n"
     "\n"
     "kernel void featNorm(texture2d<half, access::read> src [[texture(0)]],\n"
     "                     texture2d<half, access::sample> mean [[texture(1)]],\n"
     "                     texture2d<half, access::write> dest [[texture(2)]],\n"
     "                     texture2d<half, access::sample> change [[texture(3)]],\n"
     "                     uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    float2 at = (float2(gid) + 0.5f) * float2(float(change.get_width()) / float(dest.get_width()),\n"
     "                                             float(change.get_height()) / float(dest.get_height()));\n"
     "    half weight = change.sample(bilinear, at).r;\n"
     "    half4 v = src.read(gid);\n"
     "    // Most pairs: the light did not change, the features stay as built (mix's x + (y - x) * 0), without the mean.\n"
     "    if (weight == 0.0h) {\n"
     "        dest.write(v, gid);\n"
     "        return;\n"
     "    }\n"
     "    float2 scale = float2(float(mean.get_width()) / float(src.get_width()),\n"
     "                          float(mean.get_height()) / float(src.get_height()));\n"
     "    float2 c = (float2(gid) + 0.5f) * scale;\n"
     "    float m = 0.0f;\n"
     "    for (int y = -1; y <= 1; y++)\n"
     "        for (int x = -1; x <= 1; x++)\n"
     "            m += float(mean.sample(bilinear, c + float2(float(x), float(y))).r);\n"
     "    float base = m * (1.0f / 9.0f) + LightFloor;\n"
     "    float lum = float(v.r), co = float(v.g) - 0.5f, cg = float(v.b) - 0.5f, det = float(v.a);\n"
     "    half4 lit = half4(half(lum / (lum + base)), half(0.5f + 0.5f * co / (fabs(co) + base)),\n"
     "                      half(0.5f + 0.5f * cg / (fabs(cg) + base)), half(det / (det + base)));\n"
     "    dest.write(mix(v, lit, half4(weight)), gid);\n"
     "}\n"
     "\n"
     "// The match totals (cut, hold) with the lighting taken out where the pass applies, in the luminance of the features as\n"
     "// built: the pass's difference turned back at each sample (f = x / (x + base) moves by base / (x + base)^2 =\n"
     "// f (1 - f) / x per unit of x). A flicker then counts for nothing, as in the search, and a dark place counts as much as\n"
     "// before the pass, where its compressed differences are larger. Elsewhere, the difference of the features as built.\n"
     "static inline float lightTotals(texture2d<half, access::sample> a, texture2d<half, access::sample> b,\n"
     "                                texture2d<half, access::sample> rawA, texture2d<half, access::sample> rawB,\n"
     "                                texture2d<half, access::sample> change, float2 centre, float2 ds) {\n"
     "    float w = float(change.sample(bilinear, centre * float2(float(change.get_width()) / float(a.get_width()),\n"
     "                                                           float(change.get_height()) / float(a.get_height()))).r);\n"
     "    float sum = 0.0f;\n"
     "    for (int y = -1; y <= 1; y++)\n"
     "        for (int x = -1; x <= 1; x++) {\n"
     "            float2 q = centre + float2(float(x), float(y));\n"
     "            float fa = float(a.sample(bilinear, q - ds).r), fb = float(b.sample(bilinear, q + ds).r);\n"
     "            float la = float(rawA.sample(bilinear, q - ds).r), lb = float(rawB.sample(bilinear, q + ds).r);\n"
     "            float ua = la / max(fa * (1.0f - fa), 0.05f), ub = lb / max(fb * (1.0f - fb), 0.05f);\n"
     "            sum += mix(fabs(la - lb), fabs(fa - fb) * 0.5f * (ua + ub), w);\n"
     "        }\n"
     "    return sum * (1.0f / 9.0f);\n"
     "}\n"
     "#endif\n"
     "\n"
     "// The picture's motion as a whole (half of it, frame pixels) at u, v (-1 to 1 across the frame). A turn of the camera\n"
     "// moves the centre by px[0], py[0], and further out more: by (1 + kx^2 u^2) times that across, with kx the tangent of\n"
     "// half the horizontal field of view, and by kx ky u v times it along (to first order in the angle). The rest are free:\n"
     "// linear terms (a roll, a step forward) and what curvature the turn does not explain.\n"
     "struct CameraModel {\n"
     "    float px[5];\n"
     "    float py[5];\n"
     "    float conf;\n"
     "    float valid;\n"
     "    float kx, ky;  // the tangents of half the field of view across and along, as this fit took them\n"
     "    float fov;     // kx as the turns seen so far tell it, for the next fit (0: none yet)\n"
     "    float pad;\n"
     "};\n"
     "\n"
     "static inline float2 evalCamera(constant CameraModel &cm, float2 normUV) {\n"
     "    float u = normUV.x, v = normUV.y, cross = cm.kx * cm.ky * u * v;\n"
     "    float dx = cm.px[0] * (1.0f + cm.kx * cm.kx * u * u) + cm.px[1] * u + cm.px[2] * v + cm.px[3] * u * u +\n"
     "               cm.px[4] * u * v + cm.py[0] * cross;\n"
     "    float dy = cm.py[0] * (1.0f + cm.ky * cm.ky * v * v) + cm.py[1] * u + cm.py[2] * v + cm.py[3] * u * v +\n"
     "               cm.py[4] * v * v + cm.px[0] * cross;\n"
     "    return float2(dx, dy);\n"
     "}\n"
     "\n"
     "// Where a point's pair lies, from the point halfway: a curved path (a turn's) does not go through the middle of its two\n"
     "// ends. With the model's motion D, the pair of a point at p is the one centred at p + (D . grad) D / 2 (frame pixels).\n"
     "static inline float2 cameraBend(constant CameraModel &cm, float2 p, float2 size) {\n"
     "    float2 uv = p / size * 2.0f - 1.0f;\n"
     "    float u = uv.x, v = uv.y, k = cm.kx * cm.ky;\n"
     "    float2 d = evalCamera(cm, uv);\n"
     "    float dxu = 2.0f * cm.px[0] * cm.kx * cm.kx * u + cm.px[1] + 2.0f * cm.px[3] * u + cm.px[4] * v + cm.py[0] * k * v;\n"
     "    float dxv = cm.px[2] + cm.px[4] * u + cm.py[0] * k * u;\n"
     "    float dyu = cm.py[1] + cm.py[3] * v + cm.px[0] * k * v;\n"
     "    float dyv = 2.0f * cm.py[0] * cm.ky * cm.ky * v + cm.py[2] + cm.py[3] * u + 2.0f * cm.py[4] * v + cm.px[0] * k * u;\n"
     "    float2 su = 2.0f / size;  // d/dx = 2/W d/du\n"
     "    float2 bend = 0.5f * float2(d.x * dxu * su.x + d.y * dxv * su.y, d.x * dyu * su.x + d.y * dyv * su.y);\n"
     "    return clamp(bend, float2(-48.0f), float2(48.0f));\n"
     "}\n"
     "\n"
     "#define FG_SWAP(a, b) do { half _t = min(a, b); b = max(a, b); a = _t; } while (0)\n"
     "static inline half median9(half v0, half v1, half v2, half v3, half v4, half v5, half v6, half v7, half v8) {\n"
     "    FG_SWAP(v1, v2); FG_SWAP(v4, v5); FG_SWAP(v7, v8);\n"
     "    FG_SWAP(v0, v1); FG_SWAP(v3, v4); FG_SWAP(v6, v7);\n"
     "    FG_SWAP(v1, v2); FG_SWAP(v4, v5); FG_SWAP(v7, v8);\n"
     "    FG_SWAP(v0, v3); FG_SWAP(v5, v8); FG_SWAP(v4, v7);\n"
     "    FG_SWAP(v3, v6); FG_SWAP(v1, v4); FG_SWAP(v2, v5);\n"
     "    FG_SWAP(v4, v7); FG_SWAP(v4, v2); FG_SWAP(v6, v4);\n"
     "    FG_SWAP(v4, v2);\n"
     "    return v4;\n"
     "}\n"
     "\n"
     "static inline float2 median3x3(texture2d<half, access::read> flow, int2 c, int2 last) {\n"
     "    half2 v0 = flow.read(uint2(clamp(c + int2(-1, -1), int2(0), last))).xy;\n"
     "    half2 v1 = flow.read(uint2(clamp(c + int2( 0, -1), int2(0), last))).xy;\n"
     "    half2 v2 = flow.read(uint2(clamp(c + int2( 1, -1), int2(0), last))).xy;\n"
     "    half2 v3 = flow.read(uint2(clamp(c + int2(-1,  0), int2(0), last))).xy;\n"
     "    half2 v4 = flow.read(uint2(clamp(c,                int2(0), last))).xy;\n"
     "    half2 v5 = flow.read(uint2(clamp(c + int2( 1,  0), int2(0), last))).xy;\n"
     "    half2 v6 = flow.read(uint2(clamp(c + int2(-1,  1), int2(0), last))).xy;\n"
     "    half2 v7 = flow.read(uint2(clamp(c + int2( 0,  1), int2(0), last))).xy;\n"
     "    half2 v8 = flow.read(uint2(clamp(c + int2( 1,  1), int2(0), last))).xy;\n"
     "    return float2(median9(v0.x, v1.x, v2.x, v3.x, v4.x, v5.x, v6.x, v7.x, v8.x),\n"
     "                  median9(v0.y, v1.y, v2.y, v3.y, v4.y, v5.y, v6.y, v7.y, v8.y));\n"
     "}\n"
     "\n"
     "// Motions are kept in frame pixels; a level's coordinates are frame coordinates times its scale.\n"
     "struct Search {\n"
     "    float scale;      // this level's pixels per frame pixel\n"
     "    float cell;       // frame pixels per cell written\n"
     "    float priorCell;  // frame pixels per cell of the coarser level's motion\n"
     "    float pastCell;   // frame pixels per cell of the previous frame's motion\n"
     "    int window;       // 0: 3x3 (9-tap), 1: sparse 5x5 (13-tap), 2: full 5x5 (25-tap)\n"
     "    float smooth;     // cost per frame pixel a motion strays from the guide\n"
     "    float still;      // cost taken off no motion (or refine gain threshold)\n"
     "    float refine;     // steps around the best, in this level's pixels (0: none)\n"
     "    int temporal;     // the previous frame's motion is tried\n"
     "    int stats;        // the frame's totals are added up\n"
     "    float flat;       // cost per unit of detail a motion loses (flatLoss; 0: none)\n"
     "    float wideCell;   // coarse: frame pixels per cell of the wider search's motion, also tried (0: none)\n"
     "    float farCost;    // coarse: cost added to one of those beyond this level's own reach\n"
     "    float smoothCap;  // cap on distance in smoothness penalty (frame pixels)\n"
     "};\n"
     "\n"
     "struct Best { float2 d; float cost; float match; };\n"
     "\n"
     "struct PatchRes { float match; float validFrac; float keptDet; };\n"
     "\n"
     "static inline PatchRes evalPatchOOB(texture2d<half, access::sample> a, texture2d<half, access::sample> b,\n"
     "                                    float2 centre, float2 ds, int mode) {\n"
     "    float2 size = float2(a.get_width(), a.get_height());\n"
     "    half cost = 0.0h, det = 0.0h;\n"
     "    float cnt = 0.0f, total = 0.0f;\n"
     "    int rad = mode == 0 ? 1 : 2;\n"
     "    for (int y = -rad; y <= rad; y++) {\n"
     "        for (int x = -rad; x <= rad; x++) {\n"
     "            if (mode == 1 && (((x + y) & 1) != 0)) continue;\n"
     "            total += 1.0f;\n"
     "            float2 q = centre + float2(float(x), float(y));\n"
     "            float2 qa = q - ds, qb = q + ds;\n"
     "            if (qa.x < 0.0f || qa.x > size.x || qa.y < 0.0f || qa.y > size.y ||\n"
     "                qb.x < 0.0f || qb.x > size.x || qb.y < 0.0f || qb.y > size.y) continue;\n"
     "            half4 va = a.sample(bilinear, qa);\n"
     "            half4 vb = b.sample(bilinear, qb);\n"
     "            cost += dot(abs(va - vb), FeatW);\n"
     "            det += min(va.a, vb.a);\n"
     "            cnt += 1.0f;\n"
     "        }\n"
     "    }\n"
     "    float inv = cnt > 0.0f ? (1.0f / cnt) : 0.0f;\n"
     "    return {float(cost) * inv, cnt / max(total, 1.0f), float(det) * inv};\n"
     "}\n"
     "\n"
     "static inline float match3x3Fast(texture2d<half, access::sample> a, texture2d<half, access::sample> b,\n"
     "                                 float2 centre, float2 ds, thread float &lumaOut) {\n"
     "    half cost = 0.0h, lumaDiff = 0.0h;\n"
     "    for (int y = -1; y <= 1; y++)\n"
     "        for (int x = -1; x <= 1; x++) {\n"
     "            float2 q = centre + float2(float(x), float(y));\n"
     "            half4 va = a.sample(bilinear, q - ds);\n"
     "            half4 vb = b.sample(bilinear, q + ds);\n"
     "            cost += dot(abs(va - vb), FeatW);\n"
     "            lumaDiff += abs(va.r - vb.r);\n"
     "        }\n"
     "    lumaOut = float(lumaDiff) * (1.0f / 9.0f);\n"
     "    return float(cost) * (1.0f / 9.0f);\n"
     "}\n"
     "\n"
     "static inline float globalPenalty(float2 d, float2 g, float gconf, float baseSmooth) {\n"
     "    if (gconf <= 0.25f) return baseSmooth * (fabs(d.x) + fabs(d.y));\n"
     "    float dist = fabs(d.x - g.x) + fabs(d.y - g.y);\n"
     "    float cap = (fabs(d.x) + fabs(d.y)) < 8.0f ? 16.0f : 38.0f;\n"
     "    return (0.0012f * gconf) * min(dist, cap);\n"
     "}\n"
     "\n"
     "static inline void addTotals(device atomic_uint *totals, float match, float2 d) {\n"
     "    uint moved = uint(min(length(d) * 2.0f, 4096.0f) * 16.0f);\n"
     "    atomic_fetch_add_explicit(&totals[0], uint(clamp(match, 0.0f, 1.0f) * 1024.0f), memory_order_relaxed);\n"
     "    atomic_fetch_add_explicit(&totals[1], moved, memory_order_relaxed);\n"
     "    atomic_fetch_add_explicit(&totals[2], 1u, memory_order_relaxed);\n"
     "    atomic_fetch_max_explicit(&totals[7], moved, memory_order_relaxed);\n"
     "}\n"
     "\n"
     "static inline void countFar(device atomic_uint *totals, constant Search &s, float2 d) {\n"
     "    if (s.stats != 0 && max(fabs(d.x), fabs(d.y)) >= 64.0f)\n"
     "        atomic_fetch_add_explicit(&totals[3], 1u, memory_order_relaxed);\n"
     "}\n"
     "\n"
     "constant constexpr int Tile = 8;\n"
     "constant constexpr int Radius = 4;\n"
     "constant constexpr int Window = 2;\n"
     "constant constexpr int Reach = Radius + Window;\n"
     "constant constexpr int Span = Tile + 2 * Reach;\n"
     "\n"
     "static void considerCoarse(thread Best &best, float2 d, float2 gflow, float gconf, float hereDet, float extra,\n"
     "                           constant Search &s, texture2d<half, access::sample> a, texture2d<half, access::sample> b,\n"
     "                           float2 centre, float2 size) {\n"
     "    float2 ds = d * s.scale;\n"
     "    float2 ca = centre - ds, cb = centre + ds;\n"
     "    if (ca.x < 0.0f || ca.x > size.x || ca.y < 0.0f || ca.y > size.y ||\n"
     "        cb.x < 0.0f || cb.x > size.x || cb.y < 0.0f || cb.y > size.y) return;\n"
     "    PatchRes pr = evalPatchOOB(a, b, centre, ds, 0);\n"
     "    if (pr.validFrac < 0.25f) return;\n"
     "    float floss = s.flat > 0.0f ? s.flat * max(hereDet - pr.keptDet, 0.0f) : 0.0f;\n"
     "    float c = pr.match + floss + globalPenalty(d, gflow, gconf, s.smooth) + extra;\n"
     "    if (c < best.cost) { best.d = d; best.cost = c; best.match = pr.match; }\n"
     "}\n"
     "\n"
     "kernel void coarse(texture2d<half, access::sample> a [[texture(0)]],\n"
     "                   texture2d<half, access::sample> b [[texture(1)]],\n"
     "                   texture2d<half, access::read> wider [[texture(2)]],\n"
     "                   texture2d<half, access::read> past [[texture(3)]],\n"
     "                   texture2d<half, access::write> dest [[texture(4)]],\n"
     "                   constant Search &s [[buffer(0)]],\n"
     "                   device atomic_uint *totals [[buffer(1)]],\n"
     "                   constant CameraModel &cam [[buffer(2)]],\n"
     "                   uint2 gid [[thread_position_in_grid]],\n"
     "                   uint2 tid [[thread_position_in_threadgroup]],\n"
     "                   uint2 group [[threadgroup_position_in_grid]]) {\n"
     "    threadgroup half4 ta[Span][Span];\n"
     "    threadgroup half4 tb[Span][Span];\n"
     "    int2 origin = int2(group) * Tile - Reach;\n"
     "    int2 sz = int2(a.get_width(), a.get_height());\n"
     "    int2 last = sz - 1;\n"
     "    for (int i = int(tid.y) * Tile + int(tid.x); i < Span * Span; i += Tile * Tile) {\n"
     "        int2 p = origin + int2(i % Span, i / Span);\n"
     "        uint2 q = uint2(clamp(p, int2(0), last));\n"
     "        ta[i / Span][i % Span] = a.read(q);\n"
     "        tb[i / Span][i % Span] = b.read(q);\n"
     "    }\n"
     "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    int2 c = int2(tid) + Reach;\n"
     "    int2 ig = int2(gid);\n"
     "    float2 size = float2(sz);\n"
     "    float2 centre = float2(gid) + 0.5f;\n"
     "    float2 uv = (centre / size) * 2.0f - 1.0f;\n"
     "    float gconf = cam.conf;\n"
     "    float2 gflow = gconf > 0.25f ? evalCamera(cam, uv) : float2(0.0f);\n"
     "    // Zero-motion match & local detail energy straight from SRAM tile (13-tap 5x5 checkerboard).\n"
     "    half zCost = 0.0h, zDet = 0.0h;\n"
     "    float zCnt = 0.0f;\n"
     "    for (int v = -Window; v <= Window; v++)\n"
     "        for (int u = -Window; u <= Window; u++) {\n"
     "            if (((u + v) & 1) != 0) continue;\n"
     "            int2 p = ig + int2(u, v);\n"
     "            if (p.x < 0 || p.x >= sz.x || p.y < 0 || p.y >= sz.y) continue;\n"
     "            half4 va = ta[c.y + v][c.x + u], vb = tb[c.y + v][c.x + u];\n"
     "            zCost += dot(abs(va - vb), FeatW);\n"
     "            zDet += min(va.a, vb.a);\n"
     "            zCnt += 1.0f;\n"
     "        }\n"
     "    float zInv = zCnt > 0.0f ? (1.0f / zCnt) : 0.0f;\n"
     "    float p0Match = float(zCost) * zInv;\n"
     "    float hereDet = float(zDet) * zInv;\n"
     "    bool deepInterior = (ig.x >= Reach && ig.x < sz.x - Reach && ig.y >= Reach && ig.y < sz.y - Reach);\n"
     "    Best best = {float2(0.0f), 1e30f, 1.0f};\n"
     "    float invScale = 1.0f / s.scale;\n"
     "    for (int y = -Radius; y <= Radius; y++) {\n"
     "        for (int x = -Radius; x <= Radius; x++) {\n"
     "            int2 qaC = ig - int2(x, y), qbC = ig + int2(x, y);\n"
     "            if (qaC.x < 0 || qaC.x >= sz.x || qaC.y < 0 || qaC.y >= sz.y ||\n"
     "                qbC.x < 0 || qbC.x >= sz.x || qbC.y < 0 || qbC.y >= sz.y) continue;\n"
     "            half cost = 0.0h, det = 0.0h;\n"
     "            float cnt = 13.0f;\n"
     "            if (deepInterior) {\n"
     "                for (int v = -Window; v <= Window; v++)\n"
     "                    for (int u = -Window; u <= Window; u++) {\n"
     "                        if (((u + v) & 1) != 0) continue;\n"
     "                        half4 va = ta[c.y + v - y][c.x + u - x];\n"
     "                        half4 vb = tb[c.y + v + y][c.x + u + x];\n"
     "                        cost += dot(abs(va - vb), FeatW);\n"
     "                        det += min(va.a, vb.a);\n"
     "                    }\n"
     "            } else {\n"
     "                cnt = 0.0f;\n"
     "                for (int v = -Window; v <= Window; v++)\n"
     "                    for (int u = -Window; u <= Window; u++) {\n"
     "                        if (((u + v) & 1) != 0) continue;\n"
     "                        int2 pa = ig + int2(u - x, v - y), pb = ig + int2(u + x, v + y);\n"
     "                        if (pa.x < 0 || pa.x >= sz.x || pa.y < 0 || pa.y >= sz.y ||\n"
     "                            pb.x < 0 || pb.x >= sz.x || pb.y < 0 || pb.y >= sz.y) continue;\n"
     "                        half4 va = ta[c.y + v - y][c.x + u - x];\n"
     "                        half4 vb = tb[c.y + v + y][c.x + u + x];\n"
     "                        cost += dot(abs(va - vb), FeatW);\n"
     "                        det += min(va.a, vb.a);\n"
     "                        cnt += 1.0f;\n"
     "                    }\n"
     "                if (cnt < 3.5f) continue;\n"
     "            }\n"
     "            float m = float(cost) / cnt;\n"
     "            float kdet = float(det) / cnt;\n"
     "            float2 d = float2(float(x), float(y)) * invScale;\n"
     "            float floss = s.flat > 0.0f ? s.flat * max(hereDet - kdet, 0.0f) : 0.0f;\n"
     "            float total = m + floss + globalPenalty(d, gflow, gconf, s.smooth);\n"
     "            if (x == 0 && y == 0 && gconf <= 0.25f) total -= s.still;\n"
     "            if (total < best.cost) { best.d = d; best.cost = total; best.match = m; }\n"
     "        }\n"
     "    }\n"
     "    float2 at = centre * s.cell;\n"
     "    if (s.temporal != 0) {\n"
     "        int2 end = int2(past.get_width() - 1, past.get_height() - 1);\n"
     "        float2 dp = float2(past.read(uint2(clamp(int2(at / s.pastCell), int2(0), end))).xy);\n"
     "        considerCoarse(best, dp, gflow, gconf, hereDet, 0.0f, s, a, b, centre, size);\n"
     "    }\n"
     "    if (s.wideCell > 0.0f) {\n"
     "        int2 end = int2(wider.get_width() - 1, wider.get_height() - 1);\n"
     "        float2 from = float2(wider.read(uint2(clamp(int2(at / s.wideCell), int2(0), end))).xy);\n"
     "        float reach = float(Radius) * invScale;\n"
     "        // If wider stays well inside the SRAM [-Radius, +Radius] box, the loop above already tested it.\n"
     "        if (max(fabs(from.x), fabs(from.y)) > reach - invScale) {\n"
     "            float fcost = gconf > 0.25f ? s.farCost * 0.25f : s.farCost;\n"
     "            for (int wy = -1; wy <= 1; wy++)\n"
     "                for (int wx = -1; wx <= 1; wx++) {\n"
     "                    float2 dw = from + float2(float(wx), float(wy)) * invScale;\n"
     "                    float extra = max(fabs(dw.x), fabs(dw.y)) > reach ? fcost : 0.0f;\n"
     "                    considerCoarse(best, dw, gflow, gconf, hereDet, extra, s, a, b, centre, size);\n"
     "                }\n"
     "        }\n"
     "    }\n"
     "    if (gconf > 0.25f) {\n"
     "        const float2 gOffs[7] = {float2(0, 0), float2(-1, 0), float2(1, 0), float2(0, -1), float2(0, 1),\n"
     "                                 float2(-2, 0), float2(2, 0)};\n"
     "        for (int gi = 0; gi < 7; gi++)\n"
     "            considerCoarse(best, gflow + gOffs[gi] * invScale, gflow, gconf, hereDet, 0.0f, s, a, b, centre, size);\n"
     "        float2 gds = gflow * s.scale;\n"
     "        bool inA = all(centre - gds >= 0.5f) && all(centre - gds <= size - 0.5f);\n"
     "        bool inB = all(centre + gds >= 0.5f) && all(centre + gds <= size - 0.5f);\n"
     "        bool borderOOB = (inA != inB) && (p0Match > 0.010f) && (gconf > 0.35f);\n"
     "        bool staticFG = ((fabs(best.d.x) + fabs(best.d.y)) < 10.0f) && (best.match < 0.015f);\n"
     "        if (borderOOB && !staticFG) { best.d = gflow; best.match = 0.015f; }\n"
     "    }\n"
     "    dest.write(half4(half2(best.d), half(best.match), 0.0h), gid);\n"
     "    countFar(totals, s, best.d);\n"
     "}\n"
     "\n"
     "static inline void solve5x5(thread float A[5][5], thread float b[5], thread float x[5]) {\n"
     "    for (int col = 0; col < 5; col++) {\n"
     "        int piv = col;\n"
     "        float bestV = fabs(A[col][col]);\n"
     "        for (int r = col + 1; r < 5; r++) {\n"
     "            float v = fabs(A[r][col]);\n"
     "            if (v > bestV) { bestV = v; piv = r; }\n"
     "        }\n"
     "        if (piv != col) {\n"
     "            for (int k = col; k < 5; k++) { float t = A[col][k]; A[col][k] = A[piv][k]; A[piv][k] = t; }\n"
     "            float tb = b[col]; b[col] = b[piv]; b[piv] = tb;\n"
     "        }\n"
     "        float diag = A[col][col];\n"
     "        if (fabs(diag) < 1e-9f) { x[col] = 0.0f; continue; }\n"
     "        float invD = 1.0f / diag;\n"
     "        for (int r = col + 1; r < 5; r++) {\n"
     "            float f = A[r][col] * invD;\n"
     "            for (int k = col + 1; k < 5; k++) A[r][k] -= f * A[col][k];\n"
     "            b[r] -= f * b[col];\n"
     "        }\n"
     "    }\n"
     "    for (int r = 4; r >= 0; r--) {\n"
     "        float s = b[r];\n"
     "        for (int k = r + 1; k < 5; k++) s -= A[r][k] * x[k];\n"
     "        x[r] = fabs(A[r][r]) > 1e-9f ? s / A[r][r] : 0.0f;\n"
     "    }\n"
     "}\n"
     "\n"
     "constant float TurnTanY = 0.577f;  // tan(30 degrees)\n"
     "\n"
     "// Single 32-thread SIMD-group: caches an 8x8=64 interior sample grid into 640 B SRAM once, then runs\n"
     "// lock-free SIMD consensus seeding + 3 joint 2D IRLS iterations using simd_sum/simd_broadcast (zero TG barriers).\n"
     "kernel void fitCamera(texture2d<half, access::read> flow [[texture(0)]],\n"
     "                      texture2d<half, access::read> feat [[texture(1)]],\n"
     "                      device CameraModel &outModel [[buffer(0)]],\n"
     "                      constant int &readings [[buffer(1)]],\n"
     "                      uint tid [[thread_index_in_threadgroup]]) {\n"
     "    threadgroup half2 sD[64];\n"
     "    threadgroup half2 sUV[64];\n"
     "    threadgroup half sBW[64];\n"
     "\n"
     "    int W = int(flow.get_width()), H = int(flow.get_height());\n"
     "    int2 last = int2(W - 1, H - 1);\n"
     "    float locMov = 0.0f;\n"
     "    for (int k = 0; k < 2; k++) {\n"
     "        int idx = int(tid) + k * 32;\n"
     "        int gx = idx & 7, gy = idx >> 3;\n"
     "        float fx = (0.08f + (float(gx) + 0.5f) * (0.84f / 8.0f)) * float(W);\n"
     "        float fy = (0.07f + (float(gy) + 0.5f) * (0.86f / 8.0f)) * float(H);\n"
     "        int2 p = clamp(int2(fx, fy), int2(0), last);\n"
     "        float2 d = median3x3(flow, p, last);\n"
     "        float m = max(float(flow.read(uint2(p)).z), 0.0f);\n"
     "        float tex = clamp(float(feat.read(uint2(p)).a) * 3.0f, 0.15f, 1.0f);\n"
     "        sD[idx] = half2(d);\n"
     "        sUV[idx] = half2((float(p.x) + 0.5f) / float(W) * 2.0f - 1.0f,\n"
     "                         (float(p.y) + 0.5f) / float(H) * 2.0f - 1.0f);\n"
     "        sBW[idx] = half(tex / (0.04f + m));\n"
     "        if (length(d) > 2.0f) locMov += 1.0f;\n"
     "    }\n"
     "    float totalMov = simd_sum(locMov);\n"
     "    bool useMoving = (totalMov * (1.0f / 64.0f)) > 0.30f;\n"
     "    float activeCount = useMoving ? totalMov : 64.0f;\n"
     "    if (activeCount < 8.0f || W < 6 || H < 4) {\n"
     "        if (tid == 0) {\n"
     "            for (int k = 0; k < 5; k++) { outModel.px[k] = 0.0f; outModel.py[k] = 0.0f; }\n"
     "            outModel.conf = 0.0f; outModel.valid = 0.0f;\n"
     "        }\n"
     "        return;\n"
     "    }\n"
     "    if (useMoving) {\n"
     "        for (int k = 0; k < 2; k++) {\n"
     "            int idx = int(tid) + k * 32;\n"
     "            if (length(float2(sD[idx])) <= 2.0f) sBW[idx] = 0.0h;\n"
     "        }\n"
     "    }\n"
     "    simdgroup_barrier(mem_flags::mem_threadgroup);\n"
     "\n"
     "    // Pass 1: score 32 seeds purely in SRAM (1 per SIMD lane).\n"
     "    int seedIdx = int(tid) * 2;\n"
     "    float2 sv = float2(sD[seedIdx]);\n"
     "    float myScore = -1.0f;\n"
     "    if (float(sBW[seedIdx]) > 0.0f) {\n"
     "        myScore = 0.0f;\n"
     "        for (int i = 0; i < 64; i++) {\n"
     "            float bw = float(sBW[i]);\n"
     "            if (bw <= 0.0f) continue;\n"
     "            float2 df = float2(sD[i]) - sv;\n"
     "            myScore += bw / (1.0f + dot(df, df) * (1.0f / 484.0f));\n"
     "        }\n"
     "    }\n"
     "    float bestScore = simd_max(myScore);\n"
     "    uint winLane = simd_min((myScore == bestScore && bestScore > 0.0f) ? tid : 32u);\n"
     "    float2 bestS = winLane < 32u ? float2(sD[winLane * 2u]) : float2(0.0f);\n"
     "    // The field of view: as the turns so far told it, else 60 degrees along (Unity's default; 90 across at 16:9 is\n"
     "    // Unreal's), across from the aspect.\n"
     "    float told = outModel.fov;\n"
     "    const float kTurn = told > 0.3f && told < 2.0f ? told : TurnTanY * float(W) / float(H);\n"
     "    // Two readings of the picture's motion (readings 2; 1: the turn only): a turn (its curvature from its shift by the\n"
     "    // field of view), and a free quadratic, as before the turn (a scroll, a step: what moves as a whole without a turn's\n"
     "    // curvature). The free one is taken where it fits clearly better: a scroll's sides fit it all the way out, while a\n"
     "    // fast turn's sides, found wrong at the coarse levels, fit neither and leave the turn.\n"
     "    float px[5], py[5], bx[5], by[5], bestMiss = 1e30f, bestK = 0.0f, bestInl = 0.0f;\n"
     "    for (int hyp = 0; hyp < readings; hyp++) {\n"
     "        const float kx = hyp == 0 ? kTurn : 0.0f, ky = kx * float(H) / float(W), kxy = kx * ky;\n"
     "        for (int k = 0; k < 5; k++) px[k] = 0.0f, py[k] = 0.0f;\n"
     "        px[0] = bestS.x;\n"
     "        py[0] = bestS.y;\n"
     "        // Pass 2: 3 joint 2D IRLS iterations in registers with SIMD reductions (2 samples per lane).\n"
     "        const float deltas[3] = {26.0f, 14.0f, 9.0f};\n"
     "        const float ridge[5] = {1e-4f, 0.3f, 0.3f, 1.0f, 1.0f};\n"
     "        for (int it = 0; it < 3; it++) {\n"
     "            float invD2 = 1.0f / (deltas[it] * deltas[it]);\n"
     "            float locW = 0.0f;\n"
     "            float ax[20], ay[20];\n"
     "            for (int k = 0; k < 20; k++) { ax[k] = 0.0f; ay[k] = 0.0f; }\n"
     "            for (int k = 0; k < 2; k++) {\n"
     "                int i = int(tid) + k * 32;\n"
     "                float bw = float(sBW[i]);\n"
     "                if (bw <= 0.0f) continue;\n"
     "                float2 d = float2(sD[i]), uv = float2(sUV[i]);\n"
     "                float u = uv.x, v = uv.y, cross = kxy * u * v;\n"
     "                float fx[5] = {1.0f + kx * kx * u * u, u, v, u * u, u * v};\n"
     "                float fy[5] = {1.0f + ky * ky * v * v, u, v, u * v, v * v};\n"
     "                float predX = fx[0]*px[0] + fx[1]*px[1] + fx[2]*px[2] + fx[3]*px[3] + fx[4]*px[4] + py[0] * cross;\n"
     "                float predY = fy[0]*py[0] + fy[1]*py[1] + fy[2]*py[2] + fy[3]*py[3] + fy[4]*py[4] + px[0] * cross;\n"
     "                float r2 = (d.x - predX) * (d.x - predX) + (d.y - predY) * (d.y - predY);\n"
     "                float t = 1.0f + r2 * invD2;\n"
     "                float w = bw / (t * t);\n"
     "                locW += w;\n"
     "                int idx = 0;\n"
     "                for (int r = 0; r < 5; r++)\n"
     "                    for (int c = r; c < 5; c++) {\n"
     "                        ax[idx] += w * fx[r] * fx[c];\n"
     "                        ay[idx] += w * fy[r] * fy[c];\n"
     "                        idx++;\n"
     "                    }\n"
     "                for (int r = 0; r < 5; r++) {\n"
     "                    ax[15 + r] += w * fx[r] * (d.x - py[0] * cross);\n"
     "                    ay[15 + r] += w * fy[r] * (d.y - px[0] * cross);\n"
     "                }\n"
     "            }\n"
     "            float scaleW = activeCount / max(simd_sum(locW), 1e-6f);\n"
     "            float sx[20], sy[20];\n"
     "            for (int k = 0; k < 20; k++) {\n"
     "                sx[k] = simd_sum(ax[k]);\n"
     "                sy[k] = simd_sum(ay[k]);\n"
     "            }\n"
     "            if (tid == 0) {\n"
     "                float Mx[5][5], My[5][5], rx[5], ry[5];\n"
     "                int idx = 0;\n"
     "                for (int r = 0; r < 5; r++)\n"
     "                    for (int c = r; c < 5; c++) {\n"
     "                        float reg = r == c ? ridge[r] : 0.0f;\n"
     "                        float vx = sx[idx] * scaleW + reg;\n"
     "                        float vy = sy[idx] * scaleW + reg;\n"
     "                        Mx[r][c] = vx; Mx[c][r] = vx;\n"
     "                        My[r][c] = vy; My[c][r] = vy;\n"
     "                        idx++;\n"
     "                    }\n"
     "                for (int r = 0; r < 5; r++) { rx[r] = sx[15 + r] * scaleW; ry[r] = sy[15 + r] * scaleW; }\n"
     "                solve5x5(Mx, rx, px);\n"
     "                solve5x5(My, ry, py);\n"
     "            }\n"
     "            for (int r = 0; r < 5; r++) {\n"
     "                px[r] = simd_broadcast(px[r], ushort(0));\n"
     "                py[r] = simd_broadcast(py[r], ushort(0));\n"
     "            }\n"
     "        }\n"
     "\n"
     "        if (hyp == 1) {  // the free quadratic's curvature only the way its shift goes, as before\n"
     "            if (px[0] * px[3] < 0.0f) px[3] = 0.0f;\n"
     "            if (py[0] * py[4] < 0.0f) py[4] = 0.0f;\n"
     "        }\n"
     "        float cxLim = fabs(px[0]) * 1.2f + 8.0f;\n"
     "        float cyLim = fabs(py[0]) * 1.2f + 8.0f;\n"
     "        px[3] = clamp(px[3], -cxLim, cxLim);\n"
     "        py[4] = clamp(py[4], -cyLim, cyLim);\n"
     "        // How well it fits: the samples within 18 pixels, and the squared misses, each counted to 18 pixels at most.\n"
     "        float locInl = 0.0f, locMiss = 0.0f;\n"
     "        for (int k = 0; k < 2; k++) {\n"
     "            int i = int(tid) + k * 32;\n"
     "            if (float(sBW[i]) <= 0.0f) continue;\n"
     "            float2 d = float2(sD[i]), uv = float2(sUV[i]);\n"
     "            float u = uv.x, v = uv.y, cross = kxy * u * v;\n"
     "            float predX = px[0] * (1.0f + kx * kx * u * u) + px[1]*u + px[2]*v + px[3]*u*u + px[4]*u*v + py[0] * cross;\n"
     "            float predY = py[0] * (1.0f + ky * ky * v * v) + py[1]*u + py[2]*v + py[3]*u*v + py[4]*v*v + px[0] * cross;\n"
     "            float r2 = length_squared(d - float2(predX, predY));\n"
     "            if (r2 < 324.0f) locInl += 1.0f;\n"
     "            locMiss += min(r2, 324.0f);\n"
     "        }\n"
     "        float totInl = simd_sum(locInl), totMiss = simd_sum(locMiss);\n"
     "        if (hyp == 0 || totMiss < 0.8f * bestMiss) {\n"
     "            bestMiss = totMiss, bestK = kx, bestInl = totInl;\n"
     "            for (int k = 0; k < 5; k++) bx[k] = px[k], by[k] = py[k];\n"
     "        }\n"
     "    }\n"
     "    if (tid == 0) {\n"
     "        float inlFrac = bestInl * (1.0f / 64.0f);\n"
     "        for (int k = 0; k < 5; k++) { outModel.px[k] = bx[k]; outModel.py[k] = by[k]; }\n"
     "        outModel.conf = clamp((inlFrac - 0.25f) / 0.35f, 0.0f, 1.0f);\n"
     "        outModel.valid = 1.0f;\n"
     "        outModel.kx = bestK;\n"
     "        outModel.ky = bestK * float(H) / float(W);\n"
     "        // A clear turn tells the field of view: what curvature across the turn did not explain is px[0] (k^2 - kx^2).\n"
     "        float k2 = kTurn * kTurn;\n"
     "        if (bestK > 0.0f && outModel.conf > 0.6f && fabs(bx[0]) > 24.0f) k2 = clamp(k2 + 0.5f * bx[3] / bx[0], 0.22f, 3.0f);\n"
     "        outModel.fov = sqrt(k2);\n"
     "    }\n"
     "}\n"
     "\n"
     "// Spatial median + neighbour propagation + OOB border extrapolation on coarse flow grids.\n"
     "kernel void propagate(texture2d<half, access::sample> a [[texture(0)]],\n"
     "                      texture2d<half, access::sample> b [[texture(1)]],\n"
     "                      texture2d<half, access::read> flowIn [[texture(2)]],\n"
     "                      texture2d<half, access::write> flowOut [[texture(3)]],\n"
     "                      constant Search &s [[buffer(0)]],\n"
     "                      constant CameraModel &cam [[buffer(1)]],\n"
     "                      uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= flowOut.get_width() || gid.y >= flowOut.get_height()) return;\n"
     "    int2 last = int2(flowIn.get_width() - 1, flowIn.get_height() - 1);\n"
     "    int2 ig = int2(gid);\n"
     "    float2 size = float2(a.get_width(), a.get_height());\n"
     "    float2 centre = (float2(gid) + 0.5f) * s.cell * s.scale;\n"
     "    float2 uv = (centre / size) * 2.0f - 1.0f;\n"
     "    float gconf = cam.conf;\n"
     "    float2 gflow = gconf > 0.25f ? evalCamera(cam, uv) : float2(0.0f);\n"
     "    half4 curRaw = flowIn.read(gid);\n"
     "    float2 cur = float2(curRaw.xy);\n"
     "    float curM = float(curRaw.z);\n"
     "    PatchRes p0 = evalPatchOOB(a, b, centre, float2(0.0f), s.window);\n"
     "    float hereDet = p0.keptDet;\n"
     "    if (gconf > 0.35f) {\n"
     "        float2 gds = gflow * s.scale;\n"
     "        bool inA = all(centre - gds >= 0.5f) && all(centre - gds <= size - 0.5f);\n"
     "        bool inB = all(centre + gds >= 0.5f) && all(centre + gds <= size - 0.5f);\n"
     "        bool borderOOB = (inA != inB) && (p0.match > 0.010f);\n"
     "        bool staticFG = ((fabs(cur.x) + fabs(cur.y)) < 10.0f) && (curM < 0.015f);\n"
     "        if (borderOOB && !staticFG) {\n"
     "            flowOut.write(half4(half2(gflow), 0.015h, 0.0h), gid);\n"
     "            return;\n"
     "        }\n"
     "    }\n"
     "    float2 med = median3x3(flowIn, ig, last);\n"
     "    float2 cands[8];\n"
     "    cands[0] = cur;\n"
     "    cands[1] = med;\n"
     "    cands[2] = float2(flowIn.read(uint2(clamp(ig + int2(-1, 0), int2(0), last))).xy);\n"
     "    cands[3] = float2(flowIn.read(uint2(clamp(ig + int2( 1, 0), int2(0), last))).xy);\n"
     "    cands[4] = float2(flowIn.read(uint2(clamp(ig + int2( 0,-1), int2(0), last))).xy);\n"
     "    cands[5] = float2(flowIn.read(uint2(clamp(ig + int2( 0, 1), int2(0), last))).xy);\n"
     "    cands[6] = gconf > 0.25f ? gflow : float2(0.0f);\n"
     "    cands[7] = float2(0.0f);\n"
     "    Best best = {cur, 1e30f, curM};\n"
     "    for (int i = 0; i < 8; i++) {\n"
     "        float2 d = cands[i];\n"
     "        bool dup = false;\n"
     "        for (int j = 0; j < i; j++) if (all(fabs(cands[j] - d) < 0.1f)) { dup = true; break; }\n"
     "        if (dup) continue;\n"
     "        float2 ds = d * s.scale;\n"
     "        float2 ca = centre - ds, cb = centre + ds;\n"
     "        if (ca.x < 0.0f || ca.x > size.x || ca.y < 0.0f || ca.y > size.y ||\n"
     "            cb.x < 0.0f || cb.x > size.x || cb.y < 0.0f || cb.y > size.y) continue;\n"
     "        PatchRes pr = evalPatchOOB(a, b, centre, ds, s.window);\n"
     "        if (pr.validFrac < 0.25f) continue;\n"
     "        float floss = s.flat > 0.0f ? s.flat * max(hereDet - pr.keptDet, 0.0f) : 0.0f;\n"
     "        float dist = min(fabs(d.x - med.x) + fabs(d.y - med.y), s.smoothCap);\n"
     "        float c = pr.match + floss + s.smooth * dist;\n"
     "        if (c < best.cost) { best.d = d; best.cost = c; best.match = pr.match; }\n"
     "    }\n"
     "    flowOut.write(half4(half2(best.d), half(best.match), 0.0h), gid);\n"
     "}\n"
     "\n"
     "struct Tried { half2 v[10]; int n; };\n"
     "\n"
     "static inline bool untried(thread Tried &t, float2 d) {\n"
     "    half2 hd = half2(d);\n"
     "    for (int i = 0; i < t.n; i++)\n"
     "        if (all(abs(t.v[i] - hd) < 0.05h)) return false;\n"
     "    if (t.n < 10) t.v[t.n++] = hd;\n"
     "    return true;\n"
     "}\n"
     "\n"
     "static void considerFine(thread Best &best, float2 d, float2 guide, float hereDet, constant Search &s,\n"
     "                         texture2d<half, access::sample> a, texture2d<half, access::sample> b,\n"
     "                         float2 centre, float2 size) {\n"
     "    float2 ds = d * s.scale;\n"
     "    float2 ca = centre - ds, cb = centre + ds;\n"
     "    if (ca.x < 0.0f || ca.x > size.x || ca.y < 0.0f || ca.y > size.y ||\n"
     "        cb.x < 0.0f || cb.x > size.x || cb.y < 0.0f || cb.y > size.y) return;\n"
     "    PatchRes pr = evalPatchOOB(a, b, centre, ds, s.window);\n"
     "    if (pr.validFrac < 0.25f) return;\n"
     "    float floss = s.flat > 0.0f ? s.flat * max(hereDet - pr.keptDet, 0.0f) : 0.0f;\n"
     "    float dist = min(fabs(d.x - guide.x) + fabs(d.y - guide.y), s.smoothCap);\n"
     "    float c = pr.match + floss + s.smooth * dist;\n"
     "    if (c < best.cost) { best.d = d; best.cost = c; best.match = pr.match; }\n"
     "}\n"
     "\n"
     "kernel void search(texture2d<half, access::sample> a [[texture(0)]],\n"
     "                   texture2d<half, access::sample> b [[texture(1)]],\n"
     "                   texture2d<half, access::read> prior [[texture(2)]],\n"
     "                   texture2d<half, access::read> past [[texture(3)]],\n"
     "                   texture2d<half, access::write> dest [[texture(4)]],\n"
     "#if FG_LIGHT\n"
     "                   texture2d<half, access::sample> rawA [[texture(5)]],\n"
     "                   texture2d<half, access::sample> rawB [[texture(6)]],\n"
     "                   texture2d<half, access::sample> change [[texture(7)]],\n"
     "#endif\n"
     "                   constant Search &s [[buffer(0)]],\n"
     "                   device atomic_uint *totals [[buffer(1)]],\n"
     "                   constant CameraModel &cam [[buffer(2)]],\n"
     "                   uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    float2 size = float2(a.get_width(), a.get_height());\n"
     "    float2 at = (float2(gid) + 0.5f) * s.cell;\n"
     "    float2 centre = at * s.scale;\n"
     "    int2 last = int2(prior.get_width() - 1, prior.get_height() - 1);\n"
     "    int2 pc = clamp(int2(at / s.priorCell), int2(0), last);\n"
     "    float2 guide = median3x3(prior, pc, last);\n"
     "    PatchRes p0 = evalPatchOOB(a, b, centre, float2(0.0f), s.window);\n"
     "    float hereDet = p0.keptDet;\n"
     "    float2 gds = guide * s.scale;\n"
     "    bool gInA = all(centre - gds >= 0.5f) && all(centre - gds <= size - 0.5f);\n"
     "    bool gInB = all(centre + gds >= 0.5f) && all(centre + gds <= size - 0.5f);\n"
     "    if ((gInA != gInB) && (p0.match > 0.010f)) {\n"
     "        dest.write(half4(half2(guide), 0.0h, 0.0h), gid);\n"
     "        return;\n"
     "    }\n"
     "    Best best = {guide, 1e30f, 1.0f};\n"
     "    Tried tried;\n"
     "    tried.n = 0;\n"
     "    if (untried(tried, guide)) considerFine(best, guide, guide, hereDet, s, a, b, centre, size);\n"
     "    const int2 around[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};\n"
     "    for (int i = 0; i < 5; i++) {\n"
     "        float2 d = float2(prior.read(uint2(clamp(pc + around[i], int2(0), last))).xy);\n"
     "        if (untried(tried, d)) considerFine(best, d, guide, hereDet, s, a, b, centre, size);\n"
     "    }\n"
     "    if (cam.conf > 0.25f) {\n"
     "        float2 gflow = evalCamera(cam, (centre / size) * 2.0f - 1.0f);\n"
     "        if (untried(tried, gflow)) considerFine(best, gflow, guide, hereDet, s, a, b, centre, size);\n"
     "    }\n"
     "    if (s.temporal != 0) {\n"
     "        int2 end = int2(past.get_width() - 1, past.get_height() - 1);\n"
     "        float2 d = float2(past.read(uint2(clamp(int2(at / s.pastCell), int2(0), end))).xy);\n"
     "        if (untried(tried, d)) considerFine(best, d, guide, hereDet, s, a, b, centre, size);\n"
     "    }\n"
     "    if (untried(tried, float2(0.0f))) considerFine(best, float2(0.0f), guide, hereDet, s, a, b, centre, size);\n"
     "    if (s.refine > 0.0f) {\n"
     "        float2 from = best.d;\n"
     "        float stride = s.refine / s.scale;\n"
     "        for (int y = -1; y <= 1; y++)\n"
     "            for (int x = -1; x <= 1; x++) {\n"
     "                if (x == 0 && y == 0) continue;\n"
     "                float2 d = from + float2(float(x), float(y)) * stride;\n"
     "                considerFine(best, d, guide, hereDet, s, a, b, centre, size);\n"
     "            }\n"
     "    }\n"
     "    dest.write(half4(half2(best.d), 0.0h, 0.0h), gid);\n"
     "    if (s.stats != 0) {\n"
     "        float lumaM = 0.0f;\n"
     "#if FG_LIGHT\n"
     "        lumaM = lightTotals(a, b, rawA, rawB, change, centre, best.d * s.scale);\n"
     "#else\n"
     "        match3x3Fast(a, b, centre, best.d * s.scale, lumaM);\n"
     "#endif\n"
     "        addTotals(totals, lumaM, best.d);\n"
     "    }\n"
     "}\n"
     "\n"
     "static inline float between(float before, float at, float after) {\n"
     "    float rise = max(before, after) - at;\n"
     "    return rise > 1e-6f ? clamp(0.5f * (before - after) / rise, -0.5f, 0.5f) : 0.0f;\n"
     "}\n"
     "\n"
     "// Sub-pixel refinement at half the size with fast 9-tap FP16 YCoCgD matching.\n"
     "kernel void refine(texture2d<half, access::sample> a [[texture(0)]],\n"
     "                   texture2d<half, access::sample> b [[texture(1)]],\n"
     "                   texture2d<half, access::read> field [[texture(2)]],\n"
     "                   texture2d<half, access::write> dest [[texture(4)]],\n"
     "#if FG_LIGHT\n"
     "                   texture2d<half, access::sample> rawA [[texture(5)]],\n"
     "                   texture2d<half, access::sample> rawB [[texture(6)]],\n"
     "                   texture2d<half, access::sample> change [[texture(7)]],\n"
     "#endif\n"
     "                   constant Search &s [[buffer(0)]],\n"
     "                   device atomic_uint *totals [[buffer(1)]],\n"
     "                   uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    float2 size = float2(a.get_width(), a.get_height());\n"
     "    float2 centre = (float2(gid) + 0.5f) * s.cell * s.scale;\n"
     "    int2 last = int2(field.get_width() - 1, field.get_height() - 1);\n"
     "    float2 d = float2(field.read(uint2(min(int2(gid), last))).xy);\n"
     "    float2 ds = d * s.scale;\n"
     "    bool interior = all(centre - ds >= 2.0f) && all(centre - ds <= size - 2.0f) &&\n"
     "                    all(centre + ds >= 2.0f) && all(centre + ds <= size - 2.0f);\n"
     "    if (!interior) {\n"
     "        dest.write(half4(half2(d), 0.0h, 0.0h), gid);\n"
     "        return;\n"
     "    }\n"
     "    float stride = s.refine / s.scale;\n"
     "    float lumaM = 0.0f, tmpL = 0.0f;\n"
     "    float c = match3x3Fast(a, b, centre, ds, lumaM);\n"
     "    float cl = 0.0f, cr = 0.0f, cu = 0.0f, cd = 0.0f;\n"
     "    bool fit = false;\n"
     "    for (int i = 0; i < 3 && !fit; i++) {\n"
     "        float reach = i == 0 ? 2.0f * stride : stride;\n"
     "        float2 ex = float2(reach, 0.0f), ey = float2(0.0f, reach);\n"
     "        cl = match3x3Fast(a, b, centre, (d - ex) * s.scale, tmpL);\n"
     "        cr = match3x3Fast(a, b, centre, (d + ex) * s.scale, tmpL);\n"
     "        cu = match3x3Fast(a, b, centre, (d - ey) * s.scale, tmpL);\n"
     "        cd = match3x3Fast(a, b, centre, (d + ey) * s.scale, tmpL);\n"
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
     "    dest.write(half4(half2(d), 0.0h, 0.0h), gid);\n"
     "    if (s.stats != 0) {\n"
     "#if FG_LIGHT\n"
     "        lumaM = lightTotals(a, b, rawA, rawB, change, centre, d * s.scale);\n"
     "#else\n"
     "        match3x3Fast(a, b, centre, d * s.scale, lumaM);\n"
     "#endif\n"
     "        addTotals(totals, lumaM, d);\n"
     "    }\n"
     "}\n"
     "\n"
     "static inline float matchCross(texture2d<half, access::sample> a, texture2d<half, access::sample> b,\n"
     "                               float2 centre, float2 d) {\n"
     "    const float2 around[4] = {float2(-1.0f, 0.0f), float2(1.0f, 0.0f), float2(0.0f, -1.0f), float2(0.0f, 1.0f)};\n"
     "    half cost = 2.0h * dot(abs(a.sample(bilinear, centre - d) - b.sample(bilinear, centre + d)), FeatW);\n"
     "    for (int i = 0; i < 4; i++) {\n"
     "        float2 q = centre + around[i];\n"
     "        cost += dot(abs(a.sample(bilinear, q - d) - b.sample(bilinear, q + d)), FeatW);\n"
     "    }\n"
     "    return float(cost) * (1.0f / 6.0f);\n"
     "}\n"
     "\n"
     "constant float EdgeStill = 0.04f;  // choose: the match without motion that keeps a pixel at the edge still\n"
     "// choose: a HUD's see-through layer. An edge (a luminance slope of HudEdge or more, as a 2x2 block's) in the same place\n"
     "// in both frames (within HudSame of it), where the scene moves with the camera by HudMotion pixels or more, matched\n"
     "// better without motion than with the motion found (by HudMargin), for HudFrames pairs running, makes the cells of\n"
     "// HudCell blocks (8x8 pixels) around it keep still.\n"
     "constant float HudEdge = 0.08f, HudSame = 0.3f, HudMargin = 0.01f, HudFrames = 2.0f, HudMotion = 4.0f;\n"
     "constant constexpr int HudCell = 4;\n"
     "\n"
     "template <typename T> static inline float2 lumaSlope(T t, int2 p) {\n"
     "    int2 end = int2(t.get_width() - 1, t.get_height() - 1);\n"
     "    float l = float(t.read(uint2(clamp(p - int2(1, 0), int2(0), end))).r);\n"
     "    float r = float(t.read(uint2(clamp(p + int2(1, 0), int2(0), end))).r);\n"
     "    float u = float(t.read(uint2(clamp(p - int2(0, 1), int2(0), end))).r);\n"
     "    float d = float(t.read(uint2(clamp(p + int2(0, 1), int2(0), end))).r);\n"
     "    return float2(r - l, d - u);\n"
     "}\n"
     "\n"
     "struct Select {\n"
     "    float cell; int window; float still; int sharp; float spread; int fresh; float unchanged; float hold;\n"
     "    float flat;\n"
     "    float verify;\n"
     "    int depth;        // both frames' depths are bound (FG_DEPTH)\n"
     "};\n"
     "\n"
     "#if FG_DEPTH\n"
     "// Each frame's depth as ln of the camera's depth over the near plane (depthPrep). Read at the nearest pixel, in the\n"
     "// frame's pixels.\n"
     "static inline float depthAt(texture2d<half, access::read> depth, float2 p) {\n"
     "    int2 last = int2(depth.get_width() - 1, depth.get_height() - 1);\n"
     "    return float(depth.read(uint2(clamp(int2(floor(p)), int2(0), last))).r);\n"
     "}\n"
     "\n"
     "// A depth buffer (src, a depth texture covering the frame: s.scale takes a frame pixel to it) as depthAt reads it.\n"
     "// Depth buffers keep about near / depth (reversed) or 1 - near / depth, with the far plane far away; the near plane drops\n"
     "// out of the ratios depthAt's values are compared by. s.upsideDown: the host said its first row is the frame's last.\n"
     "struct DepthPrep { float2 scale; int reversed; int upsideDown; };\n"
     "\n"
     "// Which way up the depth goes with the frame, whatever the host said (depthVote, depthWay): choice 0 while the depth has\n"
     "// not told (the host's word holds), 1 as given, 2 turned over. GL keeps a picture's first row at the bottom, and a D3D\n"
     "// game drawn through GL may keep its own the other way: the host can only guess from GL's convention.\n"
     "struct DepthWay { uint choice; uint streak; uint last; uint decisions; uint points; uint given; uint turned; uint checks;\n"
     "                  uint lo; uint hi; };  // lo, hi: the depth values the last vote saw, as float bits (lo > hi: none)\n"
     "\n"
     "static inline float lnDepth(depth2d<float, access::read> src, int2 p, int reversed) {\n"
     "    int2 last = int2(src.get_width() - 1, src.get_height() - 1);\n"
     "    float d = src.read(uint2(clamp(p, int2(0), last)));\n"
     "    float nearOverDepth = reversed != 0 ? d : 1.0f - d;\n"
     "    return -log(clamp(nearOverDepth, 1e-6f, 1.0f));\n"
     "}\n"
     "\n"
     "kernel void depthPrep(depth2d<float, access::read> src [[texture(0)]],\n"
     "                      texture2d<half, access::write> dest [[texture(1)]],\n"
     "                      constant DepthPrep &s [[buffer(0)]],\n"
     "                      device const DepthWay &way [[buffer(1)]],\n"
     "                      uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    bool down = way.choice == 0u ? s.upsideDown != 0 : way.choice == 2u;\n"
     "    float2 p = (float2(gid) + 0.5f) * s.scale;\n"
     "    if (down) p.y = float(src.get_height()) - p.y;\n"
     "    dest.write(half4(half(lnDepth(src, int2(floor(p)), s.reversed))), gid);\n"
     "}\n"
     "\n"
     "// The picture's edge at p: the largest step of luminance between the pixels on either side.\n"
     "static inline float edgeAt(texture2d<half, access::read> frame, int2 p) {\n"
     "    int2 last = int2(frame.get_width() - 1, frame.get_height() - 1);\n"
     "    const float3 w = float3(0.25f, 0.5f, 0.25f);\n"
     "    float l = dot(float3(frame.read(uint2(clamp(p - int2(1, 0), int2(0), last))).rgb), w);\n"
     "    float r = dot(float3(frame.read(uint2(clamp(p + int2(1, 0), int2(0), last))).rgb), w);\n"
     "    float u = dot(float3(frame.read(uint2(clamp(p - int2(0, 1), int2(0), last))).rgb), w);\n"
     "    float d = dot(float3(frame.read(uint2(clamp(p + int2(0, 1), int2(0), last))).rgb), w);\n"
     "    return max(abs(r - l), abs(d - u));\n"
     "}\n"
     "\n"
     "// Where the depth as given steps (by over a fifth of its value between the pixels on either side: an outline), the\n"
     "// picture has an edge too, if the depth lies the way it is read. One thread a 4 x 4 block of the frame: vote[0] counts\n"
     "// the steps, vote[1] adds the picture's edge where each lands as given, vote[2] where it lands turned over; vote[3] and\n"
     "// vote[4] keep the least and greatest depth seen (a depth all one value holds no scene: an empty or cleared copy).\n"
     "kernel void depthVote(depth2d<float, access::read> src [[texture(0)]],\n"
     "                      texture2d<half, access::read> frame [[texture(1)]],\n"
     "                      constant DepthPrep &s [[buffer(0)]],\n"
     "                      device atomic_uint *vote [[buffer(1)]],\n"
     "                      uint2 gid [[thread_position_in_grid]]) {\n"
     "    int2 size = int2(frame.get_width(), frame.get_height());\n"
     "    int2 p = int2(gid) * 4 + 2;\n"
     "    if (p.x >= size.x - 1 || p.y >= size.y - 1) return;\n"
     "    int2 d = int2(floor((float2(p) + 0.5f) * s.scale));\n"
     "    float raw = src.read(uint2(clamp(d, int2(0), int2(src.get_width() - 1, src.get_height() - 1))));\n"
     "    if (raw >= 0.0f && raw <= 1.0f) {\n"
     "        atomic_fetch_min_explicit(&vote[3], as_type<uint>(raw), memory_order_relaxed);\n"
     "        atomic_fetch_max_explicit(&vote[4], as_type<uint>(raw), memory_order_relaxed);\n"
     "    }\n"
     "    float across = abs(lnDepth(src, d + int2(1, 0), s.reversed) - lnDepth(src, d - int2(1, 0), s.reversed));\n"
     "    float down = abs(lnDepth(src, d + int2(0, 1), s.reversed) - lnDepth(src, d - int2(0, 1), s.reversed));\n"
     "    if (max(across, down) < 0.2f) return;\n"
     "    atomic_fetch_add_explicit(&vote[0], 1u, memory_order_relaxed);\n"
     "    atomic_fetch_add_explicit(&vote[1], uint(edgeAt(frame, p) * 1024.0f), memory_order_relaxed);\n"
     "    atomic_fetch_add_explicit(&vote[2], uint(edgeAt(frame, int2(p.x, size.y - 1 - p.y)) * 1024.0f), memory_order_relaxed);\n"
     "}\n"
     "\n"
     "// The vote's verdict (one thread): as given, or turned over, when the outlines fall on edges 1.3 times as strong that\n"
     "// way as the other, from 64 steps on; else none. The choice follows two verdicts running that agree; a vote with no\n"
     "// verdict leaves it. fresh: a new depth (its size, format or what the host said changed), the choice starts again.\n"
     "kernel void depthWay(device uint *vote [[buffer(0)]],\n"
     "                     device DepthWay &way [[buffer(1)]],\n"
     "                     constant int &fresh [[buffer(2)]],\n"
     "                     uint tid [[thread_position_in_grid]]) {\n"
     "    if (tid != 0u) return;\n"
     "    if (fresh != 0) way.choice = 0u, way.streak = 0u, way.last = 0u, way.checks = 0u;\n"
     "    uint points = vote[0], given = vote[1], turned = vote[2];\n"
     "    way.lo = vote[3], way.hi = vote[4];\n"
     "    vote[0] = 0u, vote[1] = 0u, vote[2] = 0u, vote[3] = 0xffffffffu, vote[4] = 0u;\n"
     "    uint verdict = 0u;\n"
     "    if (points >= 64u) {\n"
     "        if (float(turned) > 1.3f * float(given)) verdict = 2u;\n"
     "        else if (float(given) > 1.3f * float(turned)) verdict = 1u;\n"
     "    }\n"
     "    way.streak = verdict == 0u ? 0u : (verdict == way.last ? way.streak + 1u : 1u);\n"
     "    way.last = verdict;\n"
     "    way.points = points, way.given = given, way.turned = turned, way.checks++;\n"
     "    if (way.streak >= 2u && verdict != way.choice) way.choice = verdict, way.decisions++;\n"
     "}\n"
     "\n"
     "// The camera's motion between the two frames, from the motion found and the earlier frame's depth. A point that does not\n"
     "// move by itself, at a in the earlier frame with rho = near / depth there, is at H a + rho e in the later one (both\n"
     "// homogeneous; pixels from the centre, in half heights). H holds the camera's turn and its focal length, e its step,\n"
     "// so with the depth the motion of everything that stands still is known to a fraction of a pixel, wherever the search\n"
     "// could not tell: flat surfaces, repeating textures, the screen's corners. The game's projection is not needed.\n"
     "struct DepthCamera { float h[8]; float e[3]; float conf; float rot[3]; float step[3]; float focal; float pad; };\n"
     "\n"
     "static inline float2 cameraMoves(constant DepthCamera &m, float2 a, float rho) {\n"
     "    float3 q = float3(m.h[0] * a.x + m.h[1] * a.y + m.h[2] + rho * m.e[0],\n"
     "                      m.h[3] * a.x + m.h[4] * a.y + m.h[5] + rho * m.e[1],\n"
     "                      m.h[6] * a.x + m.h[7] * a.y + 1.0f + rho * m.e[2]);\n"
     "    return float2(q.x, q.y) / q.z;\n"
     "}\n"
     "\n"
     "// Half the camera's motion at frame pixel p of the frame made (as the search's motions), from a first guess d: where\n"
     "// the earlier frame's point lands halfway is moved onto p, three times.\n"
     "static inline float2 depthCameraFlow(constant DepthCamera &m, texture2d<half, access::read> depthA, float2 p, float2 d) {\n"
     "    float2 c = float2(depthA.get_width(), depthA.get_height()) * 0.5f;\n"
     "    float s = c.y;\n"
     "    float2 pa = p - d, pb = p + d;\n"
     "    for (int i = 0; i < 4; i++) {\n"
     "        pb = cameraMoves(m, (pa - c) / s, exp(-depthAt(depthA, pa))) * s + c;\n"
     "        if (i < 3) pa += p - 0.5f * (pa + pb);\n"
     "    }\n"
     "    return 0.5f * (pb - pa);\n"
     "}\n"
     "\n"
     "\n"
     "// Points the camera's motion is fitted on: one a cell of a 32 x 24 grid, at the cell's centre, matched exhaustively at\n"
     "// half the size (3x3 patches) within 16 frame pixels each way of the search's motion there, to a fraction of a pixel\n"
     "// (a parabola through the best and its neighbours). A point is kept only where its best match is clearly better than\n"
     "// any other not next to it: a texture's period, or a flat surface, matches as well elsewhere, and the search can be a\n"
     "// period off over a whole wall, which no reweighting would then drop. Weight: the detail over the cost, 0 if not clear.\n"
     "struct CameraPoint { float2 a; float2 b; float weight; float pad; };\n"
     "constant constexpr int PointRange = 8;  // half-size pixels each way\n"
     "\n"
     "static inline float pointCost(texture2d<half, access::sample> a, texture2d<half, access::sample> b, float2 p, float2 d) {\n"
     "    float cost = 0.0f;\n"
     "    for (int y = -1; y <= 1; y++)\n"
     "        for (int x = -1; x <= 1; x++) {\n"
     "            float2 q = p + float2(float(x), float(y));\n"
     "            cost += float(dot(abs(a.sample(bilinear, q - d) - b.sample(bilinear, q + d)), FeatW));\n"
     "        }\n"
     "    return cost * (1.0f / 9.0f);\n"
     "}\n"
     "\n"
     "kernel void cameraPoints(texture2d<half, access::read> field [[texture(0)]],\n"
     "                         texture2d<half, access::sample> a [[texture(1)]],\n"
     "                         texture2d<half, access::sample> b [[texture(2)]],\n"
     "                         device CameraPoint *points [[buffer(0)]],\n"
     "                         constant float &cell [[buffer(1)]],\n"
     "                         uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= 32u || gid.y >= 24u) return;\n"
     "    int fw = int(field.get_width()), fh = int(field.get_height());\n"
     "    int2 at = int2(int((float(gid.x) + 0.5f) * float(fw) / 32.0f), int((float(gid.y) + 0.5f) * float(fh) / 24.0f));\n"
     "    float2 p = (float2(at) + 0.5f) * cell * 0.5f, d = float2(field.read(uint2(at)).xy) * 0.5f;  // at half the size\n"
     "    float2 size = float2(a.get_width(), a.get_height());\n"
     "    float best = 1e30f, second = 1e30f;\n"
     "    int2 bo = int2(0);\n"
     "    for (int y = -PointRange; y <= PointRange; y++)\n"
     "        for (int x = -PointRange; x <= PointRange; x++) {\n"
     "            float2 o = d + float2(float(x), float(y)) * 0.5f;\n"
     "            if (any(p - o < 2.0f) || any(p - o > size - 2.0f) || any(p + o < 2.0f) || any(p + o > size - 2.0f)) continue;\n"
     "            float cost = pointCost(a, b, p, o);\n"
     "            if (cost < best) {\n"
     "                if (abs(x - bo.x) > 1 || abs(y - bo.y) > 1) second = min(second, best);\n"
     "                best = cost;\n"
     "                bo = int2(x, y);\n"
     "            } else if ((abs(x - bo.x) > 1 || abs(y - bo.y) > 1) && cost < second) {\n"
     "                second = cost;\n"
     "            }\n"
     "        }\n"
     "    CameraPoint out = {float2(0.0f), float2(0.0f), 0.0f, 0.0f};\n"
     "    if (best < 1e29f) {\n"
     "        float2 o = d + float2(bo) * 0.5f;\n"
     "        float cl = pointCost(a, b, p, o - float2(0.5f, 0.0f)), cr = pointCost(a, b, p, o + float2(0.5f, 0.0f));\n"
     "        float cu = pointCost(a, b, p, o - float2(0.0f, 0.5f)), cd = pointCost(a, b, p, o + float2(0.0f, 0.5f));\n"
     "        o += float2(between(cl, best, cr), between(cu, best, cd)) * 0.5f;\n"
     "        float detail = 0.0f;\n"
     "        for (int y = -1; y <= 1; y++)\n"
     "            for (int x = -1; x <= 1; x++) {\n"
     "                float2 q = p + float2(float(x), float(y));\n"
     "                detail += float(min(a.sample(bilinear, q - o).a, b.sample(bilinear, q + o).a));\n"
     "            }\n"
     "        float clear = 1.0f - smoothstep(0.5f, 0.8f, best / max(second, 1e-6f));\n"
     "        out.a = (p - o) * 2.0f;\n"
     "        out.b = (p + o) * 2.0f;\n"
     "        out.weight = clear * (detail * (1.0f / 9.0f) + 0.01f) / (best + 0.01f);\n"
     "    }\n"
     "    points[gid.y * 32u + gid.x] = out;\n"
     "}\n"
     "\n"
     "// The camera's turn (a rotation vector), its step (in near planes) and its focal length (in half heights), fitted on\n"
     "// those points. A free homography, with its 8 terms, let a step sideways pass for a shear where the ground's depth\n"
     "// follows the height. Up to half the points can be a texture's period off together (a whole wall), which a least-squares\n"
     "// fit from a still camera follows: each of the 32 lanes first fits its own camera on 16 points spread over the screen\n"
     "// (lane 0 starting from the last pair's), the one most points agree with (within 3 pixels) is kept, and it is refined\n"
     "// on all of them by Gauss-Newton, each point reweighted by how far it lands from where it was matched (Cauchy, 4 then 2\n"
     "// pixels): what moves by itself does not fit and drops out. One SIMD group. conf: from the share of the weight within 3\n"
     "// pixels (the points are matched to about that; the camera then lands within half a pixel on the bench).\n"
     "constant constexpr int CameraSamples = 24;  // a lane's\n"
     "\n"
     "static inline float3 rotateBy(float3 w, float3 v) {\n"
     "    float angle = length(w);\n"
     "    if (angle < 1e-7f) return v + cross(w, v);\n"
     "    float3 k = w / angle;\n"
     "    float c = cos(angle), sn = sin(angle);\n"
     "    return v * c + cross(k, v) * sn + k * (dot(k, v) * (1.0f - c));\n"
     "}\n"
     "\n"
     "// Where the camera x (turn, step, focal) sees a point at a (from the centre, in half heights) with rho = near / depth.\n"
     "static inline float2 cameraSees(thread const float *x, float2 a, float rho) {\n"
     "    float f = x[6];\n"
     "    float3 v = rotateBy(float3(x[0], x[1], x[2]), float3(a.x / f, a.y / f, 1.0f)) + rho * float3(x[3], x[4], x[5]);\n"
     "    return f * float2(v.x, v.y) / v.z;\n"
     "}\n"
     "\n"
     "constant float CameraStep[7] = {1e-4f, 1e-4f, 1e-4f, 1e-3f, 1e-3f, 1e-3f, 1e-3f};  // for the derivatives\n"
     "\n"
     "// Adds a point's equations (weight w, landing `off` pixels from where it was matched) to the normal equations n (upper\n"
     "// triangle) and r.\n"
     "static inline void cameraNormal(thread const float *x, float2 a, float2 b, float rho, float s, float w,\n"
     "                                thread float *n, thread float *r) {\n"
     "    float2 off = (cameraSees(x, a, rho) - b) * s;\n"
     "    w /= 1.0f;\n"
     "    float2 J[7];\n"
     "    for (int j = 0; j < 7; j++) {\n"
     "        float moved[7];\n"
     "        for (int i = 0; i < 7; i++) moved[i] = x[i];\n"
     "        moved[j] += CameraStep[j];\n"
     "        J[j] = ((cameraSees(moved, a, rho) - b) * s - off) / CameraStep[j];\n"
     "    }\n"
     "    int idx = 0;\n"
     "    for (int i = 0; i < 7; i++) {\n"
     "        for (int j = i; j < 7; j++) n[idx++] += w * dot(J[i], J[j]);\n"
     "        r[i] += w * dot(J[i], off);\n"
     "    }\n"
     "}\n"
     "\n"
     "static inline void solve7(thread float A[7][7], thread float b[7], thread float x[7]) {\n"
     "    for (int col = 0; col < 7; col++) {\n"
     "        int piv = col;\n"
     "        for (int r = col + 1; r < 7; r++) if (fabs(A[r][col]) > fabs(A[piv][col])) piv = r;\n"
     "        if (piv != col) {\n"
     "            for (int k = 0; k < 7; k++) { float t = A[col][k]; A[col][k] = A[piv][k]; A[piv][k] = t; }\n"
     "            float t = b[col]; b[col] = b[piv]; b[piv] = t;\n"
     "        }\n"
     "        if (fabs(A[col][col]) < 1e-12f) continue;\n"
     "        for (int r = col + 1; r < 7; r++) {\n"
     "            float f = A[r][col] / A[col][col];\n"
     "            for (int k = col; k < 7; k++) A[r][k] -= f * A[col][k];\n"
     "            b[r] -= f * b[col];\n"
     "        }\n"
     "    }\n"
     "    for (int r = 6; r >= 0; r--) {\n"
     "        float v = b[r];\n"
     "        for (int k = r + 1; k < 7; k++) v -= A[r][k] * x[k];\n"
     "        x[r] = fabs(A[r][r]) > 1e-12f ? v / A[r][r] : 0.0f;\n"
     "    }\n"
     "}\n"
     "\n"
     "kernel void fitDepthCamera(device const CameraPoint *points [[buffer(2)]],\n"
     "                           texture2d<half, access::read> depthA [[texture(1)]],\n"
     "                           device DepthCamera &out [[buffer(0)]],\n"
     "                           constant int &fresh [[buffer(1)]],\n"
     "                           device uint *totals [[buffer(3)]],\n"
     "                           uint tid [[thread_index_in_threadgroup]]) {\n"
     "    float2 size = float2(depthA.get_width(), depthA.get_height()), c = size * 0.5f;\n"
     "    float s = c.y;\n"
     "    float2 A[CameraSamples], B[CameraSamples];\n"
     "    float rho[CameraSamples], use[CameraSamples];\n"
     "    for (int k = 0; k < CameraSamples; k++) {\n"
     "        CameraPoint q = points[int(tid) + 32 * k];\n"
     "        use[k] = q.weight;\n"
     "        A[k] = (q.a - c) / s;\n"
     "        B[k] = (q.b - c) / s;\n"
     "        rho[k] = exp(-depthAt(depthA, q.a));\n"
     "    }\n"
     "    bool last = fresh == 0 && out.conf > 0.5f;\n"
     "    float focal = fresh == 0 && out.focal > 0.3f && out.focal < 6.0f ? out.focal : 1.6f;\n"
     "    // This lane's camera, on 16 points spread over the screen.\n"
     "    float x[7] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, focal};\n"
     "    if (tid == 0 && last)\n"
     "        for (int k = 0; k < 3; k++) x[k] = out.rot[k], x[3 + k] = out.step[k];\n"
     "    const float reach[6] = {32.0f, 16.0f, 8.0f, 4.0f, 3.0f, 2.0f};\n"
     "    for (int it = 0; it < 6; it++) {\n"
     "        float n[28], r[7], delta[7];\n"
     "        for (int k = 0; k < 28; k++) n[k] = 0.0f;\n"
     "        for (int k = 0; k < 7; k++) r[k] = 0.0f, delta[k] = 0.0f;\n"
     "        for (int j = 0; j < 16; j++) {\n"
     "            CameraPoint q = points[(int(tid) * 151 + j * 293) % (32 * CameraSamples)];\n"
     "            if (q.weight <= 0.0f) continue;\n"
     "            float2 a = (q.a - c) / s, b = (q.b - c) / s;\n"
     "            float rh = exp(-depthAt(depthA, q.a)), off2 = length_squared((cameraSees(x, a, rh) - b) * s);\n"
     "            cameraNormal(x, a, b, rh, s, q.weight / (1.0f + off2 / (reach[it] * reach[it])), n, r);\n"
     "        }\n"
     "        float M[7][7];\n"
     "        int idx = 0;\n"
     "        for (int i = 0; i < 7; i++)\n"
     "            for (int j = i; j < 7; j++) { M[i][j] = n[idx]; M[j][i] = n[idx]; idx++; }\n"
     "        for (int i = 0; i < 7; i++) M[i][i] = M[i][i] * 1.01f + 1e-4f;\n"
     "        solve7(M, r, delta);\n"
     "        for (int k = 0; k < 7; k++) x[k] -= delta[k];\n"
     "        x[6] = clamp(x[6], 0.3f, 6.0f);\n"
     "    }\n"
     "    // How many of all the points agree with it; the best lane's camera for all.\n"
     "    float agree = 0.0f;\n"
     "    for (int i = 0; i < 32 * CameraSamples; i++) {\n"
     "        CameraPoint q = points[i];\n"
     "        if (q.weight <= 0.0f) continue;\n"
     "        float2 off = (cameraSees(x, (q.a - c) / s, exp(-depthAt(depthA, q.a))) - (q.b - c) / s) * s;\n"
     "        if (dot(off, off) < 9.0f) agree += q.weight;\n"
     "    }\n"
     "    float most = simd_max(agree);\n"
     "    uint winner = simd_min(agree == most ? tid : 32u);\n"
     "    for (int k = 0; k < 7; k++) x[k] = simd_broadcast(x[k], ushort(min(winner, 31u)));\n"
     "    // Refined on all the points.\n"
     "    const float close[4] = {4.0f, 3.0f, 2.0f, 2.0f};\n"
     "    for (int it = 0; it < 4; it++) {\n"
     "        float n[28], r[7];\n"
     "        for (int k = 0; k < 28; k++) n[k] = 0.0f;\n"
     "        for (int k = 0; k < 7; k++) r[k] = 0.0f;\n"
     "        for (int k = 0; k < CameraSamples; k++) {\n"
     "            if (use[k] <= 0.0f) continue;\n"
     "            float off2 = length_squared((cameraSees(x, A[k], rho[k]) - B[k]) * s);\n"
     "            cameraNormal(x, A[k], B[k], rho[k], s, use[k] / (1.0f + off2 / (close[it] * close[it])), n, r);\n"
     "        }\n"
     "        for (int k = 0; k < 28; k++) n[k] = simd_sum(n[k]);\n"
     "        for (int k = 0; k < 7; k++) r[k] = simd_sum(r[k]);\n"
     "        float delta[7] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};\n"
     "        if (tid == 0) {\n"
     "            float M[7][7];\n"
     "            int idx = 0;\n"
     "            for (int i = 0; i < 7; i++)\n"
     "                for (int j = i; j < 7; j++) { M[i][j] = n[idx]; M[j][i] = n[idx]; idx++; }\n"
     "            for (int i = 0; i < 7; i++) M[i][i] = M[i][i] * 1.001f + 1e-6f;\n"
     "            solve7(M, r, delta);\n"
     "        }\n"
     "        for (int k = 0; k < 7; k++) x[k] -= simd_broadcast(delta[k], ushort(0));\n"
     "        x[6] = clamp(x[6], 0.3f, 6.0f);\n"
     "    }\n"
     "    float best[7];\n"
     "    for (int k = 0; k < 7; k++) best[k] = x[k];\n"
     "\n"     "    float fit = 0.0f, valid = 0.0f;\n"
     "    for (int k = 0; k < CameraSamples; k++) {\n"
     "        if (use[k] <= 0.0f) continue;\n"
     "        float2 off = (cameraSees(best, A[k], rho[k]) - B[k]) * s;\n"
     "        valid += use[k];\n"
     "        if (dot(off, off) < 9.0f) fit += use[k];\n"
     "    }\n"
     "    fit = simd_sum(fit);\n"
     "    valid = simd_sum(valid);\n"
     "    if (tid == 0) {\n"
     "        // As cameraMoves takes it: H = K R K^-1 and e = K step, both over H's last term (K = diag(f, f, 1)).\n"
     "        float f = best[6];\n"
     "        float3 w = float3(best[0], best[1], best[2]);\n"
     "        float3 r0 = rotateBy(w, float3(1.0f, 0.0f, 0.0f)), r1 = rotateBy(w, float3(0.0f, 1.0f, 0.0f));\n"
     "        float3 r2 = rotateBy(w, float3(0.0f, 0.0f, 1.0f));  // R's columns\n"
     "        float last22 = r2.z;\n"
     "        float H[8] = {r0.x, r1.x, f * r2.x, r0.y, r1.y, f * r2.y, r0.z / f, r1.z / f};\n"
     "        for (int k = 0; k < 8; k++) out.h[k] = H[k] / last22;\n"
     "        out.e[0] = f * best[3] / last22;\n"
     "        out.e[1] = f * best[4] / last22;\n"
     "        out.e[2] = best[5] / last22;\n"
     "        out.conf = clamp((fit / max(valid, 1e-6f) - 0.25f) / 0.25f, 0.0f, 1.0f);\n"
     "        totals[8] = uint(out.conf * 1024.0f);\n"
     "        for (int k = 0; k < 3; k++) out.rot[k] = best[k], out.step[k] = best[3 + k];\n"
     "        out.focal = f;\n"
     "    }\n"
     "}\n"
     "#endif\n"
     "\n"
     "kernel void choose(texture2d<half, access::sample> a [[texture(0)]],\n"
     "                   texture2d<half, access::sample> b [[texture(1)]],\n"
     "                   texture2d<half, access::read> field [[texture(2)]],\n"
     "                   texture2d<half, access::write> dest [[texture(3)]],\n"
     "                   texture2d<half, access::read> heldBefore [[texture(4)]],\n"
     "                   texture2d<half, access::write> held [[texture(5)]],\n"
     "#if FG_LIGHT\n"
     "                   texture2d<half, access::read> rawA [[texture(6)]],\n"
     "                   texture2d<half, access::read> rawB [[texture(7)]],\n"
     "#endif\n"
     "#if FG_DEPTH\n"
     "                   texture2d<half, access::read> depthA [[texture(8)]],\n"
     "                   texture2d<half, access::read> aroundBefore [[texture(9)]],\n"
     "                   constant DepthCamera &camera [[buffer(1)]],\n"
     "                   device atomic_uint *totals [[buffer(2)]],\n"
     "#endif\n"
     "                   texture2d<half, access::read> hudBefore [[texture(10)]],\n"
     "                   texture2d<half, access::write> hud [[texture(11)]],\n"
     "                   texture2d<half, access::read> hudCells [[texture(12)]],\n"
     "                   constant CameraModel &flat [[buffer(3)]],\n"
     "                   constant Select &s [[buffer(0)]],\n"
     "                   uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    float2 size = float2(a.get_width(), a.get_height());\n"
     "    float2 centre = float2(gid) + 0.5f;\n"
     "    float2 g = centre * 2.0f / s.cell - 0.5f;\n"
     "    int2 g0 = int2(floor(g));\n"
     "    float2 f = clamp(g - float2(g0), float2(0.0f), float2(1.0f));\n"
     "    int2 last = int2(field.get_width() - 1, field.get_height() - 1);\n"
     "    float2 d00 = float2(field.read(uint2(clamp(g0, int2(0), last))).xy);\n"
     "    float2 d10 = float2(field.read(uint2(clamp(g0 + int2(1, 0), int2(0), last))).xy);\n"
     "    float2 d01 = float2(field.read(uint2(clamp(g0 + int2(0, 1), int2(0), last))).xy);\n"
     "    float2 d11 = float2(field.read(uint2(clamp(g0 + int2(1, 1), int2(0), last))).xy);\n"
     "    float2 mixed = mix(mix(d00, d10, f.x), mix(d01, d11, f.x), f.y);\n"
     "    if (s.sharp == 0) {\n"
     "        float2 tries[6] = {mixed, d00, d10, d01, d11, float2(0.0f)};\n"
     "        float2 best = mixed;\n"
     "        float bestCost = 1e30f;\n"
     "        for (int i = 0; i < 6; i++) {\n"
     "            float c = matchCross(a, b, centre, tries[i] * 0.5f);\n"
     "            if (i == 5) c -= s.still;\n"
     "            if (c < bestCost) { bestCost = c; best = tries[i]; }\n"
     "        }\n"
     "        dest.write(half4(half2(best), 0.0h, 0.0h), gid);\n"
     "        return;\n"
     "    }\n"
     "#if FG_LIGHT\n"
     "    // The features as built: after the lighting pass a still pixel changes with what moves around it.\n"
     "    half3 fa = rawA.read(gid).rgb, fb = rawB.read(gid).rgb;\n"
     "#else\n"
     "    half3 fa = a.read(gid).rgb, fb = b.read(gid).rgb;\n"
     "#endif\n"
     "    bool same = (abs(fa.r - fb.r) < half(s.unchanged)) && (abs(fa.g - fb.g) < 0.005h) && (abs(fa.b - fb.b) < 0.005h);\n"
     "    half count = same ? min((s.fresh != 0 ? 0.0h : heldBefore.read(gid).r) + 1.0h, 15.0h) : 0.0h;\n"
     "    held.write(half4(count), gid);\n"
     "    if (float(count) >= s.hold) {\n"
     "        hud.write(half4(0.0h), gid);\n"
     "        dest.write(half4(0.0h), gid);\n"
     "        return;\n"
     "    }\n"
     "    // A HUD's see-through layer (a map, the box behind a number): its edges stay where they are on the screen while\n"
     "    // the scene moves behind, and the scene's motion drags them along. Blending the two frames as they are does far\n"
     "    // better there (on the bench's map in a fast turn, 2.65 against 7.6 to 14). An edge in the same place in both\n"
     "    // frames that matches better without motion than with the motion found counts pairs running (hud); in the cells\n"
     "    // around those that held one for HudFrames pairs in the last pair (hudCells), nothing moves.\n"
     "    float knownMixed = -1.0f;  // matchCross of `mixed`, when known\n"
     "#if FG_LIGHT\n"
     "    float2 ga = lumaSlope(rawA, int2(gid)), gb = lumaSlope(rawB, int2(gid));\n"
     "#else\n"
     "    float2 ga = lumaSlope(a, int2(gid)), gb = lumaSlope(b, int2(gid));\n"
     "#endif\n"
     "    float na = length(ga), nb = length(gb);\n"
     "    half hudBeforeHere = s.fresh != 0 ? 0.0h : hudBefore.read(gid).r, hudNow = max(hudBeforeHere - 1.0h, 0.0h);\n"
     "    if (min(na, nb) > HudEdge && length(ga - gb) < HudSame * max(na, nb)) {\n"
     "        // Only where the scene moves with the camera, and enough to tell: elsewhere (the camera still, what moves by\n"
     "        // itself, the far parts of a step sideways) an edge that stays tells nothing, and the count stays.\n"
     "        float2 model = flat.conf > 0.5f ? evalCamera(flat, centre / size * 2.0f - 1.0f) : float2(0.0f);\n"
     "        bool moves = length(mixed) >= HudMotion && length(model) >= HudMotion &&\n"
     "                     length(mixed - model) < 0.25f * length(model) + 2.0f;\n"
     "        hudNow = hudBeforeHere;\n"
     "        if (moves) {\n"
     "            float c0 = matchCross(a, b, centre, float2(0.0f));\n"
     "            knownMixed = matchCross(a, b, centre, mixed * 0.5f);\n"
     "            // Better without motion: one pair more; as good: as it was; worse: none.\n"
     "            hudNow = c0 < knownMixed - HudMargin ? min(hudBeforeHere + 1.0h, 15.0h)\n"
     "                   : c0 <= knownMixed + HudMargin ? hudBeforeHere : 0.0h;\n"
     "        }\n"
     "    }\n"
     "    hud.write(half4(hudNow), gid);\n"
     "    if (s.fresh == 0) {\n"
     "        int2 cell = int2(gid) / HudCell, cend = int2(hudCells.get_width() - 1, hudCells.get_height() - 1);\n"
     "        half most = 0.0h;\n"
     "        for (int y = -1; y <= 1; y++)\n"
     "            for (int x = -1; x <= 1; x++)\n"
     "                most = max(most, hudCells.read(uint2(clamp(cell + int2(x, y), int2(0), cend))).r);\n"
     "        if (float(most) >= HudFrames) {\n"
     "            dest.write(half4(0.0h), gid);\n"
     "            return;\n"
     "        }\n"
     "    }\n"
     "#if FG_DEPTH\n"
     "    // The camera's motion where it matches at least as well: right on everything that stands still, where the search\n"
     "    // can be a texture's period or a flat surface's guess off (a bonus for it changed nothing on the bench). Not next to\n"
     "    // what stayed the same in the last pair (the HUD and see-through overlays: compose would draw their edges from where\n"
     "    // the camera moved).\n"
     "    bool besideStill = s.fresh == 0 && float(aroundBefore.read(gid).r) >= s.hold;\n"
     "    float mixedCost = -1.0f;  // matchCross of `mixed`, when known\n"
     "    if (s.depth != 0 && camera.conf > 0.5f && !besideStill) {\n"
     "        float2 moved = depthCameraFlow(camera, depthA, centre * 2.0f, mixed);\n"
     "        float cost = matchCross(a, b, centre, moved * 0.5f);\n"
     "        mixedCost = matchCross(a, b, centre, mixed * 0.5f);\n"
     "        bool taken = cost <= mixedCost;\n"
     "        if (taken) mixed = moved, mixedCost = cost;\n"
     "        // The share of the picture that takes it, from one block in 64 (totals[9] of totals[10]).\n"
     "        if ((gid.x & 7u) == 0u && (gid.y & 7u) == 0u) {\n"
     "            atomic_fetch_add_explicit(&totals[10], 1u, memory_order_relaxed);\n"
     "            if (taken) atomic_fetch_add_explicit(&totals[9], 1u, memory_order_relaxed);\n"
     "        }\n"
     "    }\n"
     "#else\n"
     "    float mixedCost = -1.0f;\n"
     "#endif\n"
     "    if (mixedCost < 0.0f) mixedCost = knownMixed;  // the depth's camera, when it ran, may have changed `mixed`\n"
     "    float2 dsM = mixed * 0.5f;\n"
     "    bool interior = all(centre - dsM >= 1.0f) && all(centre - dsM <= size - 1.0f) &&\n"
     "                    all(centre + dsM >= 1.0f) && all(centre + dsM <= size - 1.0f);\n"
     "    if (!interior) {\n"
     "        // One of its samples outside the frame: no motion where that matches well, as a HUD's overlay at the edge\n"
     "        // (what comes into view does not match where it was).\n"
     "        bool stays = EdgeStill > 0.0f && matchCross(a, b, centre, float2(0.0f)) < EdgeStill;\n"
     "        dest.write(half4(half2(stays ? float2(0.0f) : mixed), 0.0h, 0.0h), gid);\n"
     "        return;\n"
     "    }\n"
     "    float2 lo = min(min(d00, d10), min(d01, d11)), hi = max(max(d00, d10), max(d01, d11));\n"
     "    float2 best = mixed;\n"
     "    float bestCost = 0.0f;\n"
     "    if (any(hi - lo > s.spread)) {\n"
     "        bestCost = mixedCost >= 0.0f ? mixedCost : matchCross(a, b, centre, mixed * 0.5f);\n"
     "        float2 tries[4] = {d00, d10, d01, d11};\n"
     "        // A cost is never below 0: once the best is within 0.002 of it, no other can take its place.\n"
     "        for (int i = 0; i < 4 && bestCost > 0.002f; i++) {\n"
     "            float c = matchCross(a, b, centre, tries[i] * 0.5f);\n"
     "            if (c < bestCost - 0.002f) { bestCost = c; best = tries[i]; }\n"
     "        }\n"
     "    } else if (s.verify > 0.0f) {\n"
     "        bestCost = mixedCost >= 0.0f ? mixedCost : matchCross(a, b, centre, mixed * 0.5f);\n"
     "    }\n"
     "    // Static held-item / HUD edge protection without overwriting moving textured objects.\n"
     "    if (s.verify > 0.0f && bestCost > s.verify) {\n"
     "        float c0 = matchCross(a, b, centre, float2(0.0f));\n"
     "        if (c0 < 0.006f && c0 < bestCost - 0.012f) best = float2(0.0f);\n"
     "    }\n"
     "    dest.write(half4(half2(best), 0.0h, 0.0h), gid);\n"
     "}\n"
     "\n"
     "// Pixels that did not change: how many pairs running each pixel has been the same in both frames (to 15). Compose\n"
     "// draws one that was the same in the last two pairs as it is. The held map (choose) takes a whole 2x2 block, which a\n"
     "// line of the HUD one pixel wide, or the edge of a letter, always shares with what moves behind it: those were drawn\n"
     "// from where the scene moved. A pixel that stays the same has no reason to be different in between, HUD or not.\n"
     "kernel void stillCount(texture2d<half, access::read> a [[texture(0)]],\n"
     "                       texture2d<half, access::read> b [[texture(1)]],\n"
     "                       texture2d<half, access::read> before [[texture(2)]],\n"
     "                       texture2d<half, access::write> after [[texture(3)]],\n"
     "                       texture2d<half, access::read> held [[texture(4)]],\n"
     "                       texture2d<half, access::write> around [[texture(5)]],\n"
     "                       constant int &fresh [[buffer(0)]],\n"
     "                       uint2 gid [[thread_position_in_grid]]) {\n"
     "    // A thread for each 2x2 pixels (the held map's blocks).\n"
     "    if (gid.x >= held.get_width() || gid.y >= held.get_height()) return;\n"
     "    for (uint k = 0; k < 4u; k++) {\n"
     "        uint2 p = gid * 2u + uint2(k & 1u, k >> 1);\n"
     "        if (p.x >= after.get_width() || p.y >= after.get_height()) continue;\n"
     "        bool same = all(a.read(p).rgb == b.read(p).rgb);\n"
     "        half count = same ? min((fresh != 0 ? 0.0h : before.read(p).r) + 1.0h, 15.0h) : 0.0h;\n"
     "        after.write(half4(count), p);\n"
     "    }\n"
     "    // And the held map choose just wrote, spread over the blocks around: the most pairs any of them was held, which\n"
     "    // compose and the next pair's choose read once instead of the 9 blocks each.\n"
     "    int2 h = int2(gid), end = int2(held.get_width() - 1, held.get_height() - 1);\n"
     "    half most = 0.0h;\n"
     "    for (int y = -1; y <= 1; y++)\n"
     "        for (int x = -1; x <= 1; x++)\n"
     "            most = max(most, held.read(uint2(clamp(h + int2(x, y), int2(0), end))).r);\n"
     "    around.write(half4(most), gid);\n"
     "}\n"
     "\n"
     "// The HUD's layer by cells of HudCell x HudCell of choose's blocks: the most pairs running any of them held an edge of\n"
     "// one, for the next pair's choose.\n"
     "kernel void hudCells(texture2d<half, access::read> hud [[texture(0)]],\n"
     "                     texture2d<half, access::write> cells [[texture(1)]],\n"
     "                     uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= cells.get_width() || gid.y >= cells.get_height()) return;\n"
     "    int2 end = int2(hud.get_width() - 1, hud.get_height() - 1);\n"
     "    half most = 0.0h;\n"
     "    for (int y = 0; y < HudCell; y++)\n"
     "        for (int x = 0; x < HudCell; x++)\n"
     "            most = max(most, hud.read(uint2(min(int2(gid) * HudCell + int2(x, y), end))).r);\n"
     "    cells.write(half4(most), gid);\n"
     "}\n"
     "\n"
     "struct Compose { float cut; int sharp; float hold; float at; };\n"
     "constant float BendConf = 0.35f;  // the camera model's confidence from which compose follows its curve\n"
     "\n"
     "static inline half borderWeightB(float at, float2 from, float2 to, float2 size) {\n"
     "    float visA = clamp(min(min(from.x, size.x - from.x), min(from.y, size.y - from.y)) * (1.0f / 3.0f), 0.0f, 1.0f);\n"
     "    float visB = clamp(min(min(to.x,   size.x - to.x),   min(to.y,   size.y - to.y))   * (1.0f / 3.0f), 0.0f, 1.0f);\n"
     "    float wA = (1.0f - at) * visA;\n"
     "    float wB = at * visB;\n"
     "    float sum = wA + wB;\n"
     "    return half(sum > 1e-4f ? (wB / sum) : at);\n"
     "}\n"
     "\n"
     "kernel void compose(texture2d<half, access::sample> a [[texture(0)]],\n"
     "                    texture2d<half, access::sample> b [[texture(1)]],\n"
     "                    texture2d<half, access::sample> field [[texture(2)]],\n"
     "                    texture2d<half, access::write> dest [[texture(3)]],\n"
     "                    texture2d<half, access::read> heldAround [[texture(4)]],\n"
     "                    texture2d<half, access::read> still [[texture(5)]],\n"
     "                    constant Compose &s [[buffer(0)]],\n"
     "                    device const uint *totals [[buffer(1)]],\n"
     "                    constant CameraModel &cam [[buffer(2)]],\n"
     "                    uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= dest.get_width() || gid.y >= dest.get_height()) return;\n"
     "    if (totals[2] > 0u && float(totals[0]) / 1024.0f > s.cut * float(totals[2])) {\n"
     "        dest.write(b.read(gid), gid);\n"
     "        return;\n"
     "    }\n"
     "    // What stayed the same in the last pairs is drawn as it is (still); so is a pixel the same in both frames whose\n"
     "    // 2x2 block or one around it was held (heldAround, the held map spread over its neighbours): the diagonal tips of\n"
     "    // thin HUD elements, a crosshair's or a bar's corners, stay steady.\n"
     "    if (s.sharp != 0 && float(still.read(gid).r) >= 2.0f) {\n"
     "        dest.write(half4(a.read(gid).rgb, 1.0h), gid);\n"
     "        return;\n"
     "    }\n"
     "    if (s.sharp != 0) {\n"
     "        int2 h = int2(gid / 2u), end = int2(heldAround.get_width() - 1, heldAround.get_height() - 1);\n"
     "        if (float(heldAround.read(uint2(clamp(h, int2(0), end))).r) >= s.hold) {\n"
     "            half4 pa = a.read(gid), pb = b.read(gid);\n"
     "            if (all(pa.rgb == pb.rgb)) {\n"
     "                dest.write(half4(pa.rgb, 1.0h), gid);\n"
     "                return;\n"
     "            }\n"
     "        }\n"
     "    }\n"
     "    uint2 end = uint2(field.get_width() - 1, field.get_height() - 1);\n"
     "    float2 size = float2(a.get_width(), a.get_height());\n"
     "    // The motions are of pairs centred where they were searched; a point on a turn's curved path is not halfway\n"
     "    // between its pair (s.at of the way along it: 4 at (1 - at) of the bend at the middle).\n"
     "    float2 p = float2(gid) + 0.5f;\n"
     "    if (cam.conf > BendConf) {\n"
     "        float2 here = float2(field.sample(bilinear, p * 0.5f).xy), model = evalCamera(cam, p / size * 2.0f - 1.0f);\n"
     "        if (length(here - model) < 0.25f * length(model) + 2.0f)\n"
     "            p += cameraBend(cam, p, size) * (4.0f * s.at * (1.0f - s.at));\n"
     "    }\n"
     "    float2 dNear = float2(field.read(uint2(clamp(int2(floor(p * 0.5f)), int2(0), int2(end)))).xy);\n"
     "    float2 dBil = float2(field.sample(bilinear, p * 0.5f).xy);\n"
     "    float2 d = (fabs(dBil.x - dNear.x) + fabs(dBil.y - dNear.y) < 3.0f) ? dBil : dNear;\n"
     "    if (s.at == 0.5f) {\n"
     "        float2 from = p - d, to = p + d;\n"
     "        half3 ca = a.sample(bilinear, from).rgb;\n"
     "        half3 cb = b.sample(bilinear, to).rgb;\n"
     "        dest.write(half4(mix(ca, cb, borderWeightB(0.5f, from, to, size)), 1.0h), gid);\n"
     "        return;\n"
     "    }\n"
     "    float2 halfway = p + (1.0f - 2.0f * s.at) * d;\n"
     "    float2 hNear = float2(field.read(uint2(clamp(int2(floor(halfway * 0.5f)), int2(0), int2(end)))).xy);\n"
     "    float2 hBil = float2(field.sample(bilinear, halfway * 0.5f).xy);\n"
     "    d = (fabs(hBil.x - hNear.x) + fabs(hBil.y - hNear.y) < 3.0f) ? hBil : hNear;\n"
     "    float2 from = p - 2.0f * s.at * d, to = p + 2.0f * (1.0f - s.at) * d;\n"
     "    half3 ca = a.sample(bilinear, from).rgb;\n"
     "    half3 cb = b.sample(bilinear, to).rgb;\n"
     "    dest.write(half4(mix(ca, cb, borderWeightB(s.at, from, to, size)), 1.0h), gid);\n"
     "}\n"
     "\n"
     "// A fixed chain of dependent arithmetic: its time follows the GPU's clock.\n"
     "kernel void spin(device float *out [[buffer(0)]], constant uint &steps [[buffer(1)]],\n"
     "                 uint tid [[thread_position_in_grid]]) {\n"
     "    float x = float(tid) * 0.001f;\n"
     "    for (uint i = 0; i < steps; i++) x = fma(x, 0.9999f, 0.0001f);\n"
     "    out[tid] = x;\n"
     "}\n"
     "\n"
     "// The check: frames of a picture moved by offset, under a still bar and cross; in the third test a patch of the\n"
     "// picture moves its own way over it (shifted by -patchOffset from where it is in the true frame).\n"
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
    float flat, wideCell, farCost, smoothCap;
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
    int depth;
} SelectParams;
typedef struct {
    float cut;
    int sharp;
    float hold, at;
} ComposeParams;
typedef struct { float h[8], e[3], conf, rot[3], step[3], focal, pad; } DepthCameraParams;
typedef struct { simd_float2 scale; int reversed, upsideDown; } DepthPrepParams;
typedef struct { uint32_t choice, streak, last, decisions, points, given, turned, checks, lo, hi; } DepthWayState;
typedef struct { float px[5], py[5], conf, valid, kx, ky, fov, pad; } CameraModelParams;
typedef struct { simd_int2 offset, barOrigin, barSize, barSource, centre, patchOrigin, patchSize, patchSource, patchOffset; } TestParams;
typedef struct { simd_int2 lo, hi, barOrigin, barSize, centre, patchOrigin, patchSize; int band; } RegionParams;

// Mean luma match cost above which two frames are taken not to show the same scene (compose's cut).
static const float CutCost = 0.12f;
// With hold on, mean luma match cost above which the frame falls back to the later game frame.
static const float HoldCost = 0.026f;
// Extra cost in coarse16 for a motion beyond its own ±64 px reach.
static const float FarCost = 0.010f;
// Select verify threshold for protecting static held items without overwriting moving textures.
static const float VerifyCost = 0.035f;
// The points the camera's motion is fitted on (cameraPoints: a 32 x 24 grid).
enum { CameraPointCount = 32 * 24 };
static const NSUInteger CoarseTile = 8;
static const uint32_t ProbeSteps = 32768;
static const float HoldFrames = 3;

static unsigned fieldCell(FrameGenSetting setting) {
    return setting == FrameGenSettingBalanced || setting == FrameGenSettingPerformance ? 16 : 8;
}

// The stages timed one by one (timeStages): each its own pass, with a timestamp at its start and end.
enum { StageCopy, StageFeatures, StageLight, StageCoarse, StageFine, StageRefine, StageCamera, StageChoose, StageStill,
       StageCompose, Stages };
static NSString *const StageNames[Stages] = {@"copy", @"features", @"light", @"coarse", @"fine", @"refine", @"camera",
                                             @"choose", @"still", @"compose"};
enum { StageSampleCount = 2048 };  // timestamps in flight: two a stage, about 10 stages a frame
typedef struct {
    BOOL on;  // timed (timeStages when the encode started)
    int count;
    uint8_t stage[2 * Stages];
    uint16_t sample[2 * Stages];  // each pass's first timestamp (its last is the next)
} StagePasses;

static void dispatch2D(id<MTLComputeCommandEncoder> encoder, id<MTLComputePipelineState> pipeline, NSUInteger width,
                       NSUInteger height) {
    NSUInteger sx = 8, sy = 8;
    if (width >= 256 && pipeline.maxTotalThreadsPerThreadgroup >= 128) sx = 16;
    while (sx * sy > pipeline.maxTotalThreadsPerThreadgroup && sy > 1) sy /= 2;
    while (sx * sy > pipeline.maxTotalThreadsPerThreadgroup && sx > 1) sx /= 2;
    [encoder setComputePipelineState:pipeline];
    [encoder dispatchThreads:MTLSizeMake(width, height, 1) threadsPerThreadgroup:MTLSizeMake(sx, sy, 1)];
}

@implementation FrameGenerator {
    id<MTLDevice> _device;
    id<MTLComputePipelineState> _featHalf, _featDown, _coarseSearch, _fitCamera, _propagate;
    id<MTLComputePipelineState> _search, _refine, _choose, _compose, _spin, _makeFrame, _measure, _stillCount, _hudCells;
    id<MTLComputePipelineState> _featNorm;  // the lighting pass (nil without it: lightFallback says why)
    id<MTLComputePipelineState> _lightChange, _lightShare;
    id<MTLComputePipelineState> _depthPrep, _cameraPoints, _fitDepthCamera;  // depth (nil without it: depthFallback)
    id<MTLComputePipelineState> _depthVote, _depthWay;
    id<MTLBuffer> _vote, _way;    // depthVote's sums, and DepthWayState: which way up the depth goes with its frame
    uint64_t _wayKey;             // the depth voted on: size, format, reversed, what the host said (0: none yet; a
                                  // reset keeps it)
    unsigned _wayFrames;          // frames since it changed
    uint32_t _wayDecisions;       // DepthWayState decisions said (takeDepthWayNote)
    uint32_t _flatChecks;         // DepthWayState checks when a flat depth was last said (takeDepthFlat)
    BOOL _waySaid;                // takeDepthWayNote said what came of the first votes on this depth
    id<MTLBuffer> _depthCamera, _points;  // DepthCamera, fitted each pair on CameraPoints
    BOOL _cameraFresh;                    // no camera fitted since the last reset: the fit starts from a still one
    unsigned _width, _height;
    id<MTLTexture> _frames[2];
    id<MTLTexture> _feat[2][5];    // RGBA8Unorm (Y, Co, Cg, detail) at 1/2, 1/4, 1/8, 1/16, 1/32, after the lighting pass
    id<MTLTexture> _norm[2][5];    // with the lighting pass: the features as built, before it (the totals, still pixels)
    id<MTLTexture> _change;        // R16Float at 1/32: how much the light changed between the pair (lightChange)
    id<MTLTexture> _lit;           // RG16Float 1x1: how much the lighting pass applies to the pair, and the mean gain
    id<MTLTexture> _depth[2];      // R16Float: each frame's depth, as ln of the camera's depth (depthPrep)
    BOOL _hasDepth[2];             // the frame came with its depth
    id<MTLTexture> _noDepth;       // R16Float 1x1, bound in its place
    unsigned _pairs, _mixed;       // frames copied, and the count at which _feat was last mixed for its pair
    id<MTLTexture> _coarse[2];     // RGBA16Float (dx, dy, match, 0) at 1/16, ping-pong for propagate
    id<MTLTexture> _coarse32[2];   // RGBA16Float (dx, dy, match, 0) at 1/32, ping-pong for propagate
    id<MTLTexture> _mid;           // RG16Float at 1/8 (16x16 cells)
    id<MTLTexture> _fields[3];     // RG16Float at _cell size; one holds previous frame's motion
    unsigned _cell;
    id<MTLTexture> _selected;      // RG16Float per 2x2 pixels
    id<MTLTexture> _held[2];       // R16Float per 2x2 pixels, frames unchanged
    id<MTLTexture> _around[2];     // R16Float per 2x2 pixels: _held spread over the blocks around (stillCount)
    id<MTLTexture> _hud[2];        // R16Float per 2x2 pixels: pairs running an edge of a HUD's see-through layer held
    id<MTLTexture> _hudCell;       // R16Float per 16x16 pixels: the most of _hud's (hudCells)
    id<MTLTexture> _still[2];      // R16Float per pixel, frames unchanged (stillCount)
    id<MTLTexture> _output;
    id<MTLBuffer> _camera;         // fitted 5-param perspective CameraModel
    id<MTLBuffer> _cameraZero;     // zeroed CameraModel (conf = 0)
    id<MTLBuffer> _probeOut;
    int _latest;
    int _count;
    int _past;
    int _final;
    int _coarseOut;
    int _scratch[2];
    int _heldIndex;
    BOOL _heldValid;
    BOOL _featDirty[2];
    id<MTLBuffer> _totals[4];
    unsigned _totalsIndex, _encodes;
    // Stage timing (timeStages): the timestamps, the next free pair, and each stage's GPU ticks and passes added up as
    // their command buffers complete (any thread), with the searches they came from; ticks are turned into time with
    // the host's and the GPU's clocks sampled at least half a second apart.
    id<MTLCounterSampleBuffer> _stageSamples;
    NSString *_stageUnavailable;
    BOOL _stageUnavailableSaid;
    NSUInteger _stageNext;
    _Atomic uint64_t _stageTicks[Stages], _stagePasses[Stages], _stageSearches, _stageRefused;
    _Atomic BOOL _timeStages;
    double _stageHost, _stageSecondsPerTick;
    MTLTimestamp _stageTick;
}

// A pipeline for each name in `library`, nil (with the reason) when one does not build.
static NSArray<id<MTLComputePipelineState>> *pipelines(id<MTLDevice> device, id<MTLLibrary> library,
                                                       NSArray<NSString *> *names, NSString **why) {
    NSMutableArray<id<MTLComputePipelineState>> *states = [NSMutableArray array];
    for (NSString *name in names) {
        NSError *failure = nil;
        id<MTLFunction> function = [library newFunctionWithName:name];
        id<MTLComputePipelineState> state = function ? [device newComputePipelineStateWithFunction:function error:&failure] : nil;
        if (!state) {
            *why = [NSString stringWithFormat:@"no pipeline for %@: %@", name, failure.localizedDescription ?: @"no function"];
            return nil;
        }
        [states addObject:state];
    }
    return states;
}

+ (instancetype)generatorWithDevice:(id<MTLDevice>)device error:(NSString **)error {
    // With the lighting pass (FG_LIGHT) and depth (FG_DEPTH); if that does not build on this device, without depth,
    // then without either: frame generation as before, with the reasons in depthFallback and lightFallback.
    NSError *failure = nil;
    NSString *lightFallback = nil, *depthFallback = nil;
    id<MTLLibrary> library = nil;
    NSArray<id<MTLComputePipelineState>> *light = nil, *depth = nil;
    if (device) {
        MTLCompileOptions *options = [MTLCompileOptions new];
        const int variants[3][2] = {{1, 1}, {1, 0}, {0, 0}};
        for (int v = 0; v < 3 && !library; v++) {
            options.preprocessorMacros = @{@"FG_LIGHT": @(variants[v][0]), @"FG_DEPTH": @(variants[v][1])};
            failure = nil;
            library = [device newLibraryWithSource:FrameGenSource options:options error:&failure];
            NSString *why = library ? nil : failure.localizedDescription ?: @"the source did not compile";
            if (library && variants[v][0]) {
                light = pipelines(device, library, @[@"featNorm", @"lightChange", @"lightShare"], &why);
                if (light && light[2].maxTotalThreadsPerThreadgroup < 32) light = nil, why = @"lightShare: no SIMD group";
            }
            if (library && !why && variants[v][1])
                depth = pipelines(device, library, @[@"depthPrep", @"fitDepthCamera", @"cameraPoints", @"depthVote", @"depthWay"], &why);
            if (depth && depth[1].maxTotalThreadsPerThreadgroup < 32) depth = nil, why = @"fitDepthCamera: no SIMD group";
            if (why) {
                library = nil, light = depth = nil;
                if (variants[v][1]) depthFallback = why;
                else lightFallback = why;
            }
        }
    }
    if (!library) {
        if (error) *error = [@"the shaders did not compile: " stringByAppendingString:failure.localizedDescription ?: @"no device"];
        return nil;
    }
    NSArray<NSString *> *names = @[@"featHalf", @"featDown", @"coarse", @"fitCamera", @"propagate",
                                   @"search", @"refine", @"choose", @"compose", @"spin", @"makeFrame", @"measure",
                                   @"stillCount", @"hudCells"];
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
    if (states[2].maxTotalThreadsPerThreadgroup < CoarseTile * CoarseTile ||
        states[3].maxTotalThreadsPerThreadgroup < 64) {
        if (error) *error = @"coarse/fitCamera threadgroup limit too small";
        return nil;
    }
    FrameGenerator *generator = [self new];
    generator->_device = device;
    generator->_featHalf = states[0];
    generator->_featDown = states[1];
    generator->_coarseSearch = states[2];
    generator->_fitCamera = states[3];
    generator->_propagate = states[4];
    generator->_search = states[5];
    generator->_refine = states[6];
    generator->_choose = states[7];
    generator->_compose = states[8];
    generator->_spin = states[9];
    generator->_makeFrame = states[10];
    generator->_measure = states[11];
    generator->_stillCount = states[12];
    generator->_hudCells = states[13];
    generator->_featNorm = light[0];
    generator->_lightChange = light[1];
    generator->_lightShare = light[2];
    generator->_depthPrep = depth[0];
    generator->_fitDepthCamera = depth[1];
    generator->_cameraPoints = depth[2];
    generator->_depthVote = depth[3];
    generator->_depthWay = depth[4];
    generator->_lightFallback = [lightFallback copy];
    generator->_depthFallback = [depthFallback copy];
    for (int i = 0; i < 4; i++) {
        generator->_totals[i] = [device newBufferWithLength:FrameGenTotalsBytes options:MTLResourceStorageModeShared];
        if (!generator->_totals[i]) {
            if (error) *error = @"no memory for the totals";
            return nil;
        }
        memset(generator->_totals[i].contents, 0, FrameGenTotalsBytes);
    }
    generator->_camera = [device newBufferWithLength:sizeof(CameraModelParams) options:MTLResourceStorageModeShared];
    generator->_cameraZero = [device newBufferWithLength:sizeof(CameraModelParams) options:MTLResourceStorageModeShared];
    generator->_probeOut = [device newBufferWithLength:32 * sizeof(float) options:MTLResourceStorageModePrivate];
    generator->_depthCamera = [device newBufferWithLength:sizeof(DepthCameraParams) options:MTLResourceStorageModePrivate];
    generator->_points = [device newBufferWithLength:CameraPointCount * 6 * sizeof(float) options:MTLResourceStorageModePrivate];
    generator->_vote = [device newBufferWithLength:8 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    generator->_way = [device newBufferWithLength:sizeof(DepthWayState) options:MTLResourceStorageModeShared];
    if (!generator->_camera || !generator->_cameraZero || !generator->_probeOut || !generator->_depthCamera ||
        !generator->_points || !generator->_vote || !generator->_way) {
        if (error) *error = @"no memory for generator buffers";
        return nil;
    }
    memset(generator->_cameraZero.contents, 0, sizeof(CameraModelParams));
    memset(generator->_camera.contents, 0, sizeof(CameraModelParams));
    memset(generator->_vote.contents, 0, 8 * sizeof(uint32_t));
    ((uint32_t *)generator->_vote.contents)[3] = 0xffffffffu;  // the least depth seen: none yet
    memset(generator->_way.contents, 0, sizeof(DepthWayState));
    generator->_wide = YES;
    generator->_hold = YES;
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
            _feat[slot][level] = [self texture:MTLPixelFormatRGBA8Unorm width:w height:h usage:rw];
            ok &= _feat[slot][level] != nil;
            _norm[slot][level] = _featNorm ? [self texture:MTLPixelFormatRGBA8Unorm width:w height:h usage:rw] : nil;
            ok &= !_featNorm || _norm[slot][level] != nil;
        }
        _held[slot] = [self texture:MTLPixelFormatR16Float width:(width + 1) / 2 height:(height + 1) / 2 usage:rw];
        _around[slot] = [self texture:MTLPixelFormatR16Float width:(width + 1) / 2 height:(height + 1) / 2 usage:rw];
        _hud[slot] = [self texture:MTLPixelFormatR16Float width:(width + 1) / 2 height:(height + 1) / 2 usage:rw];
        ok &= _hud[slot] != nil;
        _still[slot] = [self texture:MTLPixelFormatR16Float width:width height:height usage:rw];
        ok &= _held[slot] != nil && _around[slot] != nil && _still[slot] != nil;
    }
    NSUInteger cw = (width + 15) / 16, ch = (height + 15) / 16;
    for (int i = 0; i < 2; i++) {
        _coarse[i] = [self texture:MTLPixelFormatRGBA16Float width:cw height:ch usage:rw];
        _coarse32[i] = [self texture:MTLPixelFormatRGBA16Float width:_feat[0][4].width height:_feat[0][4].height usage:rw];
        ok &= _coarse[i] && _coarse32[i];
    }
    _mid = [self texture:MTLPixelFormatRG16Float width:cw height:ch usage:rw];
    _change = _featNorm ? [self texture:MTLPixelFormatR16Float width:_feat[0][4].width height:_feat[0][4].height usage:rw] : nil;
    _lit = _featNorm ? [self texture:MTLPixelFormatRG16Float width:1 height:1 usage:rw] : nil;
    for (int slot = 0; slot < 2; slot++) {
        _depth[slot] = _depthPrep ? [self texture:MTLPixelFormatR16Float width:width height:height usage:rw] : nil;
        _hasDepth[slot] = NO;
        ok &= !_depthPrep || _depth[slot] != nil;
    }
    _noDepth = _depthPrep ? [self texture:MTLPixelFormatR16Float width:1 height:1 usage:rw] : nil;
    ok &= !_depthPrep || _noDepth != nil;
    ok &= !_featNorm || (_change && _lit);
    ok &= [self allocateFieldsWidth:width height:height];
    _selected = [self texture:MTLPixelFormatRG16Float width:(width + 1) / 2 height:(height + 1) / 2 usage:rw];
    _hudCell = [self texture:MTLPixelFormatR16Float width:((width + 1) / 2 + 3) / 4 height:((height + 1) / 2 + 3) / 4 usage:rw];
    ok &= _hudCell != nil;
    _output = [self texture:MTLPixelFormatBGRA8Unorm width:width height:height usage:rw];
    ok &= _mid && _selected && _output;
    if (ok) {
        _width = width;
        _height = height;
    }
    return ok;
}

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

- (void)setSetting:(FrameGenSetting)setting {
    _setting = setting;
    if (_width && fieldCell(setting) != _cell && ![self allocateFieldsWidth:_width height:_height]) {
        [self reset];
        _width = _height = 0;
    }
}

- (void)reset {
    _count = 0;
    _cameraFresh = YES;
    _past = -1;
    _heldValid = NO;
    _featDirty[0] = _featDirty[1] = NO;
}

- (BOOL)ready { return _count >= 2; }

- (BOOL)timeStages { return atomic_load(&_timeStages); }

- (void)setTimeStages:(BOOL)on {
    if (on && !_stageSamples && !_stageUnavailable) {
        @try {
            if (![_device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
                _stageUnavailable = @"this GPU samples no timestamps at stage boundaries";
            } else {
                id<MTLCounterSet> set = nil;
                for (id<MTLCounterSet> each in _device.counterSets)
                    if ([each.name isEqualToString:MTLCommonCounterSetTimestamp]) set = each;
                MTLCounterSampleBufferDescriptor *d = [MTLCounterSampleBufferDescriptor new];
                d.counterSet = set;
                d.storageMode = MTLStorageModeShared;
                d.sampleCount = StageSampleCount;
                d.label = @"frame generation stages";
                NSError *error = nil;
                _stageSamples = set ? [_device newCounterSampleBufferWithDescriptor:d error:&error] : nil;
                if (!_stageSamples)
                    _stageUnavailable = set ? [@"no sample buffer: " stringByAppendingString:error.localizedDescription ?: @"?"]
                                            : @"this GPU has no timestamp counters";
            }
        } @catch (NSException *exception) {
            _stageSamples = nil;
            _stageUnavailable = [@"the sample buffer failed: " stringByAppendingString:exception.reason ?: exception.name];
        }
        if (_stageSamples) [self calibrateStages];
    }
    atomic_store(&_timeStages, on && _stageSamples != nil);
}

// A pair of the host's and the GPU's clocks, at least half a second after the last: the GPU's ticks a second.
- (void)calibrateStages {
    MTLTimestamp cpu = 0, gpu = 0;
    double host = CACurrentMediaTime();
    [_device sampleTimestamps:&cpu gpuTimestamp:&gpu];
    if (_stageTick && gpu > _stageTick && host > _stageHost + 0.5)
        _stageSecondsPerTick = (host - _stageHost) / (double)(gpu - _stageTick);
    if (!_stageTick || host > _stageHost + 0.5) _stageHost = host, _stageTick = gpu;
}

// The compute pass for `stage`: when timed, a pass of its own with a timestamp at its start and end (noted in
// `passes`), else the one pass all the stages share (`current`, or a new one).
- (id<MTLComputeCommandEncoder>)passFor:(int)stage after:(id<MTLComputeCommandEncoder>)current
                                     in:(id<MTLCommandBuffer>)buffer passes:(StagePasses *)passes {
    if (!passes->on || passes->count >= 2 * Stages) return current ?: [buffer computeCommandEncoder];
    [current endEncoding];
    NSUInteger first = _stageNext;
    _stageNext = (_stageNext + 2) % StageSampleCount;
    MTLComputePassDescriptor *d = [MTLComputePassDescriptor computePassDescriptor];
    d.sampleBufferAttachments[0].sampleBuffer = _stageSamples;
    d.sampleBufferAttachments[0].startOfEncoderSampleIndex = first;
    d.sampleBufferAttachments[0].endOfEncoderSampleIndex = first + 1;
    id<MTLComputeCommandEncoder> encoder = [buffer computeCommandEncoderWithDescriptor:d];
    if (!encoder) return [buffer computeCommandEncoder];
    passes->stage[passes->count] = (uint8_t)stage;
    passes->sample[passes->count] = (uint16_t)first;
    passes->count++;
    return encoder;
}

// The timed passes' GPU ticks, added up once `buffer` has completed (`search`: it searched a pair). A pass whose
// timestamps are missing, reversed or longer than its command buffer is left out (and counted).
- (void)settlePasses:(StagePasses)passes search:(BOOL)search in:(id<MTLCommandBuffer>)buffer {
    if (!passes.count) return;
    id<MTLCounterSampleBuffer> samples = _stageSamples;
    __weak FrameGenerator *weak = self;
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
        FrameGenerator *me = weak;
        if (!me || done.status != MTLCommandBufferStatusCompleted) return;
        double spt = me->_stageSecondsPerTick, span = done.GPUEndTime - done.GPUStartTime;
        for (int i = 0; i < passes.count; i++) {
            NSData *data = [samples resolveCounterRange:NSMakeRange(passes.sample[i], 2)];
            const MTLCounterResultTimestamp *r = data.bytes;
            BOOL good = data.length >= 2 * sizeof(MTLCounterResultTimestamp) && r[0].timestamp && r[1].timestamp &&
                        r[0].timestamp != MTLCounterErrorValue && r[1].timestamp != MTLCounterErrorValue &&
                        r[1].timestamp >= r[0].timestamp &&
                        (spt <= 0 || (r[1].timestamp - r[0].timestamp) * spt <= span + 0.002);
            if (!good) {
                atomic_fetch_add(&me->_stageRefused, 1);
                continue;
            }
            atomic_fetch_add(&me->_stageTicks[passes.stage[i]], r[1].timestamp - r[0].timestamp);
            atomic_fetch_add(&me->_stagePasses[passes.stage[i]], 1);
        }
        if (search) atomic_fetch_add(&me->_stageSearches, 1);
    }];
}

- (nullable NSString *)takeStageTimes {
    if (_stageUnavailable) {
        if (_stageUnavailableSaid) return nil;
        _stageUnavailableSaid = YES;
        return [@"frame generation's stages not timed: " stringByAppendingString:_stageUnavailable];
    }
    if (!_stageSamples) return nil;
    [self calibrateStages];
    uint64_t searches = atomic_exchange(&_stageSearches, 0), refused = atomic_exchange(&_stageRefused, 0);
    uint64_t ticks[Stages], passes[Stages];
    for (int i = 0; i < Stages; i++) ticks[i] = atomic_exchange(&_stageTicks[i], 0), passes[i] = atomic_exchange(&_stagePasses[i], 0);
    if (!searches || _stageSecondsPerTick <= 0) return nil;
    NSMutableString *line = [NSMutableString stringWithString:@"frame generation's GPU time by stage, ms a pair searched:"];
    double sum = 0;
    for (int i = 0; i < Stages; i++) {
        if (!passes[i]) continue;
        double ms = (double)ticks[i] * _stageSecondsPerTick * 1e3 / (double)searches;
        sum += ms;
        [line appendFormat:@" %@ %.3f", StageNames[i], ms];
        if (i == StageCompose) [line appendFormat:@" (%.1f a pair)", (double)passes[i] / (double)searches];
        [line appendString:@","];
    }
    [line appendFormat:@" in all %.2f (%llu pairs timed%@)", sum, searches,
                       refused ? [NSString stringWithFormat:@", %llu passes left out", refused] : @""];
    return line;
}
- (id<MTLTexture>)latest { return _count ? _frames[_latest] : nil; }
- (id<MTLTexture>)previous { return _count >= 2 ? _frames[_latest ^ 1] : nil; }
- (id<MTLTexture>)output { return _output; }

// The features as built, into _feat, or with the lighting pass into _norm (raw:level:): the pass, which depends on the
// pair, then mixes them into _feat (encodeLightFor:and:with:).
- (void)encodeFeaturesForSlot:(int)slot with:(id<MTLComputeCommandEncoder>)encoder {
    id<MTLTexture> __strong *built = _featNorm ? _norm[slot] : _feat[slot];
    [encoder setTexture:_frames[slot] atIndex:0];
    [encoder setTexture:built[0] atIndex:1];
    dispatch2D(encoder, _featHalf, built[0].width, built[0].height);
    for (int level = 1; level < 5; level++) {
        [encoder setTexture:built[level - 1] atIndex:0];
        [encoder setTexture:built[level] atIndex:1];
        dispatch2D(encoder, _featDown, built[level].width, built[level].height);
    }
    _featDirty[slot] = NO;
}

// The lighting pass for the pair a, b, in proportion to the share of the picture the light changed in (lightChange,
// lightShare): each level of both set against the mean luminance of the level two coarser, or the features as built.
// Once a pair.
- (void)encodeLightFor:(int)a and:(int)b with:(id<MTLComputeCommandEncoder>)encoder {
    [encoder setTexture:_norm[a][4] atIndex:0];
    [encoder setTexture:_norm[b][4] atIndex:1];
    [encoder setTexture:_change atIndex:2];
    dispatch2D(encoder, _lightChange, _change.width, _change.height);
    [encoder setTexture:_change atIndex:0];
    [encoder setTexture:_lit atIndex:1];
    [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:0];
    [encoder setComputePipelineState:_lightShare];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    for (int k = 0; k < 2; k++) {
        int slot = k ? b : a;
        for (int level = 0; level < 5; level++) {
            [encoder setTexture:_norm[slot][level] atIndex:0];
            [encoder setTexture:_norm[slot][MIN(level + 2, 4)] atIndex:1];
            [encoder setTexture:_feat[slot][level] atIndex:2];
            [encoder setTexture:_lit atIndex:3];
            dispatch2D(encoder, _featNorm, _feat[slot][level].width, _feat[slot][level].height);
        }
    }
    _mixed = _pairs;
}

// The features as built, before the lighting pass: the match totals (cut and hold) and the pixels that did not change
// are judged in them, as without the pass.
- (id<MTLTexture>)raw:(int)slot level:(int)level {
    return _featNorm ? _norm[slot][level] : _feat[slot][level];
}

- (BOOL)copyFrame:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height in:(id<MTLCommandBuffer>)buffer {
    return [self copyFrame:texture width:width height:height depth:nil reversed:NO upsideDown:NO in:buffer];
}

- (BOOL)copyFrame:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height depth:(id<MTLTexture>)depth
         reversed:(BOOL)reversed upsideDown:(BOOL)upsideDown in:(id<MTLCommandBuffer>)buffer {
    if (width != _width || height != _height) {
        [self reset];
        if (![self allocateWidth:width height:height]) return NO;
    }
    int slot = _latest ^ 1;
    StagePasses passes = {atomic_load(&_timeStages) && _stageSamples != nil};
    id<MTLBlitCommandEncoder> blit = nil;
    if (passes.on) {
        NSUInteger first = _stageNext;
        MTLBlitPassDescriptor *d = [MTLBlitPassDescriptor blitPassDescriptor];
        d.sampleBufferAttachments[0].sampleBuffer = _stageSamples;
        d.sampleBufferAttachments[0].startOfEncoderSampleIndex = first;
        d.sampleBufferAttachments[0].endOfEncoderSampleIndex = first + 1;
        blit = [buffer blitCommandEncoderWithDescriptor:d];
        if (blit) {
            _stageNext = (_stageNext + 2) % StageSampleCount;
            passes.stage[0] = StageCopy, passes.sample[0] = (uint16_t)first, passes.count = 1;
        }
    }
    if (!blit) blit = [buffer blitCommandEncoder];
    if (!blit) return NO;
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(width, height, 1) toTexture:_frames[slot] destinationSlice:0
         destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    _hasDepth[slot] = NO;
    id<MTLComputeCommandEncoder> encoder = depth && _depthPrep ? [self passFor:StageCopy after:nil in:buffer passes:&passes] : nil;
    if (encoder) {
        // The depth buffer covers the frame: each frame pixel takes the depth pixel at the same place, upside down
        // when the depth goes the other way up: as the host said until the depth itself tells (depthVote, depthWay),
        // on the first 4 frames of a depth, then every 15th while it has not told (a menu, a load, a corridor), every
        // 120th once it has. A reset keeps what it told: the same depth comes back the same way up.
        DepthPrepParams p = {{(float)depth.width / width, (float)depth.height / height}, reversed, upsideDown};
        uint64_t key = (uint64_t)depth.width | (uint64_t)depth.height << 16 | (uint64_t)depth.pixelFormat << 32 |
                       (uint64_t)(reversed ? 1 : 0) << 48 | (uint64_t)(upsideDown ? 1 : 0) << 49 | 1ull << 50;
        BOOL fresh = key != _wayKey;
        if (fresh) _wayKey = key, _wayFrames = 0, _waySaid = NO;
        BOOL told = ((const DepthWayState *)_way.contents)->choice != 0;  // as the last finished frame left it
        if (_wayFrames < 4 || _wayFrames % (told ? 120 : 15) == 0)
            [self encodeDepthWay:depth slot:slot params:&p fresh:fresh with:encoder];
        _wayFrames++;
        // A depth all one value holds no scene (an empty copy, or one cleared after the scene): left out, as the last
        // vote saw it (one frame late), until a vote sees one that is not.
        BOOL flat = depthIsFlat(*(const DepthWayState *)_way.contents);
        if (!flat) {
            [encoder setTexture:depth atIndex:0];
            [encoder setTexture:_depth[slot] atIndex:1];
            [encoder setBytes:&p length:sizeof(p) atIndex:0];
            [encoder setBuffer:_way offset:0 atIndex:1];
            dispatch2D(encoder, _depthPrep, width, height);
        }
        [encoder endEncoding];
        _hasDepth[slot] = !flat;
    }
    [self settlePasses:passes search:NO in:buffer];
    _featDirty[slot] = YES;
    _pairs++;
    _latest = slot;
    _count = MIN(_count + 1, 2);
    return YES;
}

// The vote on which way up `depth` goes with the frame in `slot`, and its verdict (depthWay).
- (void)encodeDepthWay:(id<MTLTexture>)depth slot:(int)slot params:(const DepthPrepParams *)p fresh:(BOOL)fresh
                  with:(id<MTLComputeCommandEncoder>)encoder {
    int f = fresh;
    [encoder setTexture:depth atIndex:0];
    [encoder setTexture:_frames[slot] atIndex:1];
    [encoder setBytes:p length:sizeof(*p) atIndex:0];
    [encoder setBuffer:_vote offset:0 atIndex:1];
    dispatch2D(encoder, _depthVote, (_width + 3) / 4, (_height + 3) / 4);
    [encoder setBuffer:_vote offset:0 atIndex:0];
    [encoder setBuffer:_way offset:0 atIndex:1];
    [encoder setBytes:&f length:sizeof(f) atIndex:2];
    [encoder setComputePipelineState:_depthWay];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
}

// The depth values the last vote saw: "depth from 0.1234 to 0.9876", or none.
static NSString *depthRange(DepthWayState w) {
    if (w.lo > w.hi) return @"no depth value between 0 and 1";
    float lo, hi;
    memcpy(&lo, &w.lo, sizeof(lo));
    memcpy(&hi, &w.hi, sizeof(hi));
    return [NSString stringWithFormat:@"depth from %.4f to %.4f", lo, hi];
}

// Whether the depth the last vote saw is all one value (or none in range): no scene in it, an empty copy or one
// cleared after the scene was drawn.
static BOOL depthIsFlat(DepthWayState w) {
    if (w.lo > w.hi) return w.checks > 0;
    float lo, hi;
    memcpy(&lo, &w.lo, sizeof(lo));
    memcpy(&hi, &w.hi, sizeof(hi));
    return hi - lo < 1e-5f;
}

- (BOOL)takeDepthFlat {
    if (!_depthPrep || !_wayKey) return NO;
    DepthWayState w = *(const DepthWayState *)_way.contents;
    if (w.checks == _flatChecks || !depthIsFlat(w)) return NO;
    _flatChecks = w.checks;
    return YES;
}

- (NSString *)takeDepthWayNote {
    if (!_depthPrep || !_wayKey) return nil;
    DepthWayState w = *(const DepthWayState *)_way.contents;  // as the last finished frame left it
    BOOL said = (_wayKey >> 49 & 1) != 0;
    NSString *const ways[2] = {@"the right way up", @"upside down"};
    if (w.decisions != _wayDecisions && w.choice) {
        _wayDecisions = w.decisions;
        _waySaid = YES;
        BOOL down = w.choice == 2;
        return [NSString stringWithFormat:@"PINGUIN screen: the game's depth read %@%@: its outlines fall on the picture's "
                                          @"edges %.1f times as strongly that way as the other (%u outline points, %@)",
                                          ways[down], down == said ? @", as the host said" : @", not as the host said",
                                          (down ? w.turned : w.given) / MAX(1.0, (double)(down ? w.given : w.turned)),
                                          w.points, depthRange(w)];
    }
    if (!_waySaid && _wayFrames >= 8 && w.checks >= 4 && !w.choice) {
        _waySaid = YES;
        return [NSString stringWithFormat:@"PINGUIN screen: the game's depth read %@ as the host said: its outlines do not "
                                          @"tell which way up (%.2f, %u outline points, %@)", ways[said],
                                          w.turned / MAX(1.0, (double)w.given), w.points, depthRange(w)];
    }
    return nil;
}

- (BOOL)addFrame:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height in:(id<MTLCommandBuffer>)buffer {
    return [self addFrame:texture width:width height:height depth:nil in:buffer];
}

- (BOOL)addFrame:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height depth:(id<MTLTexture>)depth
              in:(id<MTLCommandBuffer>)buffer {
    if (![self copyFrame:texture width:width height:height depth:depth reversed:NO upsideDown:NO in:buffer]) return NO;
    id<MTLComputeCommandEncoder> encoder = [buffer computeCommandEncoder];
    if (!encoder) {
        [self reset];
        return NO;
    }
    [self encodeFeaturesForSlot:_latest with:encoder];
    [encoder endEncoding];
    return YES;
}

- (id<MTLBuffer>)lastTotals { return _totals[_totalsIndex]; }

static SearchParams levelParams(int level, float cell, float priorCell, float pastCell) {
    BOOL coarsest = level >= 3;
    SearchParams p = {0};
    p.scale = 1.0f / (float)(2 << level);
    p.cell = cell;
    p.priorCell = priorCell;
    p.pastCell = pastCell;
    p.window = coarsest ? 2 : 1;  // full 5x5 on coarse, 13-tap sparse on fine
    p.smooth = coarsest ? 0.0001f : 0.002f;
    p.still = 0.002f;
    p.refine = coarsest ? 0 : 1;
    p.smoothCap = coarsest ? 14.0f : 12.0f;
    return p;
}

- (id<MTLTexture>)encode:(FrameGenStage)stages in:(id<MTLCommandBuffer>)buffer {
    return [self encode:stages at:0.5f in:buffer];
}

- (id<MTLTexture>)encode:(FrameGenStage)stages at:(float)at in:(id<MTLCommandBuffer>)buffer {
    if (!self.ready) return nil;
    int a = _latest ^ 1, b = _latest;
    BOOL sharp = _setting != FrameGenSetting199;
    BOOL perf = _setting == FrameGenSettingPerformance;
    float flat = _setting == FrameGenSettingQuality ? 0.22f : (_setting == FrameGenSettingBalanced ? 0.18f : (perf ? 0.14f : 0.0f));
    float verify = sharp ? VerifyCost : 0.0f;
    int propPasses32 = 2;
    int propPasses16 = perf ? 1 : 2;
    float cell = (float)_cell;
    // One pass for all the stages, or with stage timing one each (passFor:).
    StagePasses passes = {atomic_load(&_timeStages) && _stageSamples != nil};
    id<MTLComputeCommandEncoder> encoder = passes.on ? nil : [buffer computeCommandEncoder];
    if (!passes.on && !encoder) return nil;
    if (stages & FrameGenCoarse) {
        _totalsIndex = _encodes++ % 4;
        uint32_t *t = _totals[_totalsIndex].contents;
        memset(t, 0, FrameGenTotalsBytes);
        t[4] = (uint32_t)(_coarse[0].width * _coarse[0].height);
        t[5] = _hold;
    }
    if (_featDirty[a] || _featDirty[b]) encoder = [self passFor:StageFeatures after:encoder in:buffer passes:&passes];
    if (_featDirty[a]) [self encodeFeaturesForSlot:a with:encoder];
    if (_featDirty[b]) [self encodeFeaturesForSlot:b with:encoder];
    if (_featNorm && _mixed != _pairs) {
        encoder = [self passFor:StageLight after:encoder in:buffer passes:&passes];
        [self encodeLightFor:a and:b with:encoder];
    }
    id<MTLTexture> past = _past >= 0 ? _fields[_past] : _selected;

    if (stages & FrameGenCoarse) {
        encoder = [self passFor:StageCoarse after:encoder in:buffer passes:&passes];
        int n = 0;
        for (int i = 0; i < 3 && n < 2; i++)
            if (i != _past) _scratch[n++] = i;

        int c32Idx = 0;
        if (_wide) {
            SearchParams w = levelParams(4, 32, 32, cell);
            w.temporal = _past >= 0;
            w.flat = flat;
            [encoder setTexture:_feat[a][4] atIndex:0];
            [encoder setTexture:_feat[b][4] atIndex:1];
            [encoder setTexture:_coarse[0] atIndex:2];
            [encoder setTexture:past atIndex:3];
            [encoder setTexture:_coarse32[0] atIndex:4];
            [encoder setBytes:&w length:sizeof(w) atIndex:0];
            [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:1];
            [encoder setBuffer:_cameraZero offset:0 atIndex:2];
            [encoder setComputePipelineState:_coarseSearch];
            [encoder dispatchThreadgroups:MTLSizeMake((_coarse32[0].width + CoarseTile - 1) / CoarseTile,
                                                      (_coarse32[0].height + CoarseTile - 1) / CoarseTile, 1)
                    threadsPerThreadgroup:MTLSizeMake(CoarseTile, CoarseTile, 1)];

            // Fit 5-param perspective camera model to coarse32.
            [encoder setTexture:_coarse32[0] atIndex:0];
            [encoder setTexture:_feat[a][4] atIndex:1];
            [encoder setBuffer:_camera offset:0 atIndex:0];
            int both = 2;
            [encoder setBytes:&both length:sizeof(both) atIndex:1];
            [encoder setComputePipelineState:_fitCamera];
            [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];

            // Spatial propagation on 1/32 grid (kills false periodic islands & fills OOB borders).
            SearchParams pw = levelParams(4, 32, 32, cell);
            pw.window = 1;  // 13-tap sparse
            pw.smooth = 0.0018f;
            pw.smoothCap = 14.0f;
            pw.flat = flat;
            for (int pass = 0; pass < propPasses32; pass++) {
                int dst = c32Idx ^ 1;
                [encoder setTexture:_feat[a][4] atIndex:0];
                [encoder setTexture:_feat[b][4] atIndex:1];
                [encoder setTexture:_coarse32[c32Idx] atIndex:2];
                [encoder setTexture:_coarse32[dst] atIndex:3];
                [encoder setBytes:&pw length:sizeof(pw) atIndex:0];
                [encoder setBuffer:_camera offset:0 atIndex:1];
                dispatch2D(encoder, _propagate, _coarse32[dst].width, _coarse32[dst].height);
                c32Idx = dst;
            }
        }

        SearchParams p = levelParams(3, 16, 16, cell);
        p.temporal = _past >= 0;
        p.flat = flat;
        p.stats = 1;
        p.wideCell = _wide ? 32 : 0;
        p.farCost = FarCost;
        [encoder setTexture:_feat[a][3] atIndex:0];
        [encoder setTexture:_feat[b][3] atIndex:1];
        [encoder setTexture:_coarse32[c32Idx] atIndex:2];
        [encoder setTexture:past atIndex:3];
        [encoder setTexture:_coarse[0] atIndex:4];
        [encoder setBytes:&p length:sizeof(p) atIndex:0];
        [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:1];
        [encoder setBuffer:_wide ? _camera : _cameraZero offset:0 atIndex:2];
        [encoder setComputePipelineState:_coarseSearch];
        [encoder dispatchThreadgroups:MTLSizeMake((_coarse[0].width + CoarseTile - 1) / CoarseTile,
                                                  (_coarse[0].height + CoarseTile - 1) / CoarseTile, 1)
                threadsPerThreadgroup:MTLSizeMake(CoarseTile, CoarseTile, 1)];

        // Refit camera model cleanly on 1/16 grid, then run spatial propagation.
        [encoder setTexture:_coarse[0] atIndex:0];
        [encoder setTexture:_feat[a][3] atIndex:1];
        [encoder setBuffer:_camera offset:0 atIndex:0];
        int both = 2;
        [encoder setBytes:&both length:sizeof(both) atIndex:1];
        [encoder setComputePipelineState:_fitCamera];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];

        int c16Idx = 0;
        SearchParams p16 = levelParams(3, 16, 16, cell);
        p16.window = 0;  // fast 9-tap 3x3
        p16.smooth = 0.0018f;
        p16.smoothCap = 14.0f;
        p16.flat = flat;
        for (int pass = 0; pass < propPasses16; pass++) {
            int dst = c16Idx ^ 1;
            [encoder setTexture:_feat[a][3] atIndex:0];
            [encoder setTexture:_feat[b][3] atIndex:1];
            [encoder setTexture:_coarse[c16Idx] atIndex:2];
            [encoder setTexture:_coarse[dst] atIndex:3];
            [encoder setBytes:&p16 length:sizeof(p16) atIndex:0];
            [encoder setBuffer:_camera offset:0 atIndex:1];
            dispatch2D(encoder, _propagate, _coarse[dst].width, _coarse[dst].height);
            c16Idx = dst;
        }
        _coarseOut = c16Idx;
    }

    if (stages & FrameGenFine) {
        encoder = [self passFor:StageFine after:encoder in:buffer passes:&passes];
        id<MTLTexture> prior = _coarse[_coarseOut];
        float priorCell = 16;
        for (int i = 0; i < 2; i++) {
            int level = 2 - i;
            BOOL wideCell = sharp && i == 0;
            SearchParams p = levelParams(level, wideCell ? 16 : cell, priorCell, cell);
            p.window = perf ? 0 : 1;  // 9-tap 3x3 for performance, 13-tap sparse for balanced/quality
            p.temporal = _past >= 0;
            p.stats = !sharp && i == 1;
            p.flat = flat;
            id<MTLTexture> dest = wideCell ? _mid : _fields[_scratch[sharp ? 0 : i]];
            [encoder setTexture:_feat[a][level] atIndex:0];
            [encoder setTexture:_feat[b][level] atIndex:1];
            [encoder setTexture:prior atIndex:2];
            [encoder setTexture:past atIndex:3];
            [encoder setTexture:dest atIndex:4];
            [encoder setTexture:[self raw:a level:level] atIndex:5];
            [encoder setTexture:[self raw:b level:level] atIndex:6];
            [encoder setTexture:_lit atIndex:7];
            [encoder setBytes:&p length:sizeof(p) atIndex:0];
            [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:1];
            [encoder setBuffer:_camera offset:0 atIndex:2];
            dispatch2D(encoder, _search, dest.width, dest.height);
            prior = dest;
            priorCell = p.cell;
        }
        _final = sharp ? _scratch[0] : _scratch[1];
        if (!sharp) _past = _final;
    }

    if ((stages & FrameGenRefine) && sharp) {
        encoder = [self passFor:StageRefine after:encoder in:buffer passes:&passes];
        SearchParams p = {0};
        p.scale = 0.5f;
        p.cell = cell;
        p.window = 0;
        p.still = 0.002f;
        p.refine = 0.5f;
        p.stats = 1;
        [encoder setTexture:_feat[a][0] atIndex:0];
        [encoder setTexture:_feat[b][0] atIndex:1];
        [encoder setTexture:_fields[_scratch[0]] atIndex:2];
        [encoder setTexture:_fields[_scratch[1]] atIndex:4];
        [encoder setTexture:[self raw:a level:0] atIndex:5];
        [encoder setTexture:[self raw:b level:0] atIndex:6];
        [encoder setTexture:_lit atIndex:7];
        [encoder setBytes:&p length:sizeof(p) atIndex:0];
        [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:1];
        dispatch2D(encoder, _refine, _fields[_scratch[1]].width, _fields[_scratch[1]].height);
        _final = _scratch[1];
        _past = _final;
    }

    BOOL depth = _depthPrep && _hasDepth[a] && _hasDepth[b];
    if (stages & FrameGenSelect) {
        if (depth) {
            // The camera's motion, from points matched around the final motions and the earlier frame's depth.
            encoder = [self passFor:StageCamera after:encoder in:buffer passes:&passes];
            float cellSize = cell;
            [encoder setTexture:_fields[_final] atIndex:0];
            [encoder setTexture:_feat[a][0] atIndex:1];
            [encoder setTexture:_feat[b][0] atIndex:2];
            [encoder setBuffer:_points offset:0 atIndex:0];
            [encoder setBytes:&cellSize length:sizeof(cellSize) atIndex:1];
            dispatch2D(encoder, _cameraPoints, 32, 24);
            int fresh = _cameraFresh;
            [encoder setBuffer:_points offset:0 atIndex:2];
            [encoder setTexture:_depth[a] atIndex:1];
            [encoder setBuffer:_depthCamera offset:0 atIndex:0];
            [encoder setBytes:&fresh length:sizeof(fresh) atIndex:1];
            [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:3];
            [encoder setComputePipelineState:_fitDepthCamera];
            [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            _cameraFresh = NO;
        }
        encoder = [self passFor:StageChoose after:encoder in:buffer passes:&passes];
        SelectParams p = {cell, 0, 0.002f, sharp, 0.75f, !_heldValid, 0.004f, HoldFrames, flat, verify, depth};
        [encoder setTexture:_feat[a][0] atIndex:0];
        [encoder setTexture:_feat[b][0] atIndex:1];
        [encoder setTexture:_fields[_final] atIndex:2];
        [encoder setTexture:_selected atIndex:3];
        [encoder setTexture:_held[_heldIndex] atIndex:4];
        [encoder setTexture:_held[_heldIndex ^ 1] atIndex:5];
        [encoder setTexture:[self raw:a level:0] atIndex:6];
        [encoder setTexture:[self raw:b level:0] atIndex:7];
        [encoder setTexture:depth ? _depth[a] : _noDepth atIndex:8];
        [encoder setTexture:_around[_heldIndex] atIndex:9];
        [encoder setTexture:_hud[_heldIndex] atIndex:10];
        [encoder setTexture:_hud[_heldIndex ^ 1] atIndex:11];
        [encoder setTexture:_hudCell atIndex:12];
        [encoder setBuffer:_camera offset:0 atIndex:3];
        [encoder setBuffer:_depthCamera offset:0 atIndex:1];
        [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:2];
        [encoder setBytes:&p length:sizeof(p) atIndex:0];
        dispatch2D(encoder, _choose, _selected.width, _selected.height);
        if (sharp) {
            encoder = [self passFor:StageStill after:encoder in:buffer passes:&passes];
            int fresh = !_heldValid;
            [encoder setTexture:_frames[a] atIndex:0];
            [encoder setTexture:_frames[b] atIndex:1];
            [encoder setTexture:_still[_heldIndex] atIndex:2];
            [encoder setTexture:_still[_heldIndex ^ 1] atIndex:3];
            [encoder setTexture:_held[_heldIndex ^ 1] atIndex:4];
            [encoder setTexture:_around[_heldIndex ^ 1] atIndex:5];
            [encoder setBytes:&fresh length:sizeof(fresh) atIndex:0];
            dispatch2D(encoder, _stillCount, _held[0].width, _held[0].height);
            [encoder setTexture:_hud[_heldIndex ^ 1] atIndex:0];
            [encoder setTexture:_hudCell atIndex:1];
            dispatch2D(encoder, _hudCells, _hudCell.width, _hudCell.height);
        }
        if (sharp) {
            _heldIndex ^= 1;
            _heldValid = YES;
        } else {
            _heldValid = NO;
        }
    }

    if (stages & FrameGenCompose) {
        encoder = [self passFor:StageCompose after:encoder in:buffer passes:&passes];
        ComposeParams p = {_hold ? HoldCost : CutCost, sharp && _heldValid, HoldFrames, at > 0.0f && at < 1.0f ? at : 0.5f};
        [encoder setTexture:_frames[a] atIndex:0];
        [encoder setTexture:_frames[b] atIndex:1];
        [encoder setTexture:_selected atIndex:2];
        [encoder setTexture:_output atIndex:3];
        [encoder setTexture:_around[_heldIndex] atIndex:4];
        [encoder setTexture:_still[_heldIndex] atIndex:5];
        [encoder setBytes:&p length:sizeof(p) atIndex:0];
        [encoder setBuffer:_totals[_totalsIndex] offset:0 atIndex:1];
        [encoder setBuffer:_camera offset:0 atIndex:2];
        dispatch2D(encoder, _compose, _width, _height);
    }
    [encoder endEncoding];
    [self settlePasses:passes search:(stages & FrameGenCoarse) != 0 in:buffer];
    return _output;
}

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
    totals.lit = t[6] / 1024.0;
    totals.camera = t[8] / 1024.0;
    totals.cameraShare = t[10] ? (double)t[9] / t[10] : 0;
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
    // A depth buffer for every test frame when depth is on, as a game's: a flat wall 50 near planes away, so the stages'
    // times include depth's (the camera fitted on a picture moved as a whole).
    id<MTLTexture> depth = nil;
    if (_depthPrep) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                     width:width height:height mipmapped:NO];
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        depth = [_device newTextureWithDescriptor:d];
        MTLRenderPassDescriptor *wall = [MTLRenderPassDescriptor renderPassDescriptor];
        wall.depthAttachment.texture = depth;
        wall.depthAttachment.loadAction = MTLLoadActionClear;
        wall.depthAttachment.clearDepth = 0.98;
        wall.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> clear = depth ? [queue commandBuffer] : nil;
        id<MTLRenderCommandEncoder> pass = [clear renderCommandEncoderWithDescriptor:wall];
        [pass endEncoding];
        if (!pass || run(clear) < 0) depth = nil;
    }
    BOOL made = source && truth;
    for (int t = 0; t < 4; t++) made &= (frames[t] = [self texture:MTLPixelFormatBGRA8Unorm width:width height:height usage:rw]) != nil;
    id<MTLBuffer> sums = [_device newBufferWithLength:48 options:MTLResourceStorageModeShared];
    if (!made || !sums || ![self allocateWidth:width height:height])
        return @"frame generation check: no memory for its textures";
    simd_int2 barSize = {(int)(width * 0.4), (int)(height * 0.09)};
    simd_int2 barOrigin = {(int)(width - barSize.x) / 2, (int)(height - barSize.y - height * 0.03)};
    simd_int2 centre = {(int)width / 2, (int)height / 2};
    simd_int2 barSource = {(int)width / 4, (int)height / 4};
    enum { Tests = 5 };
    const int motions[Tests][2] = {{26, 6}, {-70, 10}, {-6, 0}, {-200, 8}, {-200, 8}};
    const BOOL wideTest[Tests] = {YES, YES, YES, NO, YES};
    const int patchMotion[2] = {24, 8};
    simd_int2 patchSize = {(int)(width * 0.13), (int)(height * 0.22)};
    simd_int2 patchOrigin = {(int)(width * 0.36), (int)(height * 0.13)};
    simd_int2 patchSource = {(int)(width * 0.46), (int)(height * 0.45)};
    const int band = 24;
    NSMutableString *report = [NSMutableString stringWithFormat:@"frame generation check at %ux%u:", width, height];
    // "nodepth": quality without the depth buffers, to compare their cost with in the same line.
    enum { Settings = 5 };
    const FrameGenSetting settings[Settings] = {FrameGenSettingQuality, FrameGenSettingBalanced,
                                                FrameGenSettingPerformance, FrameGenSetting201, FrameGenSettingQuality};
    NSString *const names[Settings] = {@"quality", @"balanced", @"performance", @"201", @"nodepth"};
    double hotTotal[Settings] = {0};
    BOOL good[Settings] = {YES, YES, YES, YES, YES};
    const FrameGenStage stages[5] = {FrameGenCoarse, FrameGenFine, FrameGenRefine, FrameGenSelect, FrameGenCompose};
    id<MTLTexture> wall = depth;
    for (int setting = 0; setting < Settings; setting++) {
        if (setting == 4 && !wall) break;
        depth = setting == 4 ? nil : wall;
        self.setting = settings[setting];
        NSString *name = names[setting];
        double hotMs[6] = {0}, pacedMs[6] = {0};
        for (int k = 0; k < Tests; k++) {
            BOOL cover = k == 2, timed = k < 2, judged = wideTest[k];
            self.wide = wideTest[k];
            id<MTLCommandBuffer> make = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [make computeCommandEncoder];
            for (int t = 0; t <= 4; t++) {
                int steps = t == 4 ? 0 : 5 - 2 * t;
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
            for (int round = 0; round < (timed ? 2 : 1); round++) {
                double best[6] = {INFINITY, INFINITY, INFINITY, INFINITY, INFINITY, INFINITY}, sum[6] = {0};
                for (int pass = timed ? 0 : 11; pass < 12; pass++) {
                    [self reset];
                    id<MTLCommandBuffer> warm = [queue commandBuffer];
                    BOOL ok = [self addFrame:frames[0] width:width height:height depth:depth in:warm] &&
                              [self addFrame:frames[1] width:width height:height depth:depth in:warm] &&
                              [self encode:FrameGenAll in:warm] &&
                              [self addFrame:frames[2] width:width height:height depth:depth in:warm] &&
                              [self encode:FrameGenAll in:warm];
                    if (!ok || run(warm) < 0) return @"frame generation check: the GPU failed on the first frames";
                    if (round == 1) usleep(15000);
                    double ms[6] = {0};
                    id<MTLCommandBuffer> last = [queue commandBuffer];
                    if (![self addFrame:frames[3] width:width height:height depth:depth in:last] || (ms[0] = run(last)) < 0)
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
    // What copying a game's depth after each frame costs (vk/guest_wsi.c's vkCmdCopyImage, with depth on): a
    // Depth32Float_Stencil8 image of the check's size copied as a whole, fastest of 5.
    if (_depthPrep) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                     width:width height:height mipmapped:NO];
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> from = [_device newTextureWithDescriptor:d], to = [_device newTextureWithDescriptor:d];
        double copied = INFINITY;
        for (int i = 0; from && to && i < 5; i++) {
            id<MTLCommandBuffer> buffer = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
            [blit copyFromTexture:from toTexture:to];
            [blit endEncoding];
            double ms = run(buffer);
            if (ms > 0) copied = MIN(copied, ms);
        }
        [report appendFormat:@" a %ux%u depth copied in %.2f ms;", width, height, isfinite(copied) ? copied : 0.0];
    }
    // And one vote on which way up a depth goes with its frame (depthVote, depthWay; the first 4 frames of a depth, then
    // every 120th), on the flat test depth: no outline, so its reads without the sums, fastest of 5.
    if (_depthPrep && wall && _count) {
        DepthPrepParams p = {{(float)wall.width / _width, (float)wall.height / _height}, 0, 0};
        double voted = INFINITY;
        for (int i = 0; i < 5; i++) {
            id<MTLCommandBuffer> buffer = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [buffer computeCommandEncoder];
            [self encodeDepthWay:wall slot:_latest params:&p fresh:YES with:encoder];
            [encoder endEncoding];
            double ms = run(buffer);
            if (ms > 0) voted = MIN(voted, ms);
        }
        [report appendFormat:@" its way up voted in %.2f ms;", isfinite(voted) ? voted : 0.0];
    }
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
