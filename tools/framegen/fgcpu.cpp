// FrameGen on the CPU: ios/Engine/FrameGen.m's kernels (compiled through msl_shim.h) driven as its encode:at:in:
// drives them, dispatch for dispatch. Reads frames as binary PPM, writes each made frame next to them.
//
//   fgcpu [--setting quality|balanced|performance|199|201] [--no-wide] [--no-hold] [--at 0.5] [--fields] --out PREFIX
//         a.ppm b.ppm...
//   fgcpu --check WxH|picture.ppm
//
// From the second frame on, the frame at `at` between each frame and the one before is made and written to
// PREFIX-<n>.ppm, with the search's totals on standard output; with --fields, the motion compose used too
// (PREFIX-<n>.field). --check runs the app's check (FrameGenerator's checkWithQueue, without the timing).
#include "msl_shim.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "framegen.inc"

using namespace msl;

static unsigned workers() {
    const char *v = getenv("FGCPU_THREADS");
    return v ? std::max(1, atoi(v)) : 4;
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
            std::barrier<> bar(tx * ty);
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

struct Totals { double cost, motion, far, peak; bool cut, held; };

struct Gen {
    Setting setting = Quality;
    bool wide = true, hold = true;
    unsigned W = 0, H = 0, cell = 0;
    Texture frames[2], feat[2][5], norm[2][5], coarse_[2], coarse32[2], mid, fields[3], selected, held[2], output;
    CameraModel camera{}, cameraZero{};
    int latest = 0, count = 0, past = -1, final_ = 0, coarseOut = 0, scratch[2] = {0, 0}, heldIndex = 0;
    bool heldValid = false, featDirty[2] = {false, false};
    atomic_uint totals[4][8];
    unsigned totalsIndex = 0, encodes = 0;

    void reset() {
        count = 0;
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
        }
        unsigned cw = (width + 15) / 16, ch = (height + 15) / 16;
        for (int i = 0; i < 2; i++) {
            coarse_[i] = Texture(cw, ch, Format::RGBA16F);
            coarse32[i] = Texture(feat[0][4].w, feat[0][4].h, Format::RGBA16F);
        }
        mid = Texture(cw, ch, Format::RG16F);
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
    void encodeFeatures(int slot) {
        Texture *f0 = &feat[slot][0], *fr = &frames[slot];
        grid(f0->w, f0->h, [&](uint2 gid) { featHalf(fr, f0, gid); });
        for (int level = 1; level < 5; level++) {
            Texture *src = &feat[slot][level - 1], *dst = &feat[slot][level];
            grid(dst->w, dst->h, [&](uint2 gid) { featDown(src, dst, gid); });
        }
#if FG_LIGHT
        // Each level set against the mean luminance of the level two coarser, into the other pyramid, which then takes
        // the first's place.
        for (int level = 0; level < 5; level++) {
            Texture *src = &feat[slot][level], *mean = &feat[slot][std::min(level + 2, 4)], *dst = &norm[slot][level];
            grid(dst->w, dst->h, [&](uint2 gid) { featNorm(src, mean, dst, gid); });
        }
        for (int level = 0; level < 5; level++) std::swap(feat[slot][level], norm[slot][level]);
#endif
        featDirty[slot] = false;
    }
    void addFrame(const Texture &image) {
        if (unsigned(image.w) != W || unsigned(image.h) != H) {
            reset();
            allocate(image.w, image.h);
        }
        int slot = latest ^ 1;
        frames[slot].px = image.px;
        featDirty[slot] = true;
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
        int propPasses32 = 2, propPasses16 = perf ? 1 : 2;
        float cellf = float(cell);
        if (featDirty[a]) encodeFeatures(a);
        if (featDirty[b]) encodeFeatures(b);
        Texture *pastT = past >= 0 ? &fields[past] : &selected;
        if (stages & Coarse) {
            totalsIndex = encodes++ % 4;
            for (int i = 0; i < 8; i++) totals[totalsIndex][i].v.store(0);
            totals[totalsIndex][4].v.store(coarse_[0].w * coarse_[0].h);
            totals[totalsIndex][5].v.store(hold);
            int n = 0;
            for (int i = 0; i < 3 && n < 2; i++)
                if (i != past) scratch[n++] = i;
            int c32 = 0;
            if (wide) {
                Search w = levelParams(4, 32, 32, cellf);
                w.temporal = past >= 0;
                w.flat = flat;
                coarseOn(&feat[a][4], &feat[b][4], &coarse_[0], pastT, &coarse32[0], w, cameraZero);
                fit(&coarse32[0], &feat[a][4]);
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
            p.farCost = FarCost;
            coarseOn(&feat[a][3], &feat[b][3], &coarse32[c32], pastT, &coarse_[0], p, wide ? camera : cameraZero);
            fit(&coarse_[0], &feat[a][3]);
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
#if FG_LIGHT
                Texture *ra = raw(a, level), *rb = raw(b, level);
                grid(dest->w, dest->h, [&](uint2 gid) { search(fa, fb, pr, pastT, dest, ra, rb, p, t, camera, gid); });
#else
                grid(dest->w, dest->h, [&](uint2 gid) { search(fa, fb, pr, pastT, dest, p, t, camera, gid); });
#endif
                prior = dest;
                priorCell = p.cell;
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
#if FG_LIGHT
            Texture *ra = raw(a, 0), *rb = raw(b, 0);
            grid(out->w, out->h, [&](uint2 gid) { refine(fa, fb, in, out, ra, rb, p, t, gid); });
#else
            grid(out->w, out->h, [&](uint2 gid) { refine(fa, fb, in, out, p, t, gid); });
#endif
            final_ = scratch[1];
            past = final_;
        }
        if (stages & SelectStage) {
            Select p = {cellf, 0, 0.002f, sharp, 0.75f, !heldValid, 0.004f, HoldFrames, flat, verify};
            Texture *fa = &feat[a][0], *fb = &feat[b][0], *fl = &fields[final_], *hb = &held[heldIndex],
                    *ho = &held[heldIndex ^ 1];
#if FG_LIGHT
            Texture *ra = raw(a, 0), *rb = raw(b, 0);
            grid(selected.w, selected.h, [&](uint2 gid) { choose(fa, fb, fl, &selected, hb, ho, ra, rb, p, gid); });
#else
            grid(selected.w, selected.h, [&](uint2 gid) { choose(fa, fb, fl, &selected, hb, ho, p, gid); });
#endif
            if (sharp) {
                heldIndex ^= 1;
                heldValid = true;
            } else {
                heldValid = false;
            }
        }
        if (stages & ComposeStage) {
            Compose p = {hold ? HoldCost : CutCost, sharp && heldValid, HoldFrames, at > 0.0f && at < 1.0f ? at : 0.5f};
            Texture *fa = &frames[a], *fb = &frames[b], *hl = &held[heldIndex];
            const uint *words = reinterpret_cast<const uint *>(t);
            grid(W, H, [&](uint2 gid) { compose(fa, fb, &selected, &output, hl, p, words, gid); });
        }
    }
    Totals lastTotals() {
        uint v[8];
        for (int i = 0; i < 8; i++) v[i] = totals[totalsIndex][i].v.load();
        Totals r{};
        if (!v[2]) return r;
        r.cost = v[0] / 1024.0 / v[2];
        r.motion = v[1] / 16.0 / v[2];
        r.cut = r.cost > CutCost;
        r.held = !r.cut && v[5] && r.cost > HoldCost;
        r.far = v[4] ? double(v[3]) / v[4] : 0;
        r.peak = v[7] / 16.0;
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
            gen->addFrame(frames[0]);
            gen->addFrame(frames[1]);
            gen->encode(All, 0.5f);
            gen->addFrame(frames[2]);
            gen->encode(All, 0.5f);
            gen->addFrame(frames[3]);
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

int main(int argc, char **argv) {
    Gen *gen = new Gen;
    float at = 0.5f;
    bool fieldsOut = false;
    std::string out = "made";
    std::vector<const char *> inputs;
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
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
