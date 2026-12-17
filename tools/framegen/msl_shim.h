// A small part of the Metal Shading Language in C++, enough to compile FrameGen's kernels unchanged (after prep.py
// rewrites half literals and the .xy/.rgb swizzles into calls) and run them on the CPU. Vector conversions are explicit,
// as in Metal; texture writes round to the texture's format; threadgroup memory is shared by the threads of the one
// group that runs at a time, and its barriers and the SIMD-group reductions wait for all of them.
#pragma once
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <vector>

namespace msl {

typedef _Float16 half;
typedef unsigned int uint;
typedef unsigned short ushort;

template <class S> concept scalar = std::is_arithmetic_v<S> || std::is_same_v<S, _Float16>;

template <class T, int N> struct vec;

template <class T> struct vec<T, 2> {
    union { struct { T x, y; }; struct { T r, g; }; };
    vec() : x(), y() {}
    template <scalar S> explicit vec(S s) : x(T(s)), y(T(s)) {}
    template <scalar A, scalar B> vec(A a, B b) : x(T(a)), y(T(b)) {}
    template <class U> explicit vec(const vec<U, 2> &o) : x(T(o.x)), y(T(o.y)) {}
    T &operator[](int i) { return (&x)[i]; }
    const T &operator[](int i) const { return (&x)[i]; }
    vec<T, 2> xy() const { return *this; }
};

template <class T> struct vec<T, 3> {
    union { struct { T x, y, z; }; struct { T r, g, b; }; };
    vec() : x(), y(), z() {}
    template <scalar S> explicit vec(S s) : x(T(s)), y(T(s)), z(T(s)) {}
    template <scalar A, scalar B, scalar C> vec(A a, B b, C c) : x(T(a)), y(T(b)), z(T(c)) {}
    template <scalar C> vec(const vec<T, 2> &v, C c) : x(v.x), y(v.y), z(T(c)) {}
    template <class U> explicit vec(const vec<U, 3> &o) : x(T(o.x)), y(T(o.y)), z(T(o.z)) {}
    T &operator[](int i) { return (&x)[i]; }
    const T &operator[](int i) const { return (&x)[i]; }
    vec<T, 2> xy() const { return vec<T, 2>(x, y); }
    vec<T, 3> rgb() const { return *this; }
};

template <class T> struct vec<T, 4> {
    union { struct { T x, y, z, w; }; struct { T r, g, b, a; }; };
    vec() : x(), y(), z(), w() {}
    template <scalar S> explicit vec(S s) : x(T(s)), y(T(s)), z(T(s)), w(T(s)) {}
    template <scalar A, scalar B, scalar C, scalar D> vec(A a, B b, C c, D d) : x(T(a)), y(T(b)), z(T(c)), w(T(d)) {}
    template <scalar C, scalar D> vec(const vec<T, 2> &v, C c, D d) : x(v.x), y(v.y), z(T(c)), w(T(d)) {}
    template <scalar D> vec(const vec<T, 3> &v, D d) : x(v.x), y(v.y), z(v.z), w(T(d)) {}
    vec(const vec<T, 2> &v, const vec<T, 2> &u) : x(v.x), y(v.y), z(u.x), w(u.y) {}
    template <class U> explicit vec(const vec<U, 4> &o) : x(T(o.x)), y(T(o.y)), z(T(o.z)), w(T(o.w)) {}
    T &operator[](int i) { return (&x)[i]; }
    const T &operator[](int i) const { return (&x)[i]; }
    vec<T, 2> xy() const { return vec<T, 2>(x, y); }
    vec<T, 3> rgb() const { return vec<T, 3>(x, y, z); }
};

typedef vec<half, 2> half2;
typedef vec<half, 3> half3;
typedef vec<half, 4> half4;
typedef vec<float, 2> float2;
typedef vec<float, 3> float3;
typedef vec<float, 4> float4;
typedef vec<int, 2> int2;
typedef vec<int, 3> int3;
typedef vec<int, 4> int4;
typedef vec<uint, 2> uint2;
typedef vec<uint, 3> uint3;
typedef vec<uint, 4> uint4;
typedef vec<ushort, 2> ushort2;
typedef vec<bool, 2> bool2;
typedef vec<bool, 3> bool3;
typedef vec<bool, 4> bool4;

#define MSL_BINOP(op)                                                                                                  \
    template <class T, int N> vec<T, N> operator op(const vec<T, N> &a, const vec<T, N> &b) {                          \
        vec<T, N> r;                                                                                                   \
        for (int i = 0; i < N; i++) r[i] = T(a[i] op b[i]);                                                            \
        return r;                                                                                                      \
    }                                                                                                                  \
    template <class T, int N, scalar S> vec<T, N> operator op(const vec<T, N> &a, S b) {                               \
        vec<T, N> r;                                                                                                   \
        for (int i = 0; i < N; i++) r[i] = T(a[i] op T(b));                                                            \
        return r;                                                                                                      \
    }                                                                                                                  \
    template <class T, int N, scalar S> vec<T, N> operator op(S a, const vec<T, N> &b) {                               \
        vec<T, N> r;                                                                                                   \
        for (int i = 0; i < N; i++) r[i] = T(T(a) op b[i]);                                                            \
        return r;                                                                                                      \
    }                                                                                                                  \
    template <class T, int N> vec<T, N> &operator op##=(vec<T, N> &a, const vec<T, N> &b) { return a = a op b; }       \
    template <class T, int N, scalar S> vec<T, N> &operator op##=(vec<T, N> &a, S b) { return a = a op b; }
MSL_BINOP(+)
MSL_BINOP(-)
MSL_BINOP(*)
MSL_BINOP(/)
#undef MSL_BINOP

template <class T, int N> vec<T, N> operator-(const vec<T, N> &a) {
    vec<T, N> r;
    for (int i = 0; i < N; i++) r[i] = T(-a[i]);
    return r;
}

#define MSL_CMP(op)                                                                                                    \
    template <class T, int N> vec<bool, N> operator op(const vec<T, N> &a, const vec<T, N> &b) {                       \
        vec<bool, N> r;                                                                                                \
        for (int i = 0; i < N; i++) r[i] = a[i] op b[i];                                                               \
        return r;                                                                                                      \
    }                                                                                                                  \
    template <class T, int N, scalar S> vec<bool, N> operator op(const vec<T, N> &a, S b) {                            \
        vec<bool, N> r;                                                                                                \
        for (int i = 0; i < N; i++) r[i] = a[i] op T(b);                                                               \
        return r;                                                                                                      \
    }
MSL_CMP(<)
MSL_CMP(<=)
MSL_CMP(>)
MSL_CMP(>=)
MSL_CMP(==)
MSL_CMP(!=)
#undef MSL_CMP

template <int N> bool all(const vec<bool, N> &v) {
    for (int i = 0; i < N; i++) if (!v[i]) return false;
    return true;
}
template <int N> bool any(const vec<bool, N> &v) {
    for (int i = 0; i < N; i++) if (v[i]) return true;
    return false;
}

// Scalar functions: Metal's overloads for float, half, int and uint.
inline float abs(float v) { return std::fabs(v); }
inline half abs(half v) { return v < half(0) ? half(-v) : v; }
inline int abs(int v) { return v < 0 ? -v : v; }
inline float fabs(float v) { return std::fabs(v); }
inline half fabs(half v) { return abs(v); }
template <scalar T> T min(T a, T b) { return b < a ? b : a; }
template <scalar T> T max(T a, T b) { return a < b ? b : a; }
template <scalar T> T clamp(T v, T lo, T hi) { return min(max(v, lo), hi); }
inline float floor(float v) { return std::floor(v); }
inline half floor(half v) { return half(std::floor(float(v))); }
inline float saturate(float v) { return clamp(v, 0.0f, 1.0f); }
inline half saturate(half v) { return clamp(v, half(0), half(1)); }
inline float mix(float a, float b, float t) { return a + (b - a) * t; }
inline half mix(half a, half b, half t) { return half(a + (b - a) * t); }
inline float fma(float a, float b, float c) { return std::fma(a, b, c); }
inline float smoothstep(float e0, float e1, float x) {
    float t = clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
inline float sqrt(float v) { return std::sqrt(v); }

template <class T, int N> vec<T, N> abs(const vec<T, N> &v) {
    vec<T, N> r;
    for (int i = 0; i < N; i++) r[i] = abs(v[i]);
    return r;
}
template <class T, int N> vec<T, N> fabs(const vec<T, N> &v) { return abs(v); }
template <class T, int N> vec<T, N> min(const vec<T, N> &a, const vec<T, N> &b) {
    vec<T, N> r;
    for (int i = 0; i < N; i++) r[i] = min(a[i], b[i]);
    return r;
}
template <class T, int N> vec<T, N> max(const vec<T, N> &a, const vec<T, N> &b) {
    vec<T, N> r;
    for (int i = 0; i < N; i++) r[i] = max(a[i], b[i]);
    return r;
}
template <class T, int N> vec<T, N> clamp(const vec<T, N> &v, const vec<T, N> &lo, const vec<T, N> &hi) {
    return min(max(v, lo), hi);
}
template <class T, int N, scalar S> vec<T, N> clamp(const vec<T, N> &v, S lo, S hi) {
    return clamp(v, vec<T, N>(lo), vec<T, N>(hi));
}
template <class T, int N> vec<T, N> floor(const vec<T, N> &v) {
    vec<T, N> r;
    for (int i = 0; i < N; i++) r[i] = floor(v[i]);
    return r;
}
template <class T, int N> vec<T, N> saturate(const vec<T, N> &v) {
    vec<T, N> r;
    for (int i = 0; i < N; i++) r[i] = saturate(v[i]);
    return r;
}
template <class T, int N, scalar S> vec<T, N> mix(const vec<T, N> &a, const vec<T, N> &b, S t) {
    vec<T, N> r;
    for (int i = 0; i < N; i++) r[i] = T(a[i] + (b[i] - a[i]) * T(t));
    return r;
}
template <class T, int N> vec<T, N> mix(const vec<T, N> &a, const vec<T, N> &b, const vec<T, N> &t) {
    vec<T, N> r;
    for (int i = 0; i < N; i++) r[i] = T(a[i] + (b[i] - a[i]) * t[i]);
    return r;
}
template <class T, int N> T dot(const vec<T, N> &a, const vec<T, N> &b) {
    T s = T(0);
    for (int i = 0; i < N; i++) s = T(s + a[i] * b[i]);
    return s;
}
template <class T, int N> T length(const vec<T, N> &v) { return T(std::sqrt(float(dot(v, v)))); }
template <class T, int N> T length_squared(const vec<T, N> &v) { return dot(v, v); }
template <class T> vec<T, 3> cross(const vec<T, 3> &a, const vec<T, 3> &b) {
    return vec<T, 3>(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
inline float sin(float v) { return std::sin(v); }
inline float cos(float v) { return std::cos(v); }
inline float exp(float v) { return std::exp(v); }
inline float log(float v) { return std::log(v); }

// Textures: logical RGBA floats, rounded at each write to what the format keeps.
namespace access { enum mode { read, write, sample, read_write }; }
enum class Format { RGBA8, BGRA8, R16F, RG16F, RGBA16F, RGBA32F };
struct Texture {
    int w = 0, h = 0;
    Format format = Format::RGBA8;
    std::vector<float> px;  // 4 per texel
    Texture() = default;
    Texture(int width, int height, Format f) : w(width), h(height), format(f), px(size_t(width) * height * 4) {
        for (size_t i = 0; i < px.size(); i += 4) px[i + 3] = 1.0f;
    }
    void store(int x, int y, float v[4]) {
        float *p = &px[(size_t(y) * w + x) * 4];
        int channels = format == Format::R16F ? 1 : format == Format::RG16F ? 2 : 4;
        for (int c = 0; c < 4; c++) {
            float f = c < channels ? v[c] : (c == 3 ? 1.0f : 0.0f);
            if (format == Format::RGBA8 || format == Format::BGRA8)
                f = std::nearbyint(std::fmin(std::fmax(f, 0.0f), 1.0f) * 255.0f) / 255.0f;
            else if (format != Format::RGBA32F)
                f = float(_Float16(f));
            p[c] = f;
        }
    }
    const float *at(int x, int y) const { return &px[(size_t(y) * w + x) * 4]; }
};

namespace coord { enum value { normalized, pixel }; }
namespace address { enum value { clamp_to_edge, clamp_to_zero, repeat }; }
namespace filter { enum value { nearest, linear }; }
struct sampler {
    template <class... Args> constexpr sampler(Args...) {}
};

template <class T, access::mode A = access::sample> struct texture2d {
    Texture *t = nullptr;
    texture2d() = default;
    texture2d(Texture *texture) : t(texture) {}
    uint get_width(uint = 0) const { return uint(t->w); }
    uint get_height(uint = 0) const { return uint(t->h); }
    vec<T, 4> read(uint2 p, uint = 0) const {
        int x = int(p.x) < t->w ? int(p.x) : t->w - 1, y = int(p.y) < t->h ? int(p.y) : t->h - 1;
        const float *v = t->at(x, y);
        return vec<T, 4>(v[0], v[1], v[2], v[3]);
    }
    void write(const vec<T, 4> &v, uint2 p) const {
        if (int(p.x) >= t->w || int(p.y) >= t->h) return;
        float f[4] = {float(v.x), float(v.y), float(v.z), float(v.w)};
        t->store(int(p.x), int(p.y), f);
    }
    // Linear filtering in pixel coordinates, clamped to the edge.
    vec<T, 4> sample(sampler, float2 p) const {
        float u = float(p.x) - 0.5f, v = float(p.y) - 0.5f;
        float fu = std::floor(u), fv = std::floor(v);
        int x0 = int(fu), y0 = int(fv);
        float ax = u - fu, ay = v - fv;
        auto cx = [&](int x) { return x < 0 ? 0 : x >= t->w ? t->w - 1 : x; };
        auto cy = [&](int y) { return y < 0 ? 0 : y >= t->h ? t->h - 1 : y; };
        const float *p00 = t->at(cx(x0), cy(y0)), *p10 = t->at(cx(x0 + 1), cy(y0));
        const float *p01 = t->at(cx(x0), cy(y0 + 1)), *p11 = t->at(cx(x0 + 1), cy(y0 + 1));
        float o[4];
        for (int c = 0; c < 4; c++)
            o[c] = (p00[c] * (1 - ax) + p10[c] * ax) * (1 - ay) + (p01[c] * (1 - ax) + p11[c] * ax) * ay;
        return vec<T, 4>(o[0], o[1], o[2], o[3]);
    }
};

// A depth texture: its read gives the depth alone.
template <class T, access::mode A = access::read> struct depth2d : texture2d<T, A> {
    using texture2d<T, A>::texture2d;
    T read(uint2 p, uint lod = 0) const { return texture2d<T, A>::read(p, lod).x; }
};

// Atomics on a device buffer of 32-bit words.
struct atomic_uint {
    std::atomic<uint32_t> v;
};
enum memory_order_value { memory_order_relaxed };
inline uint atomic_fetch_add_explicit(atomic_uint *a, uint v, memory_order_value) {
    return a->v.fetch_add(v, std::memory_order_relaxed);
}
inline uint atomic_fetch_max_explicit(atomic_uint *a, uint v, memory_order_value) {
    uint old = a->v.load(std::memory_order_relaxed);
    while (old < v && !a->v.compare_exchange_weak(old, v, std::memory_order_relaxed)) {}
    return old;
}
inline uint atomic_fetch_min_explicit(atomic_uint *a, uint v, memory_order_value) {
    uint old = a->v.load(std::memory_order_relaxed);
    while (old > v && !a->v.compare_exchange_weak(old, v, std::memory_order_relaxed)) {}
    return old;
}
inline uint atomic_fetch_or_explicit(atomic_uint *a, uint v, memory_order_value) {
    return a->v.fetch_or(v, std::memory_order_relaxed);
}
inline uint atomic_load_explicit(const atomic_uint *a, memory_order_value) { return a->v.load(std::memory_order_relaxed); }

// One threadgroup at a time runs as host threads; these wait for all of them. The wait sleeps (std::barrier spins first,
// and 64 threads spinning at each barrier took every core of the PC).
struct Barrier {
    std::mutex lock;
    std::condition_variable woken;
    int count, waiting = 0;
    unsigned round = 0;
    explicit Barrier(int n) : count(n) {}
    void arrive_and_wait() {
        std::unique_lock<std::mutex> l(lock);
        unsigned mine = round;
        if (++waiting == count) {
            waiting = 0, round++;
            woken.notify_all();
        } else {
            woken.wait(l, [&] { return round != mine; });
        }
    }
    void arrive_and_drop() {
        std::unique_lock<std::mutex> l(lock);
        if (--count > 0 && waiting == count) {
            waiting = 0, round++;
            woken.notify_all();
        }
    }
};
struct Group {
    Barrier *barrier = nullptr;
    int size = 0;
    float slots[1024];
};
inline thread_local Group *current_group = nullptr;
inline thread_local uint current_lane = 0;
namespace mem_flags { enum value { mem_none, mem_threadgroup, mem_device }; }
inline void threadgroup_barrier(mem_flags::value) { current_group->barrier->arrive_and_wait(); }
inline void simdgroup_barrier(mem_flags::value) { current_group->barrier->arrive_and_wait(); }
template <class F> float simd_reduce(float v, F f) {
    Group *g = current_group;
    g->slots[current_lane] = v;
    g->barrier->arrive_and_wait();
    float r = g->slots[0];
    for (int i = 1; i < g->size; i++) r = f(r, g->slots[i]);
    g->barrier->arrive_and_wait();
    return r;
}
inline float simd_sum(float v) { return simd_reduce(v, [](float a, float b) { return a + b; }); }
inline float simd_max(float v) { return simd_reduce(v, [](float a, float b) { return a < b ? b : a; }); }
inline uint simd_min(uint v) { return uint(simd_reduce(float(v), [](float a, float b) { return b < a ? b : a; })); }
inline float simd_broadcast(float v, ushort lane) {
    Group *g = current_group;
    g->slots[current_lane] = v;
    g->barrier->arrive_and_wait();
    float r = g->slots[lane];
    g->barrier->arrive_and_wait();
    return r;
}

}  // namespace msl
