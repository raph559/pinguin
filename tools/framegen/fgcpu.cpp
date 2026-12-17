// FrameGen on the CPU: ios/Engine/FrameGen.m's kernels (compiled through msl_shim.h) driven as its encode:at:in:
// drives them, dispatch for dispatch. Reads frames as binary PPM, writes each made frame next to them.
//
//   fgcpu [--setting quality|balanced|performance|199|201] [--no-wide] [--no-hold] [--at 0.5] [--fields] --out PREFIX
//         a.ppm b.ppm...
//   fgcpu --check WxH|picture.ppm
//   fgcpu --bench [--size WxH] [--frames N] [--warm K] [--scenes a,b] [--setting S] [--no-wide] [--no-hold] [--no-depth]
//                 [--reversed-depth] [--depth-size WxH] [--far F] [--flipped-depth[-unsaid]] [--depth-said-flipped]
//                 [--depth-flat V|nan]
//                 [--dump DIR]
//
// From the second frame on, the frame at `at` between each frame and the one before is made and written to
// PREFIX-<n>.ppm, with the search's totals on standard output; with --fields, the motion compose used too
// (PREFIX-<n>.field). --check runs the app's check (FrameGenerator's checkWithQueue, without the timing). --bench draws
// scenes.h's scenes (1280x720, 13 frames by default) and measures each frame made between two game frames against the
// true one, from the K-th made frame on (3), by region; --dump writes the made, true and error pictures as PNGs.
#include "msl_shim.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

// Lab: the camera model replaced by the true motion (FGCPU_ORACLE), read through labOracleFlow (lab/run.sh patches
// evalCamera to call it).
namespace msl {
bool labOracle = false;
float2 labOracleFlow(float2 uv);
// Lab (FGCPU_COMPOSE): compose takes its two samples from here (lab/run.sh patches compose to call labPair). 3: where
// the truth has them; 4: the motion found, read at p + delta, delta = (a + c) / 2 - p from the truth.
int labCompose = 0;
int labPair(uint2 gid, float2 &from, float2 &to, float &wb);
}  // namespace msl

#include "framegen.inc"
#include "scenes.h"

static const bench::Truth *labTruth = nullptr;
// FGCPU_ORACLE: 1 the camera model replaced by the true motion (symmetric where both see it, one-sided exact elsewhere);
// 2 the camera model the least-squares quadratic of the motion the search can find (labQuad).
static int labMode = 0;
static msl::CameraModel labQuad{};

// The true motion at a point (normalised -1..1), as a symmetric motion where both frames see the surface, else the
// one frame's exact offset.
static msl::float2 labTrueAt(int x, int y) {
    const bench::Truth &t = *labTruth;
    x = std::clamp(x, 0, t.w - 1), y = std::clamp(y, 0, t.h - 1);
    size_t i = size_t(y) * t.w + x;
    float px = float(x) + 0.5f, py = float(y) + 0.5f;
    if (t.seen[i] == 1) return msl::float2(px - t.ax[i], py - t.ay[i]);
    if (t.seen[i] == 2) return msl::float2(t.cx[i] - px, t.cy[i] - py);
    return msl::float2(0.5f * (t.cx[i] - t.ax[i]), 0.5f * (t.cy[i] - t.ay[i]));
}

namespace msl {
int labPair(uint2 gid, float2 &from, float2 &to, float &wb) {
    const bench::Truth &t = *labTruth;
    if (int(gid.x) >= t.w || int(gid.y) >= t.h) return 0;
    size_t i = size_t(gid.y) * t.w + gid.x;
    if (!t.seen[i]) return 0;
    float px = float(gid.x) + 0.5f, py = float(gid.y) + 0.5f;
    if (labCompose == 4) {
        from = float2(0.5f * (t.ax[i] + t.cx[i]) - px, 0.5f * (t.ay[i] + t.cy[i]) - py);
        return 2;
    }
    from = float2(t.ax[i], t.ay[i]), to = float2(t.cx[i], t.cy[i]);
    wb = t.seen[i] == 3 ? 0.5f : t.seen[i] == 2 ? 1.0f : 0.0f;
    if (t.seen[i] == 1) to = from;
    if (t.seen[i] == 2) from = to;
    return 1;
}

// The least-squares quadratic (evalCamera's form) of the motion the search can find: at each pair's middle
// (a + c) / 2, half the way from a to c, on what stands still and both frames see.
static CameraModel labFitQuad(const bench::Frame &mid) {
    const bench::Truth &t = *labTruth;
    double Ax[5][5] = {}, Ay[5][5] = {}, bx[5] = {}, by[5] = {};
    for (int y = 2; y < t.h; y += 4)
        for (int x = 2; x < t.w; x += 4) {
            size_t i = size_t(y) * t.w + x;
            if (t.seen[i] != 3 || (mid.flags[i] & (bench::Moving | bench::HudOpaque | bench::HudTranslucent))) continue;
            double mx = 0.5 * (t.ax[i] + t.cx[i]), my = 0.5 * (t.ay[i] + t.cy[i]);
            double u = mx / t.w * 2 - 1, v = my / t.h * 2 - 1, dx = 0.5 * (t.cx[i] - t.ax[i]), dy = 0.5 * (t.cy[i] - t.ay[i]);
            double fx[5] = {1, u, v, u * u, u * v}, fy[5] = {1, u, v, u * v, v * v};
            for (int r = 0; r < 5; r++) {
                for (int c = 0; c < 5; c++) Ax[r][c] += fx[r] * fx[c], Ay[r][c] += fy[r] * fy[c];
                bx[r] += fx[r] * dx, by[r] += fy[r] * dy;
            }
        }
    auto solve = [](double A[5][5], double b[5], float out[5]) {
        for (int c = 0; c < 5; c++) {
            int piv = c;
            for (int r = c + 1; r < 5; r++) if (std::fabs(A[r][c]) > std::fabs(A[piv][c])) piv = r;
            for (int k = 0; k < 5; k++) std::swap(A[c][k], A[piv][k]);
            std::swap(b[c], b[piv]);
            if (std::fabs(A[c][c]) < 1e-12) continue;
            for (int r = c + 1; r < 5; r++) {
                double f = A[r][c] / A[c][c];
                for (int k = c; k < 5; k++) A[r][k] -= f * A[c][k];
                b[r] -= f * b[c];
            }
        }
        double x[5] = {};
        for (int r = 4; r >= 0; r--) {
            double s = b[r];
            for (int k = r + 1; k < 5; k++) s -= A[r][k] * x[k];
            x[r] = std::fabs(A[r][r]) > 1e-12 ? s / A[r][r] : 0;
        }
        for (int k = 0; k < 5; k++) out[k] = float(x[k]);
    };
    CameraModel m{};
    solve(Ax, bx, m.px);
    solve(Ay, by, m.py);
    m.conf = 1.0f, m.valid = 1.0f;
    return m;
}

float2 labOracleFlow(float2 uv) {
    const bench::Truth &t = *labTruth;
    return labTrueAt(int((uv.x + 1.0f) * 0.5f * float(t.w)), int((uv.y + 1.0f) * 0.5f * float(t.h)));
}
}  // namespace msl

using namespace msl;

// The kernels' arguments that come with FG_LIGHT (the features as built, the lighting pass) and FG_DEPTH (depths).
#if FG_LIGHT
#define LIGHT(...) __VA_ARGS__,
#else
#define LIGHT(...)
#endif
#if FG_DEPTH
#define DEPTH(...) __VA_ARGS__,
#else
#define DEPTH(...)
#endif

// Host threads for a grid and for drawing the bench's scenes: 2, or FGCPU_THREADS (the PC is shared with other work).
static unsigned workers() {
    const char *v = getenv("FGCPU_THREADS");
    return v ? std::max(1, atoi(v)) : 2;
}

// Every thread of a grid, rows split among a few host threads.
template <class F> static void grid(unsigned w, unsigned h, F f) {
    unsigned n = std::min(workers(), std::max(1u, h));
    std::vector<std::thread> ts;
    for (unsigned k = 0; k < n; k++)
        ts.emplace_back([&, k] {
            for (unsigned y = k; y < h; y += n)
                for (unsigned x = 0; x < w; x++) f(uint2(x, y));
        });
    for (auto &t : ts) t.join();
}

// Threadgroups one at a time, each as tx*ty host threads sharing its threadgroup memory and barrier.
template <class F> static void groups(unsigned gx, unsigned gy, unsigned tx, unsigned ty, F f) {
    for (unsigned by = 0; by < gy; by++)
        for (unsigned bx = 0; bx < gx; bx++) {
            Barrier bar(int(tx * ty));
            Group g;
            g.barrier = &bar;
            g.size = int(tx * ty);
            std::vector<std::thread> ts;
            for (unsigned j = 0; j < ty; j++)
                for (unsigned i = 0; i < tx; i++)
                    ts.emplace_back([&, i, j] {
                        current_group = &g;
                        current_lane = j * tx + i;
                        f(uint2(bx * tx + i, by * ty + j), uint2(i, j), uint2(bx, by), current_lane);
                        bar.arrive_and_drop();
                    });
            for (auto &t : ts) t.join();
        }
}

enum Setting { Quality = 0, S199 = 1, S201 = 2, Balanced = 3, Performance = 4 };
enum Stage { Coarse = 1, Fine = 2, Refine = 4, SelectStage = 8, ComposeStage = 16, All = 31 };
static const float CutCost = 0.12f, HoldCost = 0.026f, FarCost = 0.010f, VerifyCost = 0.035f, HoldFrames = 3;
static unsigned fieldCell(Setting s) { return s == Balanced || s == Performance ? 16 : 8; }

static Search levelParams(int level, float cell, float priorCell, float pastCell) {
    bool coarsest = level >= 3;
    Search p{};
    p.scale = 1.0f / float(2 << level);
    p.cell = cell;
    p.priorCell = priorCell;
    p.pastCell = pastCell;
    p.window = coarsest ? 2 : 1;
    p.smooth = coarsest ? 0.0001f : 0.002f;
    p.still = 0.002f;
    p.refine = coarsest ? 0 : 1;
    p.smoothCap = coarsest ? 14.0f : 12.0f;
    return p;
}

struct Totals { double cost, motion, far, peak, lit, camera, cameraShare; bool cut, held; };

struct Gen {
    Setting setting = Quality;
    bool wide = true, hold = true;
    unsigned W = 0, H = 0, cell = 0;
    Texture frames[2], feat[2][5], norm[2][5], coarse_[2], coarse32[2], mid, fields[3], selected, held[2], around[2],
        still[2], output, change, lit;
    unsigned pairs = 0, mixed = 0;
    Texture depth[2], noDepth;  // each frame's depth (depthPrep), and what is bound without it
#if FG_DEPTH
    DepthCamera depthCamera{};
    CameraPoint points[32 * 24];
    int cameraFresh = 1;
    atomic_uint vote[8];  // depthVote's sums, [3] and [4] the least and greatest depth seen (float bits)
    DepthWay way{};       // which way up the depth goes with its frame (depthWay)
    uint64_t wayKey = 0;  // the depth voted on (size, reversed, what was said), 0 for none yet
    Gen() { vote[3].v.store(0xffffffffu); }
    unsigned wayFrames = 0;
#endif
    bool hasDepth[2] = {false, false};
    CameraModel camera{}, cameraZero{};
    int latest = 0, count = 0, past = -1, final_ = 0, coarseOut = 0, scratch[2] = {0, 0}, heldIndex = 0;
    bool heldValid = false, featDirty[2] = {false, false};
    atomic_uint totals[4][12];
    unsigned totalsIndex = 0, encodes = 0;
    // Lab snapshots: each level's motion as it left it, and the camera model after each fit.
    Texture labC32, labC16raw, labC16, labMid, labL1;
    CameraModel labCam32{}, labCam16{};
    void labForce() {
        if (labMode == 2) camera = labQuad, cameraZero = labQuad;
        if (!labMode) return;
        camera.conf = 1.0f, camera.valid = 1.0f;
        cameraZero.conf = 1.0f, cameraZero.valid = 1.0f;
    }

    void reset() {
        count = 0;
#if FG_DEPTH
        cameraFresh = 1;
#endif
        past = -1;
        heldValid = false;
        featDirty[0] = featDirty[1] = false;
    }
    void allocate(unsigned width, unsigned height) {
        for (int slot = 0; slot < 2; slot++) {
            frames[slot] = Texture(width, height, Format::BGRA8);
            unsigned w = width, h = height;
            for (int level = 0; level < 5; level++) {
                w = (w + 1) / 2;
                h = (h + 1) / 2;
                feat[slot][level] = Texture(w, h, Format::RGBA8);
                norm[slot][level] = Texture(w, h, Format::RGBA8);
            }
            held[slot] = Texture((width + 1) / 2, (height + 1) / 2, Format::R16F);
            around[slot] = Texture((width + 1) / 2, (height + 1) / 2, Format::R16F);
            still[slot] = Texture(width, height, Format::R16F);
        }
        unsigned cw = (width + 15) / 16, ch = (height + 15) / 16;
        for (int i = 0; i < 2; i++) {
            coarse_[i] = Texture(cw, ch, Format::RGBA16F);
            coarse32[i] = Texture(feat[0][4].w, feat[0][4].h, Format::RGBA16F);
        }
        mid = Texture(cw, ch, Format::RG16F);
        change = Texture(feat[0][4].w, feat[0][4].h, Format::R16F);
        lit = Texture(1, 1, Format::RG16F);
        for (int slot = 0; slot < 2; slot++) depth[slot] = Texture(width, height, Format::R16F), hasDepth[slot] = false;
        noDepth = Texture(1, 1, Format::R16F);
        cell = fieldCell(setting);
        for (int i = 0; i < 3; i++) fields[i] = Texture((width + cell - 1) / cell, (height + cell - 1) / cell, Format::RG16F);
        past = -1;
        selected = Texture((width + 1) / 2, (height + 1) / 2, Format::RG16F);
        output = Texture(width, height, Format::BGRA8);
        W = width;
        H = height;
    }
    // The features as built, before the lighting pass (as FrameGenerator's raw:level:).
    Texture *raw(int slot, int level) { return FG_LIGHT ? &norm[slot][level] : &feat[slot][level]; }
    // The features as built, into feat, or with the lighting pass into norm (raw()), which encodeLight mixes into feat.
    void encodeFeatures(int slot) {
        Texture *built = FG_LIGHT ? norm[slot] : feat[slot], *fr = &frames[slot];
        grid(built[0].w, built[0].h, [&](uint2 gid) { featHalf(fr, &built[0], gid); });
        for (int level = 1; level < 5; level++) {
            Texture *src = &built[level - 1], *dst = &built[level];
            grid(dst->w, dst->h, [&](uint2 gid) { featDown(src, dst, gid); });
        }
        featDirty[slot] = false;
    }
#if FG_LIGHT
    // As FrameGenerator's encodeLightFor:and:with:, once a pair.
    void encodeLight(int a, int b) {
        Texture *ra = &norm[a][4], *rb = &norm[b][4], *ch = &change, *share = &lit;
        grid(ch->w, ch->h, [&](uint2 gid) { lightChange(ra, rb, ch, gid); });
        uint *words = reinterpret_cast<uint *>(totals[totalsIndex]);
        groups(1, 1, 32, 1, [&](uint2, uint2, uint2, uint lane) { lightShare(ch, share, words, lane); });
        for (int slot : {a, b})
            for (int level = 0; level < 5; level++) {
                Texture *src = &norm[slot][level], *mean = &norm[slot][std::min(level + 2, 4)], *dst = &feat[slot][level];
                grid(dst->w, dst->h, [&](uint2 gid) { featNorm(src, mean, dst, share, gid); });
            }
        mixed = pairs;
    }
#endif
    // A frame, and its depth buffer (R32Float, covering it at any size) when given, as copyFrame:...depth: takes them.
    void addFrame(const Texture &image, Texture *depthBuffer = nullptr, bool reversed = false, bool upsideDown = false) {
        if (unsigned(image.w) != W || unsigned(image.h) != H) {
            reset();
            allocate(image.w, image.h);
        }
        int slot = latest ^ 1;
        frames[slot].px = image.px;
        hasDepth[slot] = false;
#if FG_DEPTH
        if (depthBuffer) {
            // As the app: upside down as said until the depth itself tells (depthVote and depthWay, on the first 4
            // frames of a depth, then every 15th while it has not told, every 120th once it has).
            DepthPrep p;
            p.scale = float2(float(depthBuffer->w) / float(W), float(depthBuffer->h) / float(H));
            p.reversed = reversed;
            p.upsideDown = upsideDown;
            uint64_t key = uint64_t(depthBuffer->w) | uint64_t(depthBuffer->h) << 16 | uint64_t(reversed) << 48 |
                           uint64_t(upsideDown) << 49 | 1ull << 50;
            int fresh = key != wayKey;
            if (fresh) wayKey = key, wayFrames = 0;
            if (wayFrames < 4 || wayFrames % (way.choice != 0 ? 120 : 15) == 0) {
                Texture *frame = &frames[slot];
                grid((W + 3) / 4, (H + 3) / 4, [&](uint2 gid) { depthVote(depthBuffer, frame, p, vote, gid); });
                depthWay(reinterpret_cast<uint *>(vote), way, fresh, 0);
            }
            wayFrames++;
            // As the app: a depth all one value (as the last vote saw it) is left out.
            float lo, hi;
            memcpy(&lo, &way.lo, sizeof(lo));
            memcpy(&hi, &way.hi, sizeof(hi));
            bool flat = way.lo > way.hi ? way.checks > 0 : hi - lo < 1e-5f;
            Texture *dst = &depth[slot];
            if (!flat) grid(W, H, [&](uint2 gid) { depthPrep(depthBuffer, dst, p, way, gid); });
            hasDepth[slot] = !flat;
        }
#else
        (void)depthBuffer, (void)reversed, (void)upsideDown;
#endif
        featDirty[slot] = true;
        pairs++;
        latest = slot;
        count = std::min(count + 1, 2);
        encodeFeatures(latest);
    }
    void coarseOn(Texture *a, Texture *b, Texture *wider, Texture *pastT, Texture *dest, Search &s, CameraModel &cam) {
        atomic_uint *t = totals[totalsIndex];
        groups((dest->w + 7) / 8, (dest->h + 7) / 8, 8, 8, [&](uint2 gid, uint2 tid, uint2 group, uint) {
            coarse(a, b, wider, pastT, dest, s, t, cam, gid, tid, group);
        });
    }
    void fit(Texture *flow, Texture *f) {
        groups(1, 1, 32, 1, [&](uint2, uint2, uint2, uint lane) { fitCamera(flow, f, camera, lane); });
    }
    void encode(unsigned stages, float at) {
        if (count < 2) return;
        int a = latest ^ 1, b = latest;
        bool sharp = setting != S199, perf = setting == Performance;
        float flat = setting == Quality ? 0.22f : (setting == Balanced ? 0.18f : (perf ? 0.14f : 0.0f));
        float verify = sharp ? VerifyCost : 0.0f;
        bool useDepth = FG_DEPTH && hasDepth[a] && hasDepth[b];
        auto depthOf = [&](int slot) { return useDepth ? &depth[slot] : &noDepth; };
        int propPasses32 = 2, propPasses16 = perf ? 1 : 2;
        float cellf = float(cell);
        if (stages & Coarse) {
            totalsIndex = encodes++ % 4;
            for (int i = 0; i < 12; i++) totals[totalsIndex][i].v.store(0);
            totals[totalsIndex][4].v.store(coarse_[0].w * coarse_[0].h);
            totals[totalsIndex][5].v.store(hold);
        }
        if (featDirty[a]) encodeFeatures(a);
        if (featDirty[b]) encodeFeatures(b);
#if FG_LIGHT
        if (mixed != pairs) encodeLight(a, b);
#endif
        Texture *pastT = past >= 0 ? &fields[past] : &selected;
        if (stages & Coarse) {
            int n = 0;
            for (int i = 0; i < 3 && n < 2; i++)
                if (i != past) scratch[n++] = i;
            int c32 = 0;
            labForce();
            if (wide) {
                Search w = levelParams(4, 32, 32, cellf);
                w.temporal = past >= 0;
                w.flat = flat;
                coarseOn(&feat[a][4], &feat[b][4], &coarse_[0], pastT, &coarse32[0], w, cameraZero);
                fit(&coarse32[0], &feat[a][4]);
                labCam32 = camera;
                labForce();
                Search pw = levelParams(4, 32, 32, cellf);
                pw.window = 1;
                pw.smooth = 0.0018f;
                pw.smoothCap = 14.0f;
                pw.flat = flat;
                for (int pass = 0; pass < propPasses32; pass++) {
                    int dst = c32 ^ 1;
                    Texture *fa = &feat[a][4], *fb = &feat[b][4], *in = &coarse32[c32], *out = &coarse32[dst];
                    grid(out->w, out->h, [&](uint2 gid) { propagate(fa, fb, in, out, pw, camera, gid); });
                    c32 = dst;
                }
            }
            Search p = levelParams(3, 16, 16, cellf);
            p.temporal = past >= 0;
            p.flat = flat;
            p.stats = 1;
            p.wideCell = wide ? 32 : 0;
            p.farCost = getenv("FGCPU_FARCOST") ? float(atof(getenv("FGCPU_FARCOST"))) : FarCost;
            labC32 = coarse32[c32];
            coarseOn(&feat[a][3], &feat[b][3], &coarse32[c32], pastT, &coarse_[0], p, wide ? camera : cameraZero);
            labC16raw = coarse_[0];
            fit(&coarse_[0], &feat[a][3]);
            labCam16 = camera;
            labForce();
            int c16 = 0;
            Search p16 = levelParams(3, 16, 16, cellf);
            p16.window = 0;
            p16.smooth = 0.0018f;
            p16.smoothCap = 14.0f;
            p16.flat = flat;
            for (int pass = 0; pass < propPasses16; pass++) {
                int dst = c16 ^ 1;
                Texture *fa = &feat[a][3], *fb = &feat[b][3], *in = &coarse_[c16], *out = &coarse_[dst];
                grid(out->w, out->h, [&](uint2 gid) { propagate(fa, fb, in, out, p16, camera, gid); });
                c16 = dst;
            }
            coarseOut = c16;
            labC16 = coarse_[c16];
        }
        atomic_uint *t = totals[totalsIndex];
        if (stages & Fine) {
            Texture *prior = &coarse_[coarseOut];
            float priorCell = 16;
            for (int i = 0; i < 2; i++) {
                int level = 2 - i;
                bool wideCell = sharp && i == 0;
                Search p = levelParams(level, wideCell ? 16 : cellf, priorCell, cellf);
                p.window = perf ? 0 : 1;
                p.temporal = past >= 0;
                p.stats = !sharp && i == 1;
                p.flat = flat;
                Texture *dest = wideCell ? &mid : &fields[scratch[sharp ? 0 : i]];
                Texture *fa = &feat[a][level], *fb = &feat[b][level], *pr = prior;
                [[maybe_unused]] Texture *ra = raw(a, level), *rb = raw(b, level), *ch = &lit;
                grid(dest->w, dest->h, [&](uint2 gid) { search(fa, fb, pr, pastT, dest, LIGHT(ra, rb, ch) p, t, camera, gid); });
                prior = dest;
                priorCell = p.cell;
                (i == 0 ? labMid : labL1) = *dest;
            }
            final_ = sharp ? scratch[0] : scratch[1];
            if (!sharp) past = final_;
        }
        if ((stages & Refine) && sharp) {
            Search p{};
            p.scale = 0.5f;
            p.cell = cellf;
            p.window = 0;
            p.still = 0.002f;
            p.refine = 0.5f;
            p.stats = 1;
            Texture *fa = &feat[a][0], *fb = &feat[b][0], *in = &fields[scratch[0]], *out = &fields[scratch[1]];
            [[maybe_unused]] Texture *ra = raw(a, 0), *rb = raw(b, 0), *ch = &lit;
            grid(out->w, out->h, [&](uint2 gid) { refine(fa, fb, in, out, LIGHT(ra, rb, ch) p, t, gid); });
            final_ = scratch[1];
            past = final_;
        }
        if (stages & SelectStage) {
#if FG_DEPTH
            if (useDepth) {
                Texture *fl = &fields[final_], *da = &depth[a], *fa = &feat[a][0], *fb = &feat[b][0];
                float cellSize = cellf;
                grid(32, 24, [&](uint2 gid) { cameraPoints(fl, fa, fb, points, cellSize, gid); });
                uint *words = reinterpret_cast<uint *>(totals[totalsIndex]);
                groups(1, 1, 32, 1, [&](uint2, uint2, uint2, uint lane) {
                    fitDepthCamera(points, da, depthCamera, cameraFresh, words, camera, lane);
                });
                cameraFresh = 0;
            }
#endif
            Select p = {cellf, 0, 0.002f, sharp, 0.75f, !heldValid, 0.004f, HoldFrames, flat, verify, useDepth};
            Texture *fa = &feat[a][0], *fb = &feat[b][0], *fl = &fields[final_], *hb = &held[heldIndex],
                    *ho = &held[heldIndex ^ 1];
            [[maybe_unused]] Texture *ra = raw(a, 0), *rb = raw(b, 0), *da = depthOf(a), *ab = &around[heldIndex];
            grid(selected.w, selected.h, [&](uint2 gid) {
                choose(fa, fb, fl, &selected, hb, ho, LIGHT(ra, rb) DEPTH(da, ab, depthCamera, totals[totalsIndex]) p, gid);
            });
            if (sharp) {
                int fresh = !heldValid;
                Texture *fa2 = &frames[a], *fb2 = &frames[b], *sb = &still[heldIndex], *so = &still[heldIndex ^ 1];
                Texture *hn = &held[heldIndex ^ 1], *an = &around[heldIndex ^ 1];
                grid(hn->w, hn->h, [&](uint2 gid) { stillCount(fa2, fb2, sb, so, hn, an, fresh, gid); });
                heldIndex ^= 1;
                heldValid = true;
            } else {
                heldValid = false;
            }
        }
        if (stages & ComposeStage) {
            Compose p = {hold ? HoldCost : CutCost, sharp && heldValid, HoldFrames, at > 0.0f && at < 1.0f ? at : 0.5f};
            Texture *fa = &frames[a], *fb = &frames[b], *hl = &around[heldIndex], *sl = &still[heldIndex];
            const uint *words = reinterpret_cast<const uint *>(t);
            grid(W, H, [&](uint2 gid) { compose(fa, fb, &selected, &output, hl, sl, p, words, camera, gid); });
        }
    }
    Totals lastTotals() {
        uint v[12];
        for (int i = 0; i < 12; i++) v[i] = totals[totalsIndex][i].v.load();
        Totals r{};
        if (!v[2]) return r;
        r.cost = v[0] / 1024.0 / v[2];
        r.motion = v[1] / 16.0 / v[2];
        r.cut = r.cost > CutCost;
        r.held = !r.cut && v[5] && r.cost > HoldCost;
        r.far = v[4] ? double(v[3]) / v[4] : 0;
        r.peak = v[7] / 16.0;
        r.lit = v[6] / 1024.0;
        r.camera = v[8] / 1024.0;
        r.cameraShare = v[10] ? double(v[9]) / v[10] : 0;
        return r;
    }
};

static bool readPPM(const char *path, Texture &out) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    int w, h, maxv;
    if (fscanf(f, "P6 %d %d %d", &w, &h, &maxv) != 3 || maxv != 255) {
        fclose(f);
        return false;
    }
    fgetc(f);
    std::vector<unsigned char> rgb(size_t(w) * h * 3);
    bool ok = fread(rgb.data(), 1, rgb.size(), f) == rgb.size();
    fclose(f);
    out = Texture(w, h, Format::BGRA8);
    for (size_t i = 0; i < size_t(w) * h; i++) {
        out.px[i * 4] = rgb[i * 3] / 255.0f;
        out.px[i * 4 + 1] = rgb[i * 3 + 1] / 255.0f;
        out.px[i * 4 + 2] = rgb[i * 3 + 2] / 255.0f;
        out.px[i * 4 + 3] = 1.0f;
    }
    return ok;
}

static void writePPM(const std::string &path, const Texture &t) {
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", t.w, t.h);
    std::vector<unsigned char> rgb(size_t(t.w) * t.h * 3);
    for (size_t i = 0; i < size_t(t.w) * t.h; i++)
        for (int c = 0; c < 3; c++) rgb[i * 3 + c] = (unsigned char)std::lround(std::fmin(std::fmax(t.px[i * 4 + c], 0.0f), 1.0f) * 255.0f);
    fwrite(rgb.data(), 1, rgb.size(), f);
    fclose(f);
}

// checkWithQueue's tests without the timing: the same made-up frames from `picture` (already width x height), each preset
// in turn, and the same figures.
static void check(Texture &picture) {
    int w = picture.w, h = picture.h;
    Texture frames[4], truth(w, h, Format::BGRA8);
    for (auto &f : frames) f = Texture(w, h, Format::BGRA8);
    int2 barSize(int(w * 0.4), int(h * 0.09));
    int2 barOrigin((w - barSize.x) / 2, int(h - barSize.y - h * 0.03));
    int2 centre(w / 2, h / 2), barSource(w / 4, h / 4);
    const int motions[5][2] = {{26, 6}, {-70, 10}, {-6, 0}, {-200, 8}, {-200, 8}};
    const bool wideTest[5] = {true, true, true, false, true};
    const int patchMotion[2] = {24, 8};
    int2 patchSize(int(w * 0.13), int(h * 0.22)), patchOrigin(int(w * 0.36), int(h * 0.13));
    int2 patchSource(int(w * 0.46), int(h * 0.45));
    const int band = 24;
    const Setting settings[4] = {Quality, Balanced, Performance, S201};
    const char *names[4] = {"quality", "balanced", "performance", "201"};
    printf("frame generation check at %dx%d:\n", w, h);
    for (int s = 0; s < 4; s++) {
        for (int k = 0; k < 5; k++) {
            bool cover = k == 2;
            Gen *gen = new Gen;
            gen->setting = settings[s];
            gen->wide = wideTest[k];
            for (int t = 0; t <= 4; t++) {
                int steps = t == 4 ? 0 : 5 - 2 * t;
                Test p;
                p.offset = int2(steps * motions[k][0] / 2, steps * motions[k][1] / 2);
                p.barOrigin = barOrigin;
                p.barSize = barSize;
                p.barSource = barSource;
                p.centre = centre;
                p.patchOrigin = patchOrigin;
                p.patchSize = cover ? patchSize : int2(0, 0);
                p.patchSource = patchSource;
                p.patchOffset = int2(steps * patchMotion[0] / 2, steps * patchMotion[1] / 2);
                Texture *dest = t == 4 ? &truth : &frames[t];
                grid(w, h, [&](uint2 gid) { makeFrame(&picture, dest, p, gid); });
            }
            // As the app's check: a flat wall 50 near planes away for each frame, when depth is on.
            Texture wall(w, h, Format::RGBA32F);
            for (size_t i = 0; i < wall.px.size(); i += 4) wall.px[i] = 0.98f;
            gen->addFrame(frames[0], &wall);
            gen->addFrame(frames[1], &wall);
            gen->encode(All, 0.5f);
            gen->addFrame(frames[2], &wall);
            gen->encode(All, 0.5f);
            gen->addFrame(frames[3], &wall);
            gen->encode(All, 0.5f);
            atomic_uint sums[12];
            for (auto &v : sums) v.v.store(0);
            int margin = std::max(std::abs(motions[k][0]), std::abs(motions[k][1])) + 16;
            Region r;
            r.lo = int2(margin, margin);
            r.hi = int2(w - margin, h - margin);
            r.barOrigin = barOrigin;
            r.barSize = barSize;
            r.centre = centre;
            r.patchOrigin = patchOrigin;
            r.patchSize = cover ? patchSize : int2(0, 0);
            r.band = band;
            grid(w, h, [&](uint2 gid) { measure(&gen->output, &frames[2], &frames[3], &truth, r, sums, gid); });
            uint v[12];
            for (int i = 0; i < 12; i++) v[i] = sums[i].v.load();
            double n = std::max(v[3], 1u), ns = std::max(v[7], 1u), nb = std::max(v[11], 1u);
            Totals t = gen->lastTotals();
            const char *how = t.cut ? " (cut)" : t.held ? " (held)" : "";
            if (cover)
                printf("  %s patch %d,%d over %d,%d%s: edges %.2f (repeat %.2f, blend %.2f), all %.2f, still bar and cross "
                       "%.2f\n", names[s], patchMotion[0], patchMotion[1], motions[k][0], motions[k][1], how,
                       v[8] / 8.0 / nb, v[9] / 8.0 / nb, v[10] / 8.0 / nb, v[0] / 8.0 / n, v[4] / 8.0 / ns);
            else
                printf("  %s motion %d,%d%s%s: error %.2f (repeat %.2f, blend %.2f), still bar and cross %.2f, found %.1f "
                       "px, match %.3f\n", names[s], motions[k][0], motions[k][1], wideTest[k] ? "" : " without the wide search",
                       how, v[0] / 8.0 / n, v[1] / 8.0 / n, v[2] / 8.0 / n, v[4] / 8.0 / ns, t.motion, t.cost);
            fflush(stdout);
            delete gen;
        }
    }
}

// ---- The bench: made-up 3D scenes with their truth (scenes.h) ----

// A PNG of 8-bit RGB rows, uncompressed (stored deflate blocks), to look at.
static void writePNG(const std::string &path, int w, int h, const std::vector<uint8_t> &rgb) {
    auto crc = [](const uint8_t *p, size_t n, uint32_t c) {
        static uint32_t table[256];
        if (!table[1])
            for (uint32_t i = 0; i < 256; i++) {
                uint32_t v = i;
                for (int k = 0; k < 8; k++) v = v & 1 ? 0xedb88320u ^ (v >> 1) : v >> 1;
                table[i] = v;
            }
        for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xff] ^ (c >> 8);
        return c;
    };
    std::vector<uint8_t> raw;
    for (int y = 0; y < h; y++) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb.begin() + size_t(y) * w * 3, rgb.begin() + size_t(y + 1) * w * 3);
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t s1 = 1, s2 = 0;
    for (uint8_t b : raw) s1 = (s1 + b) % 65521, s2 = (s2 + s1) % 65521;
    for (size_t at = 0; at < raw.size(); at += 65535) {
        size_t n = std::min<size_t>(65535, raw.size() - at);
        z.push_back(at + n == raw.size());
        z.push_back(uint8_t(n)), z.push_back(uint8_t(n >> 8)), z.push_back(uint8_t(~n)), z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + at, raw.begin() + at + n);
    }
    uint32_t adler = (s2 << 16) | s1;
    for (int k = 3; k >= 0; k--) z.push_back(uint8_t(adler >> (k * 8)));
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return;
    auto chunk = [&](const char *type, const std::vector<uint8_t> &data) {
        uint8_t len[4] = {uint8_t(data.size() >> 24), uint8_t(data.size() >> 16), uint8_t(data.size() >> 8), uint8_t(data.size())};
        fwrite(len, 1, 4, f);
        fwrite(type, 1, 4, f);
        if (!data.empty()) fwrite(data.data(), 1, data.size(), f);
        uint32_t c = crc(reinterpret_cast<const uint8_t *>(type), 4, 0xffffffffu);
        c = crc(data.data(), data.size(), c) ^ 0xffffffffu;
        uint8_t cb[4] = {uint8_t(c >> 24), uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c)};
        fwrite(cb, 1, 4, f);
    };
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    std::vector<uint8_t> ihdr = {uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w), uint8_t(h >> 24),
                                 uint8_t(h >> 16), uint8_t(h >> 8), uint8_t(h), 8, 2, 0, 0, 0};
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    fclose(f);
}

static Texture textureOf(const bench::Frame &f) {
    Texture t(f.w, f.h, Format::BGRA8);
    for (size_t i = 0; i < size_t(f.w) * f.h; i++)
        for (int c = 0; c < 3; c++) t.px[i * 4 + c] = f.rgb[i * 3 + c] / 255.0f;
    return t;
}

// Where the bench measures: each pixel of the true frame in any of these.
enum Area { RAll, REdges, RUncovered, RFoliage, RFar, RHud, ROverlay, RFlame, RMoving, Regions };
// far: moved more than 256 pixels between the two frames (the wide search's reach); hud: drawn over the scene as it is
// (text, a bar, a crosshair); overlay: over it, but see-through (a map, shadows and outlines); moving: what moves by
// itself (someone crossing, a ball, sparks), which a made frame can leave out.
static const char *const RegionNames[Regions] = {"all",     "edges", "uncovered", "foliage", "far",
                                                 "hud",     "overlay", "flame",   "moving"};

struct Score {
    // The made frame's error, and for comparison repeating the later frame, blending the two, and the frame made from
    // them with the true motion (`known`: what exact motion and visibility can reach; near 0 but for resampling, light
    // that changes and the flame; taken at each pixel's centre, so an anti-aliased pixel at an edge counts as one surface).
    double made[Regions] = {}, again[Regions] = {}, mixed[Regions] = {}, known[Regions] = {};
    double count[Regions] = {}, pixels = 0;
    // The motion found against the truth, where both frames see the surface and its texture shows the motion.
    double motion = 0, motionFar = 0, motionCount = 0;
    double light = 0;   // the share of the picture the lighting pass applied to (its mean weight)
    double camera = 0;  // frames whose camera motion was found from depth (DepthCamera conf above 0.5)
    double cameraOff = 0, cameraCount = 0;  // the camera's motion from depth against the truth, on what stands still
    double cameraShare = 0;  // the share of the picture that took the camera's motion (FrameGenTotals cameraShare)
    int way[3] = {0, 0, 0};  // scenes whose depth was read with no answer (as said), as given, turned over (depthWay)
    int frames = 0, held = 0, cut = 0;
    void add(const Score &o) {
        for (int r = 0; r < Regions; r++)
            made[r] += o.made[r], again[r] += o.again[r], mixed[r] += o.mixed[r], known[r] += o.known[r],
            count[r] += o.count[r];
        pixels += o.pixels, motion += o.motion, motionFar += o.motionFar, motionCount += o.motionCount, light += o.light,
        camera += o.camera, cameraOff += o.cameraOff, cameraCount += o.cameraCount, cameraShare += o.cameraShare;
        for (int i = 0; i < 3; i++) way[i] += o.way[i];
        frames += o.frames, held += o.held, cut += o.cut;
    }
};

// The regions each pixel of the true frame `mid` is in (bit r for Region r).
static std::vector<uint16_t> regionsOf(const bench::Frame &mid, const bench::Truth &t) {
    int w = mid.w, h = mid.h;
    std::vector<uint16_t> in(size_t(w) * h, 0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = size_t(y) * w + x;
            uint8_t fl = mid.flags[i];
            uint16_t bits = 1 << RAll;
            if (fl & (bench::HudOpaque | bench::HudTranslucent)) {
                in[i] = bits | 1 << (fl & bench::HudOpaque ? RHud : ROverlay);
                continue;
            }
            if (fl & bench::Effect) bits |= 1 << RFlame;
            if (fl & bench::Foliage) bits |= 1 << RFoliage;
            if (fl & bench::Moving) bits |= 1 << RMoving;
            if (t.seen[i] != 3) bits |= 1 << RUncovered;
            if (std::hypot(t.cx[i] - t.ax[i], t.cy[i] - t.ay[i]) > 256.0f) bits |= 1 << RFar;
            // Within 2 pixels of something else that moves differently (by 1.5 pixels or more between the two frames).
            float mx = t.cx[i] - t.ax[i], my = t.cy[i] - t.ay[i];
            for (int dy = -2; dy <= 2 && !(bits & 1 << REdges); dy++)
                for (int dx = -2; dx <= 2; dx++) {
                    int qx = x + dx, qy = y + dy;
                    if (qx < 0 || qy < 0 || qx >= w || qy >= h) continue;
                    size_t q = size_t(qy) * w + qx;
                    if (mid.id[q] == mid.id[i] || (mid.flags[q] & (bench::HudOpaque | bench::HudTranslucent))) continue;
                    if (std::fabs(t.cx[q] - t.ax[q] - mx) + std::fabs(t.cy[q] - t.ay[q] - my) >= 1.5f) {
                        bits |= 1 << REdges;
                        break;
                    }
                }
            in[i] = bits;
        }
    return in;
}

// A frame's colour at (sx, sy) in pixel units, filtered bilinearly (clamped to the edge) from the texels that show the
// surface at depth z: next to what hides it, the texels of what hides it are left out (all four when none shows it).
static void sampleAt(const bench::Frame &f, float sx, float sy, float z, double out[3]) {
    float u = sx - 0.5f, v = sy - 0.5f;
    int x0 = int(std::floor(u)), y0 = int(std::floor(v));
    float fx = u - float(x0), fy = v - float(y0);
    double w[4] = {(1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy}, kept = 0;
    size_t at[4];
    for (int k = 0; k < 4; k++) {
        int x = std::clamp(x0 + (k & 1), 0, f.w - 1), y = std::clamp(y0 + (k >> 1), 0, f.h - 1);
        at[k] = size_t(y) * f.w + x;
        kept += bench::sameSurface(f, at[k], z) ? w[k] : 0;
    }
    for (int c = 0; c < 3; c++) out[c] = 0;
    for (int k = 0; k < 4; k++) {
        double weight = kept > 1e-3 ? (bench::sameSurface(f, at[k], z) ? w[k] / kept : 0) : w[k];
        for (int c = 0; c < 3; c++) out[c] += weight * f.rgb[at[k] * 3 + c];
    }
}

static Score scoreFrame(const Texture &made, const Texture &selected, const bench::Frame &a, const bench::Frame &mid,
                        const bench::Frame &c, const bench::Truth &t, const std::vector<uint16_t> &in) {
    Score s;
    s.frames = 1;
    size_t n = size_t(mid.w) * mid.h;
    s.pixels = double(n);
    for (size_t i = 0; i < n; i++) {
        int x = int(i % size_t(mid.w)), y = int(i / size_t(mid.w));
        // The frame made from the true motion: both frames' colours where both see the surface, else the one that does.
        double fromA[3], fromC[3];
        sampleAt(a, t.ax[i], t.ay[i], t.za[i], fromA);
        sampleAt(c, t.cx[i], t.cy[i], t.zc[i], fromC);
        double em = 0, ea = 0, eb = 0, ek = 0;
        for (int k = 0; k < 3; k++) {
            double truth = mid.rgb[i * 3 + k], ca = a.rgb[i * 3 + k], cc = c.rgb[i * 3 + k];
            double known = t.seen[i] == 3 ? 0.5 * (fromA[k] + fromC[k]) : t.seen[i] == 1 ? fromA[k]
                         : t.seen[i] == 2 ? fromC[k] : 0.5 * (ca + cc);
            em += std::fabs(made.px[i * 4 + k] * 255.0 - truth);
            ea += std::fabs(cc - truth);
            eb += std::fabs(0.5 * (ca + cc) - truth);
            ek += std::fabs(known - truth);
        }
        for (int r = 0; r < Regions; r++)
            if (in[i] & 1 << r)
                s.made[r] += em / 3, s.again[r] += ea / 3, s.mixed[r] += eb / 3, s.known[r] += ek / 3, s.count[r] += 1;
        // Where the texture changes within 2 pixels, a motion 2 pixels wrong shows.
        bool shows = false;
        const int around[4][2] = {{-2, 0}, {2, 0}, {0, -2}, {0, 2}};
        for (auto &o : around) {
            int qx = std::clamp(x + o[0], 0, mid.w - 1), qy = std::clamp(y + o[1], 0, mid.h - 1);
            for (int k = 0; k < 3; k++)
                shows |= std::abs(int(mid.rgb[(size_t(qy) * mid.w + qx) * 3 + k]) - int(mid.rgb[i * 3 + k])) >= 12;
        }
        if (shows && t.seen[i] == 3 && !(in[i] & (1 << RHud | 1 << ROverlay | 1 << RFlame))) {
            const float *d = selected.at(std::min(x / 2, selected.w - 1), std::min(y / 2, selected.h - 1));
            double ex = 2.0 * d[0] - (t.cx[i] - t.ax[i]), ey = 2.0 * d[1] - (t.cy[i] - t.ay[i]);
            double e = std::sqrt(ex * ex + ey * ey);
            s.motion += e, s.motionFar += e >= 2.0, s.motionCount += 1;
        }
    }
    return s;
}

static void printScore(const char *scene, const char *setting, const Score &s, double renderS, double generateS) {
    printf("bench %s %s:", scene, setting);
    for (int r = 0; r < Regions; r++) {
        double k = std::max(s.count[r], 1.0);
        printf("%s %s %.2f (repeat %.2f, blend %.2f, known motion %.2f) %.1f%%", r ? ";" : "", RegionNames[r], s.made[r] / k,
               s.again[r] / k, s.mixed[r] / k, s.known[r] / k, 100.0 * s.count[r] / std::max(s.pixels, 1.0));
    }
    printf("; motion off by %.2f px where it shows, %.1f%% by 2 px or more; %d frames, %d held, %d cut, lighting pass on "
           "%.0f%%", s.motion / std::max(s.motionCount, 1.0), 100.0 * s.motionFar / std::max(s.motionCount, 1.0), s.frames,
           s.held, s.cut, 100.0 * s.light / std::max(s.frames, 1));
    printf(", camera from depth on %.0f%% (its motion on %.0f%% of the picture), off by %.2f px on what stands still",
           100.0 * s.camera / std::max(s.frames, 1), 100.0 * s.cameraShare / std::max(s.frames, 1),
           s.cameraOff / std::max(s.cameraCount, 1.0));
    if (s.way[0] + s.way[1] + s.way[2])
        printf(", depth read as given in %d, turned over in %d, as said for want of an answer in %d", s.way[1], s.way[2],
               s.way[0]);
    if (renderS >= 0) printf("; drawn in %.1f s, made in %.1f s", renderS, generateS);
    printf("\n");
    fflush(stdout);
}

static double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// How the bench gives the generator each frame's depth buffer: not at all, reversed (1 near, 0 far), and at another size
// than the frame (as a game that draws its scene at one size and shows it at another), by the nearest pixel.
struct DepthGiven {
    bool given = true, reversed = false;
    bool flipped = false;  // given upside down (as a GL program's own framebuffer)
    int said = -1;         // what the host says: 1 upside down, 0 the right way up, -1 the truth
    int w = 0, h = 0;  // 0: the frame's size
    float far = 0;     // the depth buffer's far plane, when not the scene's own (a game with a near one)
    bool flat = false;  // every depth pixel `level`, NaN included: an empty copy, or one cleared after the scene
    float level = 0;
};

static Texture depthOf(const bench::Frame &f, const DepthGiven &how) {
    int w = how.w ? how.w : f.w, h = how.h ? how.h : f.h;
    Texture t(w, h, Format::RGBA32F);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int sx = std::min(int((x + 0.5f) * f.w / w), f.w - 1), sy = std::min(int((y + 0.5f) * f.h / h), f.h - 1);
            if (how.flipped) sy = f.h - 1 - sy;
            float d = f.depth[size_t(sy) * f.w + sx], v[4] = {how.reversed ? 1.0f - d : d, 0, 0, 1};
            if (how.flat) v[0] = how.level;
            t.store(x, y, v);
        }
    return t;
}

// Each scene drawn frame by frame: the generator gets the game's frames (0, 2, 4...), makes each frame halfway, and the
// made frame is measured against the true one between, from the `warm`-th made frame on (the first are made cold).
// Lab (FGCPU_LAB): each level's motion against the truth. On what stands still and both frames see, the full motion's
// error |2d - (c - a)| at every 4th pixel, in the centre (|u| < 0.4) and the sides, and the share off by 8 px or more;
// on what one frame sees, the error of that frame's sample.
static void labReport(const std::string &name, int k, Gen *gen, const bench::Frame &mid, const bench::Truth &t) {
    struct F { const char *label; const Texture *tex; int cell; const CameraModel *cam; };
    const F fs[] = {{"c32", &gen->labC32, 32, nullptr}, {"cam32", nullptr, 0, &gen->labCam32},
                    {"c16raw", &gen->labC16raw, 16, nullptr}, {"cam16", nullptr, 0, &gen->labCam16},
                    {"c16", &gen->labC16, 16, nullptr}, {"l2", &gen->labMid, 16, nullptr}, {"l1", &gen->labL1, 8, nullptr},
                    {"final", &gen->fields[gen->final_], 8, nullptr}, {"sel", &gen->selected, 2, nullptr}};
    double trueSum = 0, trueMax = 0, trueN = 0;
    std::string line;
    char buf[256];
    for (const F &f : fs) {
        double eC = 0, nC = 0, eS = 0, nS = 0, far = 0, eO = 0, nO = 0;
        for (int y = 2; y < t.h; y += 4)
            for (int x = 2; x < t.w; x += 4) {
                size_t i = size_t(y) * t.w + x;
                if (mid.flags[i] & (bench::Moving | bench::HudOpaque | bench::HudTranslucent) || !t.seen[i]) continue;
                // Where both frames see the surface, the motion is scored at its pair's middle (a + c) / 2, where the
                // search finds it, against half the way from a to c; elsewhere at the pixel.
                float qx = float(x) + 0.5f, qy = float(y) + 0.5f;
                if (t.seen[i] == 3) qx = 0.5f * (t.ax[i] + t.cx[i]), qy = 0.5f * (t.ay[i] + t.cy[i]);
                if (qx < 0 || qy < 0 || qx >= float(t.w) || qy >= float(t.h)) continue;
                float u = qx / float(t.w) * 2.0f - 1.0f, v = qy / float(t.h) * 2.0f - 1.0f;
                float dx, dy;
                if (f.tex) {
                    const float *d = f.tex->at(std::min(int(qx) / f.cell, f.tex->w - 1), std::min(int(qy) / f.cell, f.tex->h - 1));
                    dx = d[0], dy = d[1];
                } else {
                    CameraModel cm = *f.cam;
                    float2 g = evalCamera(cm, float2(u, v));
                    dx = g.x, dy = g.y;
                }
                float px = float(x) + 0.5f, py = float(y) + 0.5f;
                if (t.seen[i] == 3) {
                    double tx = t.cx[i] - t.ax[i], ty = t.cy[i] - t.ay[i];
                    double e = std::hypot(2.0 * dx - tx, 2.0 * dy - ty);
                    if (f.tex == &gen->labC32) trueSum += 0.5 * std::hypot(tx, ty), trueMax = std::max(trueMax, 0.5 * std::hypot(tx, ty)), trueN += 1;
                    (std::fabs(u) < 0.4f ? eC : eS) += e, (std::fabs(u) < 0.4f ? nC : nS) += 1, far += e >= 8.0;
                } else {
                    double e = t.seen[i] == 1 ? std::hypot(px - dx - t.ax[i], py - dy - t.ay[i])
                                              : std::hypot(px + dx - t.cx[i], py + dy - t.cy[i]);
                    eO += e, nO += 1;
                }
            }
        snprintf(buf, sizeof buf, " %s %.1f/%.1f (%.0f%%) one %.1f%s;", f.label, eC / std::max(nC, 1.0), eS / std::max(nS, 1.0),
                 100.0 * far / std::max(nC + nS, 1.0), eO / std::max(nO, 1.0),
                 f.cam ? (std::string(" conf ") + std::to_string(f.cam->conf).substr(0, 4)).c_str() : "");
        line += buf;
    }
    printf("lab %s %d: true half motion %.1f (max %.1f);%s\n", name.c_str(), k, trueSum / std::max(trueN, 1.0), trueMax,
           line.c_str());
    auto coef = [](const char *label, const CameraModel &m) {
        printf(" %s px %.1f %.1f %.1f %.1f %.1f py %.1f %.1f %.1f %.1f %.1f kx %.2f ky %.2f fov %.2f conf %.2f;", label,
               m.px[0], m.px[1], m.px[2], m.px[3], m.px[4], m.py[0], m.py[1], m.py[2], m.py[3], m.py[4], m.kx, m.ky, m.fov,
               m.conf);
    };
    printf("lab %s %d: models", name.c_str(), k);
    coef("cam32", gen->labCam32);
    coef("cam16", gen->labCam16);
    if (labMode == 2) coef("quad", labQuad);
    printf("\n");
    fflush(stdout);
}

static Score benchScene(const std::string &name, int w, int h, Setting setting, const char *settingName, bool wide,
                        bool hold, int frames, int warm, const std::string &dump, const DepthGiven &depthGiven) {
    bench::Scene scene = bench::makeScene(name);
    if (scene.name.empty()) {
        fprintf(stderr, "fgcpu: no scene %s\n", name.c_str());
        exit(1);
    }
    if (depthGiven.far > scene.nearZ) scene.farZ = depthGiven.far;
    if (getenv("FGCPU_FOVY")) scene.fovY = float(atof(getenv("FGCPU_FOVY")));
    bench::Renderer r(scene, w, h);
    r.threads = workers();
    Gen *gen = new Gen;
    gen->setting = setting;
    gen->wide = wide;
    gen->hold = hold;
    double renderS = 0, generateS = 0, t0 = now();
    bench::Frame prev = r.render(0);
    renderS += now() - t0;
    t0 = now();
    auto add = [&](const bench::Frame &f) {
        Texture d = depthOf(f, depthGiven);
        gen->addFrame(textureOf(f), depthGiven.given ? &d : nullptr, depthGiven.reversed,
                     depthGiven.said < 0 ? depthGiven.flipped : depthGiven.said == 1);
    };
    add(prev);
    generateS += now() - t0;
    Score total;
    for (int k = 1; k + 1 < frames; k += 2) {
        t0 = now();
        bench::Frame mid = r.render(float(k)), next = r.render(float(k + 1));
        bench::Truth truth = bench::truthOf(r, mid, prev, next);
        renderS += now() - t0;
        t0 = now();
        labTruth = &truth;
        labMode = getenv("FGCPU_ORACLE") ? atoi(getenv("FGCPU_ORACLE")) : 0;
        msl::labOracle = labMode == 1;
        msl::labCompose = getenv("FGCPU_COMPOSE") ? atoi(getenv("FGCPU_COMPOSE")) : 0;
        if (labMode == 2) labQuad = msl::labFitQuad(mid);
        add(next);
        if (getenv("FGCPU_TRUE_ALL")) {
            // 2: only where both frames see the surface.
            int trueAll = atoi(getenv("FGCPU_TRUE_ALL"));
            // The true motion in the field compose takes, everywhere a frame sees the surface: what the field could
            // give at best through this compose.
            gen->encode(All & ~ComposeStage, 0.5f);
            Texture &sel = gen->selected;
            for (int y = 0; y < sel.h; y++)
                for (int x = 0; x < sel.w; x++) {
                    int fx = std::min(2 * x + 1, w - 1), fy = std::min(2 * y + 1, h - 1);
                    size_t i = size_t(fy) * w + size_t(fx), c = (size_t(y) * sel.w + x) * 4;
                    if (!truth.seen[i] || (trueAll == 2 && truth.seen[i] != 3) ||
                        (mid.flags[i] & (bench::HudOpaque | bench::HudTranslucent)))
                        continue;
                    float2 d = labTrueAt(fx, fy);
                    sel.px[c] = d.x, sel.px[c + 1] = d.y;
                }
            gen->encode(ComposeStage, 0.5f);
        } else {
            gen->encode(All, 0.5f);
        }
        generateS += now() - t0;
        int made = (k + 1) / 2;
        if (made >= warm && getenv("FGCPU_LAB")) labReport(name, k, gen, mid, truth);
        if (made >= warm) {
            std::vector<uint16_t> in = regionsOf(mid, truth);
            Score s = scoreFrame(gen->output, gen->selected, prev, mid, next, truth, in);
            Totals t = gen->lastTotals();
            s.held = t.held, s.cut = t.cut;
            if (FG_LIGHT) s.light = gen->lit.px[0];
#if FG_DEPTH
            DepthCamera &m = gen->depthCamera;
            s.camera = gen->hasDepth[0] && gen->hasDepth[1] && m.conf > 0.5f;
            s.cameraShare = t.cameraShare;
            if (gen->hasDepth[0] && gen->hasDepth[1]) {
                // The model's motion at every 4th pixel of what stands still and both frames see, started from the truth.
                int a = gen->latest ^ 1;
                for (int y = 2; y < h; y += 4)
                    for (int x = 2; x < w; x += 4) {
                        size_t i = size_t(y) * w + x;
                        if (truth.seen[i] != 3 || (mid.flags[i] & (bench::Moving | bench::HudOpaque | bench::HudTranslucent))) continue;
                        float2 p(float(x) + 0.5f, float(y) + 0.5f), d(0.5f * (truth.cx[i] - truth.ax[i]), 0.5f * (truth.cy[i] - truth.ay[i]));
                        float2 got = depthCameraFlow(m, &gen->depth[a], p, d);
                        s.cameraOff += std::hypot(2.0f * got.x - (truth.cx[i] - truth.ax[i]), 2.0f * got.y - (truth.cy[i] - truth.ay[i]));
                        s.cameraCount += 1;
                    }
            }
            if (getenv("FGCPU_CAMERA")) {
                int kept = 0;
                double weight = 0;
                for (const CameraPoint &q : gen->points) kept += q.weight > 0.05f, weight += q.weight;
                fprintf(stderr, "%s %d: camera conf %.2f, %d points kept (weight %.1f), turn %.4f %.4f %.4f step %.4f %.4f %.4f "
                        "focal %.3f\n", name.c_str(), k, m.conf, kept, weight, m.rot[0], m.rot[1], m.rot[2], m.step[0], m.step[1],
                        m.step[2], m.focal);
            }
#endif
            if (FG_LIGHT && getenv("FGCPU_LIGHT")) fprintf(stderr, "%s %d: light %.2f, gain %.4f\n", name.c_str(), k, gen->lit.px[0], gen->lit.px[1]);
            total.add(s);
            if (!dump.empty()) {
                std::string base = dump + "/" + name + "-" + std::to_string(k);
                std::vector<uint8_t> rgb(size_t(w) * h * 3), err(rgb.size()), map(rgb.size());
                for (size_t i = 0; i < size_t(w) * h; i++) {
                    double e = 0;
                    for (int c = 0; c < 3; c++) {
                        rgb[i * 3 + c] = uint8_t(std::lround(std::fmin(std::fmax(gen->output.px[i * 4 + c], 0.0f), 1.0f) * 255.0f));
                        e += std::fabs(double(rgb[i * 3 + c]) - mid.rgb[i * 3 + c]);
                    }
                    uint8_t v = uint8_t(std::min(255.0, e * 2.0));
                    err[i * 3] = err[i * 3 + 1] = err[i * 3 + 2] = v;
                    // Regions: edges red, uncovered blue, foliage green, HUD and overlay yellow, flame orange, the rest the true frame
                    // dimmed.
                    uint16_t b = in[i];
                    int col[3] = {mid.rgb[i * 3] / 4, mid.rgb[i * 3 + 1] / 4, mid.rgb[i * 3 + 2] / 4};
                    if (b & 1 << RFoliage) col[1] = 200;
                    if (b & 1 << RUncovered) col[2] = 255;
                    if (b & 1 << REdges) col[0] = 255;
                    if (b & (1 << RHud | 1 << ROverlay)) col[0] = col[1] = 230, col[2] = 0;
                    if (b & 1 << RFlame) col[0] = 255, col[1] = 140, col[2] = 0;
                    for (int c = 0; c < 3; c++) map[i * 3 + c] = uint8_t(col[c]);
                }
                // The error of the frame made from the true motion (scoreFrame's `known`).
                std::vector<uint8_t> known(rgb.size());
                for (size_t i = 0; i < size_t(w) * h; i++) {
                    double fa[3], fc[3], e = 0;
                    sampleAt(prev, truth.ax[i], truth.ay[i], truth.za[i], fa);
                    sampleAt(next, truth.cx[i], truth.cy[i], truth.zc[i], fc);
                    for (int c = 0; c < 3; c++) {
                        double k = truth.seen[i] == 3 ? 0.5 * (fa[c] + fc[c]) : truth.seen[i] == 1 ? fa[c]
                                 : truth.seen[i] == 2 ? fc[c] : 0.5 * (prev.rgb[i * 3 + c] + next.rgb[i * 3 + c]);
                        e += std::fabs(k - mid.rgb[i * 3 + c]);
                    }
                    uint8_t v = uint8_t(std::min(255.0, e * 2.0));
                    known[i * 3] = v, known[i * 3 + 1] = truth.seen[i] == 3 ? v : 0, known[i * 3 + 2] = truth.seen[i] == 0 ? 255 : v;
                }
                writePNG(base + "-known.png", w, h, known);
                writePNG(base + "-" + settingName + "-made.png", w, h, rgb);
                writePNG(base + "-" + settingName + "-error.png", w, h, err);
                writePNG(base + "-truth.png", w, h, mid.rgb);
                writePNG(base + "-regions.png", w, h, map);
                writePNG(base + "-0-earlier.png", w, h, prev.rgb);
                writePNG(base + "-2-later.png", w, h, next.rgb);
            }
        }
        prev = std::move(next);
    }
#if FG_DEPTH
    if (depthGiven.given) {
        total.way[std::min(gen->way.choice, 2u)]++;
        if (getenv("FGCPU_WAY"))
            fprintf(stderr, "%s: depth way %u after %u votes, last %u points, %u as given, %u turned over\n", name.c_str(),
                    gen->way.choice, gen->way.checks, gen->way.points, gen->way.given, gen->way.turned);
    }
#endif
    delete gen;
    printScore(name.c_str(), settingName, total, renderS, generateS);
    return total;
}

int main(int argc, char **argv) {
    Gen *gen = new Gen;
    float at = 0.5f;
    bool fieldsOut = false;
    std::string out = "made";
    std::vector<const char *> inputs;
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--bench") {
            // fgcpu --bench [--size WxH] [--frames N] [--warm K] [--scenes a,b] [--setting S] [--no-wide] [--no-hold]
            //               [--no-depth] [--reversed-depth] [--depth-size WxH] [--far F] [--flipped-depth[-unsaid]]
            //               [--depth-said-flipped] [--depth-flat V|nan]
            //               [--dump DIR]
            int w = 1280, h = 720, frames = 13, warm = 3;
            std::string list, dump, settingName = "quality";
            Setting setting = Quality;
            bool wide = true, hold = true;
            DepthGiven depthGiven;
            for (i++; i < argc; i++) {
                std::string a = argv[i];
                if (a == "--size" && i + 1 < argc) sscanf(argv[++i], "%dx%d", &w, &h);
                else if (a == "--frames" && i + 1 < argc) frames = atoi(argv[++i]);
                else if (a == "--warm" && i + 1 < argc) warm = atoi(argv[++i]);
                else if (a == "--scenes" && i + 1 < argc) list = argv[++i];
                else if (a == "--dump" && i + 1 < argc) dump = argv[++i];
                else if (a == "--no-wide") wide = false;
                else if (a == "--no-hold") hold = false;
                else if (a == "--no-depth") depthGiven.given = false;
                else if (a == "--reversed-depth") depthGiven.reversed = true;
                else if (a == "--depth-size" && i + 1 < argc) sscanf(argv[++i], "%dx%d", &depthGiven.w, &depthGiven.h);
                else if (a == "--far" && i + 1 < argc) depthGiven.far = float(atof(argv[++i]));
                else if (a == "--flipped-depth") depthGiven.flipped = true;
                else if (a == "--flipped-depth-unsaid") depthGiven.flipped = true, depthGiven.said = 0;
                else if (a == "--depth-said-flipped") depthGiven.said = 1;
                else if (a == "--depth-flat" && i + 1 < argc)
                    depthGiven.flat = true, depthGiven.level = std::string(argv[++i]) == "nan" ? NAN : float(atof(argv[i]));
                else if (a == "--setting" && i + 1 < argc) {
                    settingName = argv[++i];
                    setting = settingName == "balanced" ? Balanced : settingName == "performance" ? Performance
                            : settingName == "199" ? S199 : settingName == "201" ? S201 : Quality;
                }
            }
            std::vector<std::string> names;
            if (list.empty()) names.assign(std::begin(bench::SceneNames), std::end(bench::SceneNames));
            for (size_t at2 = 0; !list.empty() && at2 <= list.size();) {
                size_t end = list.find(',', at2);
                if (end == std::string::npos) end = list.size();
                names.push_back(list.substr(at2, end - at2));
                at2 = end + 1;
            }
            Score all;
            for (const std::string &name : names)
                all.add(benchScene(name, w, h, setting, settingName.c_str(), wide, hold, frames, warm, dump, depthGiven));
            printScore("scenes", settingName.c_str(), all, -1, -1);
            return 0;
        }
        if (arg == "--check" && i + 1 < argc) {
            // A picture, or WxH for pictureTexture's made-up blocks (the app's check without a saved frame).
            Texture picture;
            unsigned w, h;
            if (sscanf(argv[++i], "%ux%u", &w, &h) == 2) {
                picture = Texture(int(w), int(h), Format::BGRA8);
                for (unsigned y = 0; y < h; y++)
                    for (unsigned x = 0; x < w; x++) {
                        uint32_t block = (x / 16) * 2654435761u ^ (y / 16) * 40503u;
                        uint32_t grain = (x * 73856093u) ^ (y * 19349663u);
                        float v[4] = {0, 0, 0, 1};
                        // Bytes 0-2 of the bitmap are B, G, R (32-bit little endian, alpha first).
                        for (int c = 0; c < 3; c++) v[2 - c] = float(((block >> (c * 8)) & 0xbf) + ((grain >> (c * 5)) & 0x3f)) / 255.0f;
                        picture.store(int(x), int(y), v);
                    }
            } else if (!readPPM(argv[i], picture)) {
                return 1;
            }
            check(picture);
            return 0;
        }
        if (arg == "--setting" && i + 1 < argc) {
            std::string s = argv[++i];
            gen->setting = s == "balanced" ? Balanced : s == "performance" ? Performance : s == "199" ? S199
                         : s == "201" ? S201 : Quality;
        } else if (arg == "--no-wide") gen->wide = false;
        else if (arg == "--no-hold") gen->hold = false;
        else if (arg == "--at" && i + 1 < argc) at = float(atof(argv[++i]));
        else if (arg == "--out" && i + 1 < argc) out = argv[++i];
        else if (arg == "--fields") fieldsOut = true;
        else inputs.push_back(argv[i]);
    }
    for (size_t i = 0; i < inputs.size(); i++) {
        Texture image;
        if (!readPPM(inputs[i], image)) {
            fprintf(stderr, "fgcpu: cannot read %s\n", inputs[i]);
            return 1;
        }
        gen->addFrame(image);
        if (i == 0) continue;
        gen->encode(All, at);
        Totals t = gen->lastTotals();
        printf("%zu: match %.4f, motion %.2f px, peak %.0f px, far %.3f%s%s; camera conf %.2f\n", i, t.cost, t.motion,
               t.peak, t.far, t.cut ? ", cut" : "", t.held ? ", held" : "", gen->camera.conf);
        writePPM(out + "-" + std::to_string(i) + ".ppm", gen->output);
        if (fieldsOut) {
            // The motion compose used, per 2x2 pixels: width, height, then (dx, dy) floats row by row.
            FILE *f = fopen((out + "-" + std::to_string(i) + ".field").c_str(), "wb");
            if (f) {
                const Texture &s = gen->selected;
                int dims[2] = {s.w, s.h};
                fwrite(dims, sizeof(int), 2, f);
                for (size_t k = 0; k < size_t(s.w) * s.h; k++) fwrite(&s.px[k * 4], sizeof(float), 2, f);
                fclose(f);
            }
        }
    }
    return 0;
}
