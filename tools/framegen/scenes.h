// Made-up 3D scenes whose truth is known exactly, for fgcpu --bench: a ray caster draws every frame of a camera and
// objects moving over time, and gives for each pixel of a frame its depth, what it shows, and where that surface is in
// the frames before and after, and whether it can be seen there. A frame generator given frames n-1 and n+1 is then
// measured against the true frame n where frame generation goes wrong: the edges of things that move, what one of the
// two frames does not show (uncovered, or out of the screen), thin foliage, the HUD and a flickering torch.
//
// Time is counted in frames of the bench: a game at 30 frames a second with x2 has a game frame every two of them.
// Colours are as a game shows them (8 bits, gamma 2.2); depths as its depth buffer holds them (0 near, 1 far).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace bench {

struct V3 {
    float x = 0, y = 0, z = 0;
};
inline V3 v3(float x, float y, float z) { return V3{x, y, z}; }
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator-(V3 a) { return {-a.x, -a.y, -a.z}; }
inline V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline V3 operator*(float s, V3 a) { return a * s; }
inline V3 operator*(V3 a, V3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline float len(V3 a) { return std::sqrt(dot(a, a)); }
inline V3 norm(V3 a) { return a * (1.0f / std::max(len(a), 1e-20f)); }
inline V3 mixv(V3 a, V3 b, float t) { return a + (b - a) * t; }
inline float clampf(float v, float lo, float hi) { return std::min(std::max(v, lo), hi); }
inline float smooth(float e0, float e1, float x) {
    float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// A rotation as its three columns: right, up and forward.
struct M3 {
    V3 c[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
};
inline V3 mul(const M3 &m, V3 v) { return m.c[0] * v.x + m.c[1] * v.y + m.c[2] * v.z; }
inline V3 mulT(const M3 &m, V3 v) { return {dot(m.c[0], v), dot(m.c[1], v), dot(m.c[2], v)}; }
inline M3 mul(const M3 &a, const M3 &b) { return M3{{mul(a, b.c[0]), mul(a, b.c[1]), mul(a, b.c[2])}}; }
// Yaw turns right (forward from +z towards +x), pitch looks up, roll tilts right; applied as yaw * pitch * roll.
inline M3 euler(float yaw, float pitch, float roll) {
    float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
    float cr = std::cos(roll), sr = std::sin(roll);
    M3 y{{{cy, 0, -sy}, {0, 1, 0}, {sy, 0, cy}}};
    M3 p{{{1, 0, 0}, {0, cp, -sp}, {0, sp, cp}}};
    M3 r{{{cr, -sr, 0}, {sr, cr, 0}, {0, 0, 1}}};
    return mul(mul(y, p), r);
}

struct Pose {
    M3 r;
    V3 t;
};
inline V3 apply(const Pose &p, V3 v) { return mul(p.r, v) + p.t; }
inline Pose compose(const Pose &parent, const Pose &child) {
    return Pose{mul(parent.r, child.r), mul(parent.r, child.t) + parent.t};
}

// A pose over time: a start, a steady motion, and a sway.
struct Motion {
    V3 at, velocity, swing;  // position: at + velocity t + swing sin(swingRate t + swingPhase)
    float swingRate = 0, swingPhase = 0;
    float yaw = 0, yawRate = 0, pitch = 0, roll = 0;
    float sway = 0, swayRate = 0, swayPhase = 0;  // pitch of sway sin(swayRate t + swayPhase), and swayRoll of it as roll
    float swayRoll = 0.6f;
    float spin = 0;                                // a roll per frame (a ball rolling)
    int parent = -1;                               // an object's index, Camera, or none
    Pose at_(float t) const {
        float s = std::sin(swayRate * t + swayPhase);
        V3 p = at + velocity * t + swing * std::sin(swingRate * t + swingPhase);
        return Pose{euler(yaw + yawRate * t, pitch + sway * s, roll + swayRoll * sway * s + spin * t), p};
    }
};
enum { Camera = -2 };

enum Kind { Box, Sphere, Quad, Cylinder };
struct Prim {
    Kind kind;
    V3 a, b;  // box: corners; sphere: centre; quad: corner; cylinder: base centre, b.y its height
    V3 u, v;  // quad: its two edges
    float r;  // sphere, cylinder: radius
    int material;
};

enum Tex { Paving, Brick, Rock, Grass, Plaster, Wood, Cloth, Leaves, Blades, Metal, Skin, DarkWood, Glow };
struct Material {
    Tex tex;
    V3 tint{1, 1, 1};
    bool foliage = false;  // alpha-tested, lit from both sides
};

// What a pixel shows (Frame::flags).
enum Flag : uint8_t { HudOpaque = 1, HudTranslucent = 2, Foliage = 4, Sky = 8, Effect = 16, Moving = 32 };

struct Object {
    Motion motion;
    std::vector<Prim> prims;
    bool moving = false;  // animated in itself (Flag Moving), not only seen from a moving camera
    V3 centre;            // bounding sphere, in its own space
    float radius = 0;
};

struct Light {
    V3 at;  // in the camera's space when attached
    V3 colour;
    float range;
    float flicker;  // how much it flickers, 0 to 1
    bool attached;
};

struct Scene {
    std::string name;
    Motion camera;
    float fovY = 1.05f, nearZ = 0.1f, farZ = 400.0f;
    std::vector<Material> materials;
    std::vector<Object> objects;
    std::vector<Light> lights;
    V3 sunDir = norm(v3(0.4f, 0.8f, -0.3f)), sunColour{1.6f, 1.5f, 1.3f}, ambient{0.35f, 0.38f, 0.45f};
    V3 fogColour{0.65f, 0.72f, 0.82f};
    float fogDensity = 0.004f, exposure = 1.0f;
    bool sky = true, hud = true, shadows = false;
    bool flame = false;  // a torch flame held in front of the camera, at flameAt in its space
    V3 flameAt;
    int frames = 13;  // frames drawn: game frames 0, 2, 4... and the true ones between
};

// ---- Hashes and noise ----
inline uint32_t hash3(int x, int y, int z) {
    uint32_t h = uint32_t(x) * 0x8da6b343u ^ uint32_t(y) * 0xd8163841u ^ uint32_t(z) * 0xcb1ab31fu;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h;
}
inline float rnd(int x, int y, int z) { return float(hash3(x, y, z) & 0xffffff) / float(0x1000000); }
inline float valueNoise(float x, float y, int seed) {
    float fx = std::floor(x), fy = std::floor(y);
    int ix = int(fx), iy = int(fy);
    float ax = x - fx, ay = y - fy;
    ax = ax * ax * ax * (ax * (ax * 6 - 15) + 10);
    ay = ay * ay * ay * (ay * (ay * 6 - 15) + 10);
    float a = rnd(ix, iy, seed), b = rnd(ix + 1, iy, seed), c = rnd(ix, iy + 1, seed), d = rnd(ix + 1, iy + 1, seed);
    return (a + (b - a) * ax) + ((c + (d - c) * ax) - (a + (b - a) * ax)) * ay;
}
// Octaves from `scale` metres down, each faded out once it is finer than the pixel's footprint (as a mipmap would).
inline float fbm(float x, float y, float scale, int octaves, float footprint, int seed) {
    float sum = 0, weight = 0.5f, total = 0, f = 1.0f / scale;
    for (int i = 0; i < octaves; i++, f *= 2.03f, weight *= 0.5f) {
        float keep = clampf(1.5f - f * footprint * 2.0f, 0.0f, 1.0f);
        sum += weight * (keep * valueNoise(x * f, y * f, seed + i * 17) + (1 - keep) * 0.5f);
        total += weight;
    }
    return sum / total;
}
// A line `width` wide at distance d, blurred over the footprint.
inline float line(float d, float width, float footprint) { return 1.0f - smooth(width * 0.5f, width * 0.5f + footprint, d); }

struct Surface {
    V3 albedo;
    float alpha = 1;
};

// The surface's colour at (u, v) metres on it; (s, q) are a card's own coordinates, 0 to 1.
inline Surface texture(const Material &m, float u, float v, float s, float q, float footprint, int id) {
    Surface out;
    switch (m.tex) {
    case Paving: {
        float cu = std::floor(u / 0.8f), cv = std::floor(v / 0.8f);
        float du = std::fabs(u - (cu + 0.5f) * 0.8f), dv = std::fabs(v - (cv + 0.5f) * 0.8f);
        float grout = 1.0f - line(0.4f - std::max(du, dv), 0.06f, footprint);
        float n = fbm(u, v, 0.35f, 5, footprint, 3);
        float tone = 0.8f + 0.35f * rnd(int(cu), int(cv), 5);
        out.albedo = mixv(v3(0.18f, 0.17f, 0.16f), v3(0.46f, 0.43f, 0.38f) * tone * (0.75f + 0.5f * n), grout);
        break;
    }
    case Brick: {
        float row = std::floor(v / 0.22f);
        float shift = (int(row) & 1) ? 0.225f : 0.0f;
        float col = std::floor((u + shift) / 0.45f);
        float du = std::fabs(u + shift - (col + 0.5f) * 0.45f) - 0.225f, dv = std::fabs(v - (row + 0.5f) * 0.22f) - 0.11f;
        float mortar = line(std::min(-du, -dv), 0.05f, footprint);
        float n = fbm(u, v, 0.12f, 4, footprint, 7);
        float tone = 0.75f + 0.45f * rnd(int(col), int(row), 11);
        out.albedo = mixv(v3(0.55f, 0.26f, 0.18f) * tone * (0.8f + 0.4f * n), v3(0.62f, 0.6f, 0.55f), mortar);
        break;
    }
    case Rock: {
        float n = fbm(u, v, 0.9f, 6, footprint, 13);
        float crack = line(std::fabs(fbm(u + 7, v, 0.6f, 3, footprint, 19) - 0.5f), 0.03f, footprint);
        out.albedo = mixv(v3(0.22f, 0.2f, 0.18f), v3(0.5f, 0.46f, 0.4f), n) * (1.0f - 0.6f * crack);
        break;
    }
    case Grass: {
        float n = fbm(u, v, 0.4f, 6, footprint, 23), fine = fbm(u, v, 0.05f, 3, footprint, 29);
        float dirt = smooth(0.55f, 0.7f, fbm(u, v, 3.0f, 3, footprint, 31));
        out.albedo = mixv(v3(0.18f, 0.32f, 0.08f) * (0.7f + 0.6f * fine), v3(0.35f, 0.27f, 0.17f), dirt) * (0.8f + 0.4f * n);
        break;
    }
    case Plaster: {
        float n = fbm(u, v, 1.2f, 4, footprint, 37);
        out.albedo = v3(0.68f, 0.63f, 0.54f) * (0.92f + 0.16f * n);
        break;
    }
    case Wood:
    case DarkWood: {
        float plank = std::floor(u / 0.15f);
        float gap = line(std::fabs(u - (plank + 0.5f) * 0.15f) - 0.075f, 0.01f, footprint);
        float grain = fbm(u * 6.0f, v * 0.3f, 0.5f, 4, footprint * 3.0f, 41 + int(plank));
        V3 base = m.tex == Wood ? v3(0.5f, 0.33f, 0.18f) : v3(0.2f, 0.12f, 0.07f);
        out.albedo = base * (0.75f + 0.5f * grain) * (1.0f - 0.7f * gap);
        break;
    }
    case Cloth: {
        float c = (int(std::floor(u / 0.08f)) + int(std::floor(v / 0.08f))) & 1;
        float stripe = line(std::fabs(std::fmod(std::fabs(v), 0.3f) - 0.15f), 0.04f, footprint);
        out.albedo = mixv(v3(0.12f, 0.22f, 0.5f) * (0.85f + 0.3f * c), v3(0.75f, 0.15f, 0.1f), stripe);
        break;
    }
    case Leaves: {
        // Leaves 7 to 12 cm long in 10 cm cells, two each, at random angles.
        out.alpha = 0;
        int cu = int(std::floor(u / 0.1f)), cv = int(std::floor(v / 0.1f));
        for (int j = -1; j <= 1 && out.alpha == 0; j++)
            for (int i = -1; i <= 1 && out.alpha == 0; i++)
                for (int k = 0; k < 2; k++) {
                    int x = cu + i, y = cv + j;
                    float cx = (x + rnd(x, y, id * 3 + k)) * 0.1f, cy = (y + rnd(x, y, id * 5 + k + 7)) * 0.1f;
                    float ang = rnd(x, y, k + 13) * 6.28f, len2 = 0.035f + 0.025f * rnd(x, y, k + 17);
                    float du = u - cx, dv = v - cy;
                    float a = du * std::cos(ang) + dv * std::sin(ang), b = -du * std::sin(ang) + dv * std::cos(ang);
                    if ((a * a) / (len2 * len2) + (b * b) / (len2 * len2 * 0.2f) < 1.0f) {
                        out.alpha = 1;
                        float tone = 0.6f + 0.6f * rnd(x, y, k + 23);
                        float vein = line(std::fabs(b), 0.004f, footprint);
                        out.albedo = v3(0.16f, 0.34f, 0.07f) * tone * (1.0f - 0.35f * vein);
                        break;
                    }
                }
        // A card's edges fade: no leaf is cut straight.
        float edge = std::min(std::min(s, 1 - s), std::min(q, 1 - q));
        if (edge < 0.04f && rnd(int(u * 50), int(v * 50), 3) > edge * 25.0f) out.alpha = 0;
        break;
    }
    case Blades: {
        // Blades of grass 2.5 cm apart, from the card's bottom (q = 0), each its own height and bend.
        out.alpha = 0;
        int cell = int(std::floor(u / 0.025f));
        for (int i = -2; i <= 2 && out.alpha == 0; i++) {
            int c = cell + i;
            float x0 = (c + 0.5f + 0.6f * (rnd(c, id, 1) - 0.5f)) * 0.025f;
            float top = 0.45f + 0.55f * rnd(c, id, 2), bend = (rnd(c, id, 3) - 0.5f) * 0.12f;
            float y = q / top;
            if (y >= 1.0f) continue;
            float x = x0 + bend * y * y, w = 0.011f * (1.0f - y) + 0.0015f;
            if (std::fabs(u - x) < w * 0.5f) {
                out.alpha = 1;
                out.albedo = mixv(v3(0.08f, 0.16f, 0.04f), v3(0.3f, 0.5f, 0.12f), y) * (0.75f + 0.5f * rnd(c, id, 4));
            }
        }
        break;
    }
    case Metal: {
        float n = fbm(u, v, 0.3f, 4, footprint, 47);
        float scratch = line(std::fabs(std::fmod(std::fabs(u * 0.7f + v * 0.3f), 0.21f) - 0.1f), 0.004f, footprint);
        out.albedo = v3(0.42f, 0.44f, 0.46f) * (0.8f + 0.3f * n) + v3(0.2f, 0.2f, 0.2f) * scratch;
        break;
    }
    case Skin:
        out.albedo = v3(0.78f, 0.56f, 0.45f) * (0.9f + 0.2f * fbm(u, v, 0.05f, 2, footprint, 53));
        break;
    case Glow:  // shines by itself (shade)
        out.albedo = v3(1.0f, 0.7f, 0.3f);
        break;
    }
    out.albedo = out.albedo * m.tint;
    return out;
}

// ---- Ray casting ----
struct Hit {
    float t = 1e30f;  // the camera's depth, the ray's direction having a forward part of 1
    int object = -1;
    V3 local, normal;  // the point in the object's space, and its normal there
    float u = 0, v = 0, s = 0, q = 0;
    int material = 0;
};

inline bool hitPrim(const Prim &p, V3 o, V3 d, float tmin, Hit &h, const Scene &sc, float footprintPerT, int id) {
    float t = 1e30f, u = 0, v = 0, s = 0, q = 0;
    V3 n;
    switch (p.kind) {
    case Sphere: {
        V3 oc = o - p.a;
        float a = dot(d, d), b = dot(oc, d), c = dot(oc, oc) - p.r * p.r, disc = b * b - a * c;
        if (disc < 0) return false;
        float sq = std::sqrt(disc);
        t = (-b - sq) / a;
        if (t < tmin) t = (-b + sq) / a;
        if (t < tmin || t >= h.t) return false;
        n = (o + d * t - p.a) * (1.0f / p.r);
        u = std::atan2(n.x, n.z) * p.r;
        v = std::asin(clampf(n.y, -1, 1)) * p.r;
        break;
    }
    case Box: {
        float tn = -1e30f, tf = 1e30f;
        int axis = 0;
        float oo[3] = {o.x, o.y, o.z}, dd[3] = {d.x, d.y, d.z}, lo[3] = {p.a.x, p.a.y, p.a.z}, hi[3] = {p.b.x, p.b.y, p.b.z};
        for (int i = 0; i < 3; i++) {
            if (std::fabs(dd[i]) < 1e-12f) {
                if (oo[i] < lo[i] || oo[i] > hi[i]) return false;
                continue;
            }
            float t1 = (lo[i] - oo[i]) / dd[i], t2 = (hi[i] - oo[i]) / dd[i];
            if (t1 > t2) std::swap(t1, t2);
            if (t1 > tn) tn = t1, axis = i;
            tf = std::min(tf, t2);
        }
        if (tn > tf || tf < tmin) return false;
        t = tn >= tmin ? tn : tf;
        if (t >= h.t) return false;
        V3 at = o + d * t;
        if (tn < tmin) {  // from inside: the far side
            float best = 1e30f;
            for (int i = 0; i < 3; i++)
                for (float side : {lo[i], hi[i]}) {
                    float e = std::fabs((&at.x)[i] - side);
                    if (e < best) best = e, axis = i;
                }
        }
        float c = (&at.x)[axis], mid = 0.5f * (lo[axis] + hi[axis]);
        n = V3{};
        (&n.x)[axis] = c > mid ? 1.0f : -1.0f;
        if (axis == 0) u = at.z, v = at.y;
        else if (axis == 1) u = at.x, v = at.z;
        else u = at.x, v = at.y;
        break;
    }
    case Quad: {
        V3 nn = cross(p.u, p.v);
        float den = dot(nn, d);
        if (std::fabs(den) < 1e-12f) return false;
        t = dot(nn, p.a - o) / den;
        if (t < tmin || t >= h.t) return false;
        V3 r = o + d * t - p.a;
        float uu = dot(p.u, p.u), vv = dot(p.v, p.v);
        s = dot(r, p.u) / uu;
        q = dot(r, p.v) / vv;
        if (s < 0 || s > 1 || q < 0 || q > 1) return false;
        u = s * std::sqrt(uu);
        v = q * std::sqrt(vv);
        n = norm(nn);
        const Material &m = sc.materials[p.material];
        if (m.tex == Leaves || m.tex == Blades) {
            float fp = footprintPerT * t;
            if (texture(m, u, v, s, q, fp, id).alpha < 0.5f) return false;
        }
        break;
    }
    case Cylinder: {
        float ox = o.x - p.a.x, oz = o.z - p.a.z;
        float a = d.x * d.x + d.z * d.z, b = ox * d.x + oz * d.z, c = ox * ox + oz * oz - p.r * p.r;
        float best = 1e30f;
        if (a > 1e-12f) {
            float disc = b * b - a * c;
            if (disc >= 0) {
                float sq = std::sqrt(disc);
                for (float tt : {(-b - sq) / a, (-b + sq) / a}) {
                    float y = o.y + d.y * tt;
                    if (tt >= tmin && tt < best && y >= p.a.y && y <= p.a.y + p.b.y) {
                        best = tt;
                        V3 at = o + d * tt;
                        n = norm(v3(at.x - p.a.x, 0, at.z - p.a.z));
                        u = std::atan2(n.x, n.z) * p.r;
                        v = y - p.a.y;
                    }
                }
            }
        }
        if (std::fabs(d.y) > 1e-12f)
            for (float cap : {p.a.y, p.a.y + p.b.y}) {
                float tt = (cap - o.y) / d.y;
                V3 at = o + d * tt;
                if (tt >= tmin && tt < best && (at.x - p.a.x) * (at.x - p.a.x) + (at.z - p.a.z) * (at.z - p.a.z) <= p.r * p.r) {
                    best = tt;
                    n = v3(0, cap > p.a.y ? 1.0f : -1.0f, 0);
                    u = at.x;
                    v = at.z;
                }
            }
        t = best;
        if (t >= h.t) return false;
        break;
    }
    }
    h.t = t;
    h.normal = n;
    h.local = o + d * t;
    h.u = u, h.v = v, h.s = s, h.q = q;
    h.material = p.material;
    return true;
}

struct View {
    Pose pose;
    float tanX, tanY;
    int w, h;
};

// Where a point is on the screen (pixel units, (0, 0) the top-left corner of the top-left pixel) and its depth.
inline bool project(const View &c, V3 world, float &sx, float &sy, float &z) {
    V3 v = mulT(c.pose.r, world - c.pose.t);
    z = v.z;
    if (z <= 1e-4f) return false;
    sx = (v.x / (z * c.tanX) + 1.0f) * 0.5f * float(c.w);
    sy = (1.0f - v.y / (z * c.tanY)) * 0.5f * float(c.h);
    return true;
}
inline bool projectDir(const View &c, V3 dir, float &sx, float &sy) {
    V3 v = mulT(c.pose.r, dir);
    if (v.z <= 1e-4f) return false;
    sx = (v.x / (v.z * c.tanX) + 1.0f) * 0.5f * float(c.w);
    sy = (1.0f - v.y / (v.z * c.tanY)) * 0.5f * float(c.h);
    return true;
}

// One drawn frame: what the game shows and its depth buffer, and for the truth, what each pixel's centre shows.
struct Frame {
    int w = 0, h = 0;
    float time = 0;
    std::vector<uint8_t> rgb;     // 3 a pixel, as shown
    std::vector<float> depth;     // the depth buffer: 0 near, 1 far (sky)
    std::vector<float> z;         // the camera's depth, infinite for the sky
    std::vector<uint16_t> id;     // object + 1, 0 for the sky
    std::vector<uint8_t> flags;   // Flag
    std::vector<V3> local;        // the point in its object's space (the sky: its direction)
    View cam;
};

struct Renderer {
    const Scene &sc;
    int w, h;
    std::vector<Pose> poses;  // each object's at the frame's time
    View cam;
    float time = 0;
    // Objects whose bounding sphere may cover each 16x16 tile.
    int tilesX = 0, tilesY = 0;
    std::vector<std::vector<int>> tiles;
    unsigned threads = 4;

    Renderer(const Scene &s, int width, int height) : sc(s), w(width), h(height) {}

    Pose objectPose(int i, float t) const {
        const Motion &m = sc.objects[size_t(i)].motion;
        Pose p = m.at_(t);
        if (m.parent == Camera) return compose(sc.camera.at_(t), p);
        if (m.parent >= 0) return compose(objectPose(m.parent, t), p);
        return p;
    }
    View cameraAt(float t) const {
        View c;
        c.pose = sc.camera.at_(t);
        c.tanY = std::tan(sc.fovY * 0.5f);
        c.tanX = c.tanY * float(w) / float(h);
        c.w = w, c.h = h;
        return c;
    }
    float lightScale(const Light &l, float t) const {
        // A flicker that changes every two frames (a game frame), smoothly in between.
        float k = t * 0.5f, f = std::floor(k), a = k - f;
        a = a * a * (3 - 2 * a);
        float r0 = rnd(int(f), 77, 1), r1 = rnd(int(f) + 1, 77, 1);
        return 1.0f + l.flicker * ((r0 + (r1 - r0) * a) * 2.0f - 1.0f);
    }

    void setTime(float t) {
        time = t;
        cam = cameraAt(t);
        poses.resize(sc.objects.size());
        for (size_t i = 0; i < sc.objects.size(); i++) poses[i] = objectPose(int(i), t);
        tilesX = (w + 15) / 16, tilesY = (h + 15) / 16;
        tiles.assign(size_t(tilesX) * tilesY, {});
        for (size_t i = 0; i < sc.objects.size(); i++) {
            const Object &o = sc.objects[i];
            V3 c = mulT(cam.pose.r, apply(poses[i], o.centre) - cam.pose.t);
            float r = o.radius;
            int x0 = 0, x1 = tilesX - 1, y0 = 0, y1 = tilesY - 1;
            if (c.z - r > sc.nearZ) {
                auto lo = [&](float a) { return a / (a < 0 ? c.z - r : c.z + r); };
                auto hi = [&](float a) { return a / (a > 0 ? c.z - r : c.z + r); };
                float nx0 = lo(c.x - r) / cam.tanX, nx1 = hi(c.x + r) / cam.tanX;
                float ny0 = lo(c.y - r) / cam.tanY, ny1 = hi(c.y + r) / cam.tanY;
                float px0 = (nx0 + 1) * 0.5f * w - 2, px1 = (nx1 + 1) * 0.5f * w + 2;
                float py0 = (1 - ny1) * 0.5f * h - 2, py1 = (1 - ny0) * 0.5f * h + 2;
                if (px1 < 0 || py1 < 0 || px0 > w || py0 > h) continue;
                x0 = std::max(0, int(px0) / 16), x1 = std::min(tilesX - 1, int(px1) / 16);
                y0 = std::max(0, int(py0) / 16), y1 = std::min(tilesY - 1, int(py1) / 16);
            } else if (c.z + r < sc.nearZ) {
                continue;
            }
            for (int y = y0; y <= y1; y++)
                for (int x = x0; x <= x1; x++) tiles[size_t(y) * tilesX + x].push_back(int(i));
        }
    }

    V3 rayDir(float sx, float sy) const {
        float nx = 2.0f * sx / float(w) - 1.0f, ny = 1.0f - 2.0f * sy / float(h);
        return mul(cam.pose.r, v3(nx * cam.tanX, ny * cam.tanY, 1.0f));
    }

    bool trace(V3 o, V3 d, const std::vector<int> &list, float tmin, float footprintPerT, Hit &h) const {
        for (int i : list) {
            const Object &obj = sc.objects[size_t(i)];
            const Pose &p = poses[size_t(i)];
            V3 lo = mulT(p.r, o - p.t), ld = mulT(p.r, d);
            V3 oc = lo - obj.centre;
            float a = dot(ld, ld), b = dot(oc, ld), c = dot(oc, oc) - obj.radius * obj.radius;
            if (c > 0 && (b > 0 || b * b < a * c)) continue;
            for (const Prim &pr : obj.prims)
                if (hitPrim(pr, lo, ld, tmin, h, sc, footprintPerT, i)) h.object = i;
        }
        return h.object >= 0;
    }
    bool shadowed(V3 at, V3 towards) const {
        for (size_t i = 0; i < sc.objects.size(); i++) {
            const Object &obj = sc.objects[i];
            const Pose &p = poses[i];
            V3 lo = mulT(p.r, at - p.t), ld = mulT(p.r, towards);
            V3 oc = lo - obj.centre;
            float b = dot(oc, ld), c = dot(oc, oc) - obj.radius * obj.radius;
            if (c > 0 && (b > 0 || b * b < c)) continue;
            Hit h;
            h.t = 1e30f;
            for (const Prim &pr : obj.prims)
                if (pr.kind != Quad || !sc.materials[pr.material].foliage)
                    if (hitPrim(pr, lo, ld, 0.02f, h, sc, 0.0f, int(i))) return true;
        }
        return false;
    }

    V3 skyColour(V3 d) const {
        d = norm(d);
        float up = clampf(d.y, -0.2f, 1.0f);
        V3 c = mixv(v3(0.75f, 0.8f, 0.88f), v3(0.3f, 0.48f, 0.82f), std::sqrt(std::max(up, 0.0f)));
        if (d.y > 0.02f) {
            float k = 40.0f / d.y;
            float cl = smooth(0.5f, 0.75f, fbm(d.x * k, d.z * k, 60.0f, 5, 0.0f, 61));
            c = mixv(c, v3(0.95f, 0.95f, 0.97f), cl * smooth(0.02f, 0.2f, d.y));
        }
        float sun = dot(d, sc.sunDir);
        if (sun > 0.9995f) c = v3(4, 3.8f, 3.4f);
        return c;
    }

    // A sample's colour, before the tone curve; the flame's share comes back in `effect`.
    V3 shade(float sx, float sy, Hit *centre, float *effect) const {
        V3 d = rayDir(sx, sy);
        int tx = std::min(int(sx) / 16, tilesX - 1), ty = std::min(int(sy) / 16, tilesY - 1);
        float footprintPerT = len(d) * 2.0f * cam.tanY / float(h);
        Hit hit;
        trace(cam.pose.t, d, tiles[size_t(std::max(ty, 0)) * tilesX + std::max(tx, 0)], sc.nearZ, footprintPerT, hit);
        V3 colour;
        if (hit.object < 0) {
            colour = sc.sky ? skyColour(d) : sc.fogColour;
        } else {
            const Pose &p = poses[size_t(hit.object)];
            V3 world = cam.pose.t + d * hit.t, n = norm(mul(p.r, hit.normal));
            if (dot(n, d) > 0) n = -n;
            const Material &m = sc.materials[size_t(hit.material)];
            float dist = hit.t * len(d);
            float fp = footprintPerT * hit.t / std::max(std::fabs(dot(n, norm(d))), 0.25f);
            Surface s = texture(m, hit.u, hit.v, hit.s, hit.q, fp, hit.object);
            V3 light = sc.ambient;
            float sun = dot(n, sc.sunDir);
            if (m.foliage) sun = std::fabs(sun) * 0.8f;
            if (sun > 0 && (!sc.shadows || !shadowed(world + n * 0.01f, sc.sunDir))) light = light + sc.sunColour * sun;
            for (const Light &l : sc.lights) {
                V3 at = l.attached ? apply(cam.pose, l.at) : l.at;
                V3 to = at - world;
                float dl = len(to);
                float lam = dot(n, to * (1.0f / dl));
                if (m.foliage) lam = std::fabs(lam);
                if (lam > 0) light = light + l.colour * (lightScale(l, time) * lam / (1.0f + dl * dl / (l.range * l.range)));
            }
            colour = m.tex == Glow ? s.albedo * 2.5f : s.albedo * light;
            float fog = 1.0f - std::exp(-sc.fogDensity * dist);
            colour = mixv(colour, sc.fogColour, fog);
        }
        if (centre) *centre = hit;
        if (effect) *effect = 0;
        if (sc.flame) {
            // A flame drawn over whatever is behind it (it writes no depth), its shape changing with time.
            V3 dv = mulT(cam.pose.r, d);
            float t = sc.flameAt.z / dv.z;
            if (t < hit.t) {
                float x = (dv.x * t - sc.flameAt.x) / 0.07f, y = (dv.y * t - sc.flameAt.y) / 0.16f;  // y up from the base
                if (y > -0.2f && y < 1.2f && std::fabs(x) < 1.2f) {
                    float wob = 0.25f * (valueNoise(y * 3.0f - time * 1.7f, time * 0.9f, 71) - 0.5f);
                    float width = 0.9f * std::sqrt(std::max(0.0f, 1.0f - y)) * (y < 0 ? 1.0f + y * 5.0f : 1.0f);
                    float body = 1.0f - smooth(width * 0.6f, width, std::fabs(x - wob * y));
                    float flick = 0.55f + 0.45f * valueNoise(x * 4.0f, y * 5.0f - time * 2.3f, 73);
                    float f = clampf(body * flick * (1.2f - y * 0.6f), 0.0f, 1.0f);
                    colour = colour + v3(3.0f, 1.5f, 0.45f) * f;
                    if (effect) *effect = f;
                }
            }
        }
        return colour;
    }

    static uint8_t toByte(float linear, float exposure) {
        float c = 1.0f - std::exp(-std::max(linear, 0.0f) * exposure * 1.4f);
        return uint8_t(std::lround(std::pow(c, 1.0f / 2.2f) * 255.0f));
    }

    void hud(Frame &f) const {
        auto put = [&](int x, int y, V3 c, float alpha, uint8_t flag) {
            if (x < 0 || y < 0 || x >= w || y >= h) return;
            size_t i = size_t(y) * w + x;
            for (int k = 0; k < 3; k++)
                f.rgb[i * 3 + k] = uint8_t(std::lround(f.rgb[i * 3 + k] * (1 - alpha) + (&c.x)[k] * 255.0f * alpha));
            // Drawn over whole, or see-through (a shadow, an outline, the map): what is under it still shows.
            uint8_t kind = flag == HudOpaque && alpha >= 0.99f ? HudOpaque : HudTranslucent;
            if (!(f.flags[i] & HudOpaque) || kind == HudOpaque) f.flags[i] = uint8_t((f.flags[i] & ~(HudOpaque | HudTranslucent)) | kind);
        };
        float u = float(h) / 720.0f;
        // A translucent map at the top right, with lines on it.
        int mx0 = int(w - 220 * u), my0 = int(20 * u), ms = int(180 * u);
        for (int y = my0; y < my0 + ms; y++)
            for (int x = mx0; x < mx0 + ms; x++) {
                bool ln = ((x - mx0) * 7 + (y - my0) * 3) % int(37 * u + 1) < 2 || (x - mx0 + 2 * (y - my0)) % int(53 * u + 1) < 2;
                if (ln) put(x, y, v3(0.9f, 0.85f, 0.6f), 0.85f, HudTranslucent);
                else put(x, y, v3(0.05f, 0.07f, 0.1f), 0.45f, HudTranslucent);
            }
        // A health bar at the bottom left: a dark frame, red for 70%.
        int bx = int(40 * u), by = int(h - 60 * u), bw = int(280 * u), bh = int(18 * u);
        for (int y = by; y < by + bh; y++)
            for (int x = bx; x < bx + bw; x++) {
                bool frame = x < bx + 2 || y < by + 2 || x >= bx + bw - 2 || y >= by + bh - 2;
                put(x, y, frame ? v3(0.05f, 0.05f, 0.05f) : x < bx + bw * 0.7f ? v3(0.8f, 0.1f, 0.08f) : v3(0.2f, 0.05f, 0.05f), 1.0f,
                    HudOpaque);
            }
        // Two lines of text at the top left: 5x7 glyphs of a made-up font, white with a dark shadow.
        int scale = std::max(1, int(2 * u));
        for (int line2 = 0; line2 < 2; line2++)
            for (int g = 0; g < 14; g++) {
                if (g == 5 || g == 9) continue;  // spaces
                int gx = int(40 * u) + g * 6 * scale, gy = int(30 * u) + line2 * 10 * scale;
                for (int r = 0; r < 7; r++)
                    for (int c = 0; c < 5; c++) {
                        if (!(hash3(g, r * 5 + c, line2 + 91) & 1) && r != 0) continue;
                        for (int yy = 0; yy < scale; yy++)
                            for (int xx = 0; xx < scale; xx++) {
                                put(gx + c * scale + xx + 1, gy + r * scale + yy + 1, v3(0, 0, 0), 0.8f, HudOpaque);
                                put(gx + c * scale + xx, gy + r * scale + yy, v3(0.95f, 0.95f, 0.9f), 1.0f, HudOpaque);
                            }
                    }
            }
        // A crosshair.
        int cx = w / 2, cy = h / 2, arm = int(12 * u);
        for (int k = -arm; k <= arm; k++)
            for (int t = -1; t <= 1; t++) {
                if (std::abs(k) < 4) continue;
                put(cx + k, cy + t, t == 0 ? v3(1, 1, 1) : v3(0.1f, 0.1f, 0.1f), t == 0 ? 1.0f : 0.6f, HudOpaque);
                put(cx + t, cy + k, t == 0 ? v3(1, 1, 1) : v3(0.1f, 0.1f, 0.1f), t == 0 ? 1.0f : 0.6f, HudOpaque);
            }
    }

    Frame render(float t) {
        setTime(t);
        Frame f;
        f.w = w, f.h = h, f.time = t, f.cam = cam;
        size_t n = size_t(w) * h;
        f.rgb.assign(n * 3, 0);
        f.depth.assign(n, 1.0f);
        f.z.assign(n, INFINITY);
        f.id.assign(n, 0);
        f.flags.assign(n, 0);
        f.local.assign(n, V3{});
        unsigned k = std::min(threads, unsigned(h));
        std::vector<std::thread> ts;
        for (unsigned j = 0; j < k; j++)
            ts.emplace_back([&, j] {
                for (int y = int(j); y < h; y += int(k))
                    for (int x = 0; x < w; x++) {
                        size_t i = size_t(y) * w + x;
                        Hit hit;
                        float eff = 0, e = 0;
                        V3 sum;
                        // Four samples a pixel (a rotated grid); depth and the truth at its centre.
                        const float off[4][2] = {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.625f, 0.875f}, {0.125f, 0.625f}};
                        for (int s = 0; s < 4; s++) {
                            sum = sum + shade(float(x) + off[s][0], float(y) + off[s][1], nullptr, &e);
                            eff += e * 0.25f;
                        }
                        shade(float(x) + 0.5f, float(y) + 0.5f, &hit, nullptr);
                        for (int c = 0; c < 3; c++) f.rgb[i * 3 + c] = toByte((&sum.x)[c] * 0.25f, sc.exposure);
                        uint8_t fl = eff > 0.05f ? Effect : 0;
                        if (hit.object >= 0) {
                            const Object &o = sc.objects[size_t(hit.object)];
                            f.z[i] = hit.t;
                            f.depth[i] = clampf(sc.farZ / (sc.farZ - sc.nearZ) * (1.0f - sc.nearZ / hit.t), 0.0f, 1.0f);
                            f.id[i] = uint16_t(hit.object + 1);
                            f.local[i] = hit.local;
                            if (sc.materials[size_t(hit.material)].foliage) fl |= Foliage;
                            if (o.moving) fl |= Moving;
                        } else {
                            fl |= Sky;
                            f.local[i] = norm(rayDir(float(x) + 0.5f, float(y) + 0.5f));
                        }
                        f.flags[i] = fl;
                    }
            });
        for (auto &th : ts) th.join();
        if (sc.hud) hud(f);
        return f;
    }

    // Where pixel i of frame f is at time t, with the camera's depth there (infinite for the sky).
    bool whereAt(const Frame &f, size_t i, const View &c, float t, float &sx, float &sy, float &z) const {
        if (f.flags[i] & (HudOpaque | HudTranslucent)) {
            sx = float(i % size_t(f.w)) + 0.5f, sy = float(i / size_t(f.w)) + 0.5f, z = 0;
            return true;
        }
        if (!f.id[i]) {
            z = INFINITY;
            return projectDir(c, f.local[i], sx, sy);
        }
        return project(c, apply(objectPose(int(f.id[i]) - 1, t), f.local[i]), sx, sy, z);
    }
};

// For each pixel of the true frame between two others: where its surface is in each (pixel units) and whether it is seen
// there, from their depths.
struct Truth {
    int w = 0, h = 0;
    std::vector<float> ax, ay, cx, cy;
    std::vector<float> za, zc;  // the camera's depth of the surface in each (infinite for the sky, 0 for the HUD)
    std::vector<uint8_t> seen;  // bit 0: in the earlier frame, bit 1: in the later
};

// Whether a pixel of `other` shows the surface at depth z (the sky when infinite, the HUD when 0).
inline bool sameSurface(const Frame &other, size_t i, float z) {
    if (other.flags[i] & (HudOpaque | HudTranslucent)) return z == 0;
    float oz = other.z[i];
    return std::isinf(z) ? std::isinf(oz) : std::fabs(oz - z) <= 0.01f * z + 0.02f;
}

inline bool seenIn(const Frame &other, float sx, float sy, float z, bool sky) {
    if (sx < 0 || sy < 0 || sx >= float(other.w) || sy >= float(other.h)) return false;
    // Any of the four pixels around the point showing the same surface (depth within 1%), or the sky for the sky, and
    // not under the HUD there.
    int x0 = int(std::floor(sx - 0.5f)), y0 = int(std::floor(sy - 0.5f));
    for (int j = 0; j < 2; j++)
        for (int i = 0; i < 2; i++) {
            int x = std::clamp(x0 + i, 0, other.w - 1), y = std::clamp(y0 + j, 0, other.h - 1);
            if (other.flags[size_t(y) * other.w + x] & (HudOpaque | HudTranslucent)) continue;
            float oz = other.z[size_t(y) * other.w + x];
            if (sky ? std::isinf(oz) : std::fabs(oz - z) <= 0.01f * z + 0.02f) return true;
        }
    return false;
}

inline Truth truthOf(const Renderer &r, const Frame &mid, const Frame &a, const Frame &c) {
    Truth t;
    t.w = mid.w, t.h = mid.h;
    size_t n = size_t(mid.w) * mid.h;
    t.ax.resize(n), t.ay.resize(n), t.cx.resize(n), t.cy.resize(n), t.za.resize(n), t.zc.resize(n), t.seen.assign(n, 0);
    for (size_t i = 0; i < n; i++) {
        bool hud = mid.flags[i] & (HudOpaque | HudTranslucent), sky = !mid.id[i];
        uint8_t seen = 0;
        if (r.whereAt(mid, i, a.cam, a.time, t.ax[i], t.ay[i], t.za[i]) && (hud || seenIn(a, t.ax[i], t.ay[i], t.za[i], sky)))
            seen |= 1;
        if (r.whereAt(mid, i, c.cam, c.time, t.cx[i], t.cy[i], t.zc[i]) && (hud || seenIn(c, t.cx[i], t.cy[i], t.zc[i], sky)))
            seen |= 2;
        t.seen[i] = seen;
    }
    return t;
}

// ---- The scenes ----
struct Builder {
    Scene s;
    int material(Tex t, V3 tint = {1, 1, 1}, bool foliage = false) {
        s.materials.push_back(Material{t, tint, foliage});
        return int(s.materials.size()) - 1;
    }
    int object(Motion m, std::vector<Prim> prims, bool moving = false) {
        Object o;
        o.motion = m;
        o.prims = std::move(prims);
        o.moving = moving;
        // A bounding sphere around the primitives' bounding boxes.
        V3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
        auto grow = [&](V3 p) {
            lo = v3(std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z));
            hi = v3(std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z));
        };
        for (const Prim &p : o.prims) {
            switch (p.kind) {
            case Box: grow(p.a), grow(p.b); break;
            case Sphere: grow(p.a - v3(p.r, p.r, p.r)), grow(p.a + v3(p.r, p.r, p.r)); break;
            case Quad: grow(p.a), grow(p.a + p.u), grow(p.a + p.v), grow(p.a + p.u + p.v); break;
            case Cylinder:
                grow(p.a - v3(p.r, 0, p.r)), grow(p.a + v3(p.r, p.b.y, p.r));
                break;
            }
        }
        o.centre = (lo + hi) * 0.5f;
        o.radius = len(hi - lo) * 0.5f + 0.01f;
        s.objects.push_back(std::move(o));
        return int(s.objects.size()) - 1;
    }
    static Motion still(V3 at, float yaw = 0) {
        Motion m;
        m.at = at;
        m.yaw = yaw;
        return m;
    }
    static Prim box(V3 lo, V3 hi, int mat) { return Prim{Box, lo, hi, {}, {}, 0, mat}; }
    static Prim sphere(V3 c, float r, int mat) { return Prim{Sphere, c, {}, {}, {}, r, mat}; }
    static Prim quad(V3 corner, V3 u, V3 v, int mat) { return Prim{Quad, corner, {}, u, v, 0, mat}; }
    static Prim cylinder(V3 base, float r, float height, int mat) { return Prim{Cylinder, base, v3(0, height, 0), {}, {}, r, mat}; }

    // A tree: a trunk and crossed cards of leaves swaying in the wind.
    void tree(V3 at, float height, float crown, int bark, int leaves, int seed) {
        object(still(at), {cylinder(v3(0, 0, 0), 0.22f, height, bark)});
        for (int k = 0; k < 3; k++) {
            Motion m = still(at + v3(0, height - 0.3f, 0), k * 1.05f + seed);
            m.sway = 0.03f, m.swayRate = 0.05f + 0.01f * k, m.swayPhase = seed + k * 2.1f;
            object(m, {quad(v3(-crown * 0.5f, 0, 0), v3(crown, 0, 0), v3(0, crown, 0), leaves)}, true);
        }
    }

    void courtyard(bool character) {
        int paving = material(Paving), brick = material(Brick), plaster = material(Plaster), wood = material(Wood);
        int bark = material(DarkWood), leaves = material(Leaves, {1, 1, 1}, true), rock = material(Rock),
            metal = material(Metal);
        object(still({}), {quad(v3(-40, 0, -40), v3(0, 0, 80), v3(80, 0, 0), paving)});
        object(still({}), {box(v3(-30, 0, 30), v3(30, 7, 31), brick), box(v3(-30, 0, -31), v3(30, 7, -30), brick)});
        object(still({}), {box(v3(30, 0, -31), v3(31, 7, 31), brick), box(v3(-31, 0, -31), v3(-30, 7, 31), brick)});
        object(still({}), {box(v3(-12, 0, 26), v3(-4, 4, 30), plaster), box(v3(6, 0, 27), v3(14, 5, 30), plaster)});
        const float pillars[][2] = {{-2.2f, 3.5f}, {-4, 6}, {3, 8}, {-9, 13}, {8, 15}, {0.5f, 20}, {-14, 22}, {13, 24}, {5, 4.5f}};
        for (auto &p : pillars) object(still(v3(p[0], 0, p[1])), {cylinder(v3(0, 0, 0), 0.45f, 5, plaster),
                                                                  box(v3(-0.6f, 5, -0.6f), v3(0.6f, 5.4f, 0.6f), plaster)});
        object(still(v3(2, 0, 6)), {box(v3(-0.5f, 0, -0.5f), v3(0.5f, 1, 0.5f), wood)});
        object(still(v3(-6, 0, 10), 0.4f), {box(v3(-0.6f, 0, -0.6f), v3(0.6f, 1.2f, 0.6f), wood)});
        object(still(v3(5, 0, 12), 0.2f), {box(v3(-0.5f, 0, -0.5f), v3(0.5f, 1, 0.5f), wood), box(v3(-0.4f, 1, -0.4f), v3(0.4f, 1.8f, 0.4f), metal)});
        object(still(v3(-3, 0, 12)), {box(v3(-0.5f, 0, -0.5f), v3(0.5f, 0.6f, 0.5f), rock), sphere(v3(0, 1.2f, 0), 0.6f, rock)});
        tree(v3(10, 0, 10), 3.2f, 3.4f, bark, leaves, 1);
        tree(v3(-12, 0, 17), 3.6f, 3.8f, bark, leaves, 2);
        tree(v3(17, 0, 21), 3.4f, 3.6f, bark, leaves, 3);
        if (!character) return;
        // Someone walking across, arms and legs swinging, and a ball rolling the other way.
        int cloth = material(Cloth), skin = material(Skin);
        Motion body = still(v3(-2.6f, 0, 5.5f), 1.5708f);
        body.velocity = v3(0.09f, 0, 0);
        body.swing = v3(0, 0.03f, 0), body.swingRate = 0.5f;
        int who = object(body, {box(v3(-0.25f, 0.9f, -0.14f), v3(0.25f, 1.5f, 0.14f), cloth),
                                sphere(v3(0, 1.72f, 0), 0.15f, skin)}, true);
        for (int k = 0; k < 4; k++) {
            bool leg = k < 2;
            float side = (k & 1) ? 1.0f : -1.0f;
            Motion m = still(v3(side * (leg ? 0.1f : 0.22f), leg ? 0.9f : 1.45f, 0));
            m.parent = who;
            // A limb swinging forward and back about its top: pitch, about the body's own x axis (across it).
            m.swayRate = 0.25f, m.swayPhase = (leg == (side > 0)) ? 0.0f : 3.14159f;
            m.sway = 0.45f, m.swayRoll = 0;
            object(m, {box(v3(-0.07f, leg ? -0.9f : -0.6f, -0.07f), v3(0.07f, 0, 0.07f), leg ? cloth : skin)}, true);
        }
        Motion ball = still(v3(3, 0.4f, 10));
        ball.velocity = v3(-0.05f, 0, 0);
        ball.spin = -0.05f / 0.4f;  // about z, rolling without slipping
        object(ball, {sphere(v3(0, 0, 0), 0.4f, material(Cloth, v3(1.2f, 1.1f, 0.6f)))}, true);
    }
};

inline Scene makeScene(const std::string &name) {
    Builder b;
    Scene &s = b.s;
    s.name = name;
    if (name == "pan" || name == "fastturn" || name == "strafe" || name == "crossing") {
        b.courtyard(name == "crossing");
        s.camera.at = v3(0, 1.7f, -3);
        if (name == "pan") {
            // A steady turn, about 50 pixels a game frame at 1280x720, looking a little up and down.
            s.camera.yaw = -0.35f, s.camera.yawRate = 0.04f;
            s.camera.pitch = 0.02f;
            s.camera.swing = v3(0, 0.02f, 0), s.camera.swingRate = 0.3f;
        } else if (name == "fastturn") {
            // A fast turn: about 190 pixels a game frame.
            s.camera.yaw = -0.6f, s.camera.yawRate = 0.15f;
        } else if (name == "strafe") {
            // Sideways steps: near pillars cross the far walls, uncovering what they hid.
            s.camera.at = v3(-2.5f, 1.6f, -1);
            s.camera.velocity = v3(0.08f, 0, 0);
            s.camera.yaw = 0.08f;
            s.hud = false;
        } else {
            s.camera.at = v3(0, 1.7f, -1.5f);
            s.camera.yaw = -0.05f, s.camera.yawRate = 0.002f;
            s.shadows = true;
        }
    } else if (name == "walk") {
        // Walking down a corridor: what is near the edges and the floor moves fast, the far end hardly.
        int brick = b.material(Brick), paving = b.material(Paving), plaster = b.material(Plaster), wood = b.material(Wood);
        b.object(Builder::still({}), {Builder::quad(v3(-2, 0, -5), v3(0, 0, 70), v3(4, 0, 0), paving),
                                      Builder::quad(v3(-2, 3.2f, -5), v3(4, 0, 0), v3(0, 0, 70), plaster)});
        b.object(Builder::still({}), {Builder::box(v3(-2.6f, 0, -5), v3(-2, 3.2f, 65), brick),
                                      Builder::box(v3(2, 0, -5), v3(2.6f, 3.2f, 65), brick),
                                      Builder::box(v3(-2, 0, 64), v3(2, 3.2f, 65), plaster)});
        for (int k = 0; k < 15; k++) {
            float z = 1.0f + 4.0f * k;
            b.object(Builder::still(v3(0, 0, z)), {Builder::box(v3(-2.05f, 0, -0.3f), v3(-1.7f, 3.2f, 0.3f), plaster),
                                                    Builder::box(v3(1.7f, 0, -0.3f), v3(2.05f, 3.2f, 0.3f), plaster)});
            if (k % 3 == 1)
                b.object(Builder::still(v3(k % 2 ? 1.2f : -1.2f, 0, z + 2), 0.3f * k),
                         {Builder::box(v3(-0.4f, 0, -0.4f), v3(0.4f, 0.8f, 0.4f), wood)});
        }
        s.lights.push_back(Light{v3(0, 3.0f, 10), v3(2.5f, 2.2f, 1.8f), 6, 0, false});
        s.lights.push_back(Light{v3(0, 3.0f, 26), v3(2.5f, 2.2f, 1.8f), 6, 0, false});
        s.sky = false;
        s.ambient = v3(0.25f, 0.25f, 0.27f);
        s.sunColour = v3(0, 0, 0);
        s.fogColour = v3(0.1f, 0.1f, 0.11f), s.fogDensity = 0.02f;
        s.camera.at = v3(0, 1.65f, 0);
        s.camera.velocity = v3(0, 0, 0.09f);
        s.camera.swing = v3(0.02f, 0.025f, 0), s.camera.swingRate = 0.35f;
        s.camera.pitch = -0.05f;
    } else if (name == "foliage") {
        // A meadow: blades of grass and bushes swaying close to the camera, against hills and the sky.
        int grass = b.material(Grass), rock = b.material(Rock), blades = b.material(Blades, {1, 1, 1}, true);
        int leaves = b.material(Leaves, {1, 1, 1}, true), bark = b.material(DarkWood);
        b.object(Builder::still({}), {Builder::quad(v3(-60, 0, -20), v3(0, 0, 120), v3(120, 0, 0), grass)});
        b.object(Builder::still({}), {Builder::box(v3(-60, 0, 45), v3(-10, 9, 60), rock), Builder::box(v3(-12, 0, 50), v3(30, 14, 70), rock),
                                      Builder::box(v3(25, 0, 40), v3(70, 7, 55), rock)});
        for (int k = 0; k < 140; k++) {
            float x = -9.0f + 18.0f * rnd(k, 1, 5), z = 1.2f + 11.0f * rnd(k, 2, 5);
            float width = 0.8f + 0.5f * rnd(k, 3, 5), height = 0.45f + 0.4f * rnd(k, 4, 5);
            Motion m = Builder::still(v3(x, 0, z), rnd(k, 6, 5) * 3.14159f);
            m.sway = 0.06f, m.swayRate = 0.09f + 0.03f * rnd(k, 7, 5), m.swayPhase = rnd(k, 8, 5) * 6.28f;
            b.object(m, {Builder::quad(v3(-width * 0.5f, 0, 0), v3(width, 0, 0), v3(0, height, 0), blades)}, true);
        }
        for (int k = 0; k < 7; k++) {
            float x = -10.0f + 20.0f * rnd(k, 9, 5), z = 5.0f + 14.0f * rnd(k, 10, 5);
            for (int j = 0; j < 3; j++) {
                Motion m = Builder::still(v3(x, 0, z), j * 1.05f + k);
                m.sway = 0.04f, m.swayRate = 0.06f, m.swayPhase = k + j;
                b.object(m, {Builder::quad(v3(-0.9f, 0, 0), v3(1.8f, 0, 0), v3(0, 1.5f, 0), leaves)}, true);
            }
        }
        b.tree(v3(-4, 0, 16), 3.5f, 3.8f, bark, leaves, 4);
        b.tree(v3(6, 0, 22), 4.0f, 4.2f, bark, leaves, 5);
        s.camera.at = v3(0, 1.1f, -1);
        s.camera.velocity = v3(0, 0, 0.03f);
        s.camera.yaw = -0.2f, s.camera.yawRate = 0.02f;
        s.camera.pitch = -0.08f;
    } else if (name == "torch") {
        // A dark cave lit only by a torch held at the bottom right, its flame and light flickering, while the camera
        // turns and walks on (Tomb Raider's opening).
        int rock = b.material(Rock), stone = b.material(Rock, v3(0.8f, 0.85f, 0.9f)), stick = b.material(DarkWood);
        b.object(Builder::still({}), {Builder::quad(v3(-8, 0, -6), v3(0, 0, 50), v3(16, 0, 0), rock),
                                      Builder::quad(v3(-8, 4.2f, -6), v3(16, 0, 0), v3(0, 0, 50), stone)});
        b.object(Builder::still({}), {Builder::box(v3(-9, 0, -6), v3(-3.5f, 4.2f, 44), rock), Builder::box(v3(3.5f, 0, -6), v3(9, 4.2f, 44), rock),
                                      Builder::box(v3(-9, 0, 40), v3(9, 4.2f, 44), stone)});
        for (int k = 0; k < 18; k++) {
            float x = -3.0f + 6.0f * rnd(k, 11, 7), z = 2.0f + 30.0f * rnd(k, 12, 7);
            if (k % 3 == 0) b.object(Builder::still(v3(x, 0, z)), {Builder::sphere(v3(0, 0.2f, 0), 0.35f + 0.4f * rnd(k, 13, 7), stone)});
            else b.object(Builder::still(v3(x, 0, z)), {Builder::cylinder(v3(0, 0, 0), 0.12f + 0.15f * rnd(k, 14, 7), 0.6f + 1.8f * rnd(k, 15, 7), rock)});
        }
        Motion held = Builder::still(v3(0.33f, -0.42f, 0.62f));
        held.parent = Camera;
        held.pitch = -0.35f;
        b.object(held, {Builder::cylinder(v3(0, -0.02f, 0), 0.025f, 0.28f, stick)});
        s.flame = true;
        s.flameAt = v3(0.33f, -0.17f, 0.69f);
        s.lights.push_back(Light{v3(0.33f, -0.05f, 0.7f), v3(2.6f, 1.5f, 0.6f), 2.2f, 0.35f, true});
        s.sky = false;
        s.ambient = v3(0.015f, 0.016f, 0.02f);
        s.sunColour = v3(0, 0, 0);
        s.fogColour = v3(0.01f, 0.01f, 0.012f), s.fogDensity = 0.06f;
        s.exposure = 1.4f;
        s.camera.at = v3(0, 1.6f, 0);
        s.camera.velocity = v3(0, 0, 0.04f);
        s.camera.yaw = -0.25f, s.camera.yawRate = 0.025f;
        s.camera.swing = v3(0, 0.02f, 0), s.camera.swingRate = 0.35f;
    } else if (name == "sparks") {
        // Sparks crossing a still wall in the dark, the camera still: small bright things that move far between two
        // frames over a background that stays the same (sparks, rain, tracers).
        int rock = b.material(Rock, v3(0.6f, 0.6f, 0.65f)), glow = b.material(Glow);
        b.object(Builder::still({}), {Builder::quad(v3(-8, 0, -2), v3(0, 0, 12), v3(16, 0, 0), rock),
                                      Builder::box(v3(-8, 0, 7), v3(8, 6, 8), rock)});
        for (int k = 0; k < 24; k++) {
            Motion m = Builder::still(v3(-2.5f + 4.0f * rnd(k, 1, 9), 1.0f + 2.2f * rnd(k, 2, 9), 3.0f + 2.5f * rnd(k, 3, 9)));
            m.velocity = v3(0.08f + 0.06f * rnd(k, 4, 9), -0.10f - 0.06f * rnd(k, 5, 9), 0);
            b.object(m, {Builder::sphere(v3(0, 0, 0), 0.035f, glow)}, true);
        }
        s.sky = false;
        s.ambient = v3(0.08f, 0.08f, 0.09f);
        s.sunColour = v3(0, 0, 0);
        s.lights.push_back(Light{v3(0, 3, 2), v3(1.2f, 1.1f, 1.0f), 5, 0, false});
        s.fogColour = v3(0.02f, 0.02f, 0.025f), s.fogDensity = 0.02f;
        s.camera.at = v3(0, 1.6f, -1);
    } else if (name == "ball") {
        // Balls thrown across a still wall, the camera still: each moves its own size or more a frame (about 50 px a
        // frame for 50 px across, 25 for 25, 15 for 15, 12 for 8), so halfway between two frames it is where both show
        // the wall.
        int brick = b.material(Brick), paving = b.material(Paving), red = b.material(Plaster, v3(0.9f, 0.15f, 0.1f)),
            white = b.material(Plaster, v3(0.95f, 0.95f, 0.9f)), blue = b.material(Metal, v3(0.2f, 0.4f, 0.9f));
        b.object(Builder::still({}), {Builder::quad(v3(-8, 0, -2), v3(0, 0, 12), v3(16, 0, 0), paving),
                                      Builder::box(v3(-8, 0, 7), v3(8, 6, 8), brick)});
        struct Ball { V3 at, velocity; float radius; int material; };
        // The second crosses the see-through map at the top right (frames 4 to 12), the last the crosshair at frame 5,
        // a frame made: what is found moving must not take the HUD's place.
        const Ball balls[] = {{v3(-2.4f, 1.2f, 4.0f), v3(0.40f, 0.0f, 0.0f), 0.20f, red},
                              {v3(2.6f, 3.6f, 4.0f), v3(0.20f, 0.0f, 0.0f), 0.10f, white},
                              {v3(-1.8f, 2.0f, 4.0f), v3(0.12f, 0.01f, 0.0f), 0.06f, white},
                              {v3(-0.45f, 1.6f, 3.5f), v3(0.09f, 0.0f, 0.0f), 0.03f, blue}};
        for (const Ball &ball : balls) {
            Motion m = Builder::still(ball.at);
            m.velocity = ball.velocity;
            b.object(m, {Builder::sphere(v3(0, 0, 0), ball.radius, ball.material)}, true);
        }
        s.camera.at = v3(0, 1.6f, -1);
    } else {
        s.name.clear();
    }
    return s;
}

inline const char *const SceneNames[] = {"pan", "fastturn", "strafe", "walk", "crossing", "foliage", "torch", "sparks",
                                         "ball"};

}  // namespace bench
