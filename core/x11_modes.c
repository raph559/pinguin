// The X screen's modes as guest programs see them. The app sets the X screen's size (pinguin_native_x11_resize), and a
// game must not pick a bigger one: Tomb Raider's menu offered 2360x1640, the size the session started at, under a
// screen made 1368x950, and the game then rendered at it. Xtigervnc keeps the size it started at and its list of
// common sizes among its output's modes, which RandR cannot take off an output, and the sizes the app made before stay
// there too. So in the list of an output's modes RandR gives a guest program (GetOutputInfo), each mode of another size
// than the screen's is replaced by one of the screen's size from the same list, as gamescope offers its own size alone:
// SDL and the others then offer that size only, and their full screen keeps it. The modes themselves are left as they
// are (GetScreenResources still describes them all), and so is the app's own connection (core/xinput.c), which is no
// guest's. The screen's size is the one in each connection's setup, in RandR's screen change events, or the one the app
// just made.
#include "x11_modes.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

enum { KIND_NONE, KIND_RANDR, KIND_RESOURCES, KIND_OUTPUT };
#define PENDING 16
#define MODES 64

static _Atomic uint32_t screen_size;               // width << 16 | height, 0 before it is known
static _Atomic unsigned randr_major, randr_event;  // from a client's QueryExtension("RANDR"), the same for all

struct x11_modes {
    bool off;  // a big-endian client, or a stream that made no sense: nothing is changed
    // Requests, as the server reads them.
    bool rq_setup;  // the setup request has passed
    uint8_t rq[32];
    unsigned rq_have, rq_want;
    uint64_t rq_left;  // bytes of the request being read beyond rq
    uint16_t seq;      // the last request's sequence number
    struct {
        uint16_t seq;
        uint8_t kind;
    } pending[PENDING];
    unsigned pending_n;
    // Answers, as the client reads them.
    bool rp_setup;  // the setup reply has passed
    uint8_t rp[512];
    unsigned rp_have, rp_want;
    uint64_t rp_left;   // bytes of the packet's body still to come
    uint64_t rp_total;  // the setup reply's size
    uint8_t kind;       // what the body passing is
    uint64_t at;        // where in it
    uint32_t c, o, n;   // its counts: CRTCs, outputs, modes
    uint8_t entry[8];   // a mode's id, width and height as they pass
    uint32_t keep;      // the mode of the screen's size that stands for the others in this answer
    struct {
        uint32_t id;
        uint16_t width, height;
    } modes[MODES];  // the modes of the last GetScreenResources answer
    unsigned modes_n, hidden;
    bool said;
};

static unsigned half(const uint8_t *b) { return b[0] | (unsigned)b[1] << 8; }
static uint32_t word(const uint8_t *b) { return half(b) | (uint32_t)half(b + 2) << 16; }
static unsigned pad4(unsigned n) { return (n + 3) & ~3u; }

static void put_word(uint8_t *b, uint32_t v) {
    b[0] = (uint8_t)v, b[1] = (uint8_t)(v >> 8), b[2] = (uint8_t)(v >> 16), b[3] = (uint8_t)(v >> 24);
}

struct x11_modes *pinguin_x11_modes_new(void) { return calloc(1, sizeof(struct x11_modes)); }
void pinguin_x11_modes_free(struct x11_modes *m) { free(m); }
uint32_t pinguin_x11_screen_size(void) { return atomic_load_explicit(&screen_size, memory_order_relaxed); }

void pinguin_x11_screen_size_is(int width, int height) {
    if (width > 0 && height > 0 && width < 65536 && height < 65536)
        atomic_store_explicit(&screen_size, (uint32_t)width << 16 | (uint32_t)height, memory_order_relaxed);
}

static void pending_add(struct x11_modes *m, uint8_t kind) {
    if (m->pending_n == PENDING) {
        memmove(m->pending, m->pending + 1, sizeof(m->pending[0]) * (PENDING - 1));
        m->pending_n--;
    }
    m->pending[m->pending_n].seq = m->seq;
    m->pending[m->pending_n++].kind = kind;
}

// The kind of the request answered by `seq`; it and the requests before it wait no more.
static uint8_t pending_take(struct x11_modes *m, uint16_t seq) {
    uint8_t kind = KIND_NONE;
    unsigned kept = 0;
    for (unsigned i = 0; i < m->pending_n; i++) {
        int16_t ahead = (int16_t)(uint16_t)(m->pending[i].seq - seq);
        if (!ahead) kind = m->pending[i].kind;
        if (ahead > 0) m->pending[kept++] = m->pending[i];
    }
    m->pending_n = kept;
    return kind;
}

static void request(struct x11_modes *m) {
    m->seq++;
    unsigned op = m->rq[0], major = atomic_load_explicit(&randr_major, memory_order_relaxed);
    if (op == 98 && m->rq_have >= 13 && half(m->rq + 4) == 5 && !memcmp(m->rq + 8, "RANDR", 5))
        pending_add(m, KIND_RANDR);
    else if (major && op == major && (m->rq[1] == 8 || m->rq[1] == 25))  // GetScreenResources(Current)
        pending_add(m, KIND_RESOURCES);
    else if (major && op == major && m->rq[1] == 9)  // GetOutputInfo
        pending_add(m, KIND_OUTPUT);
}

void pinguin_x11_modes_requests(struct x11_modes *m, const uint8_t *d, size_t len) {
    while (len && !m->off) {
        if (m->rq_left) {
            size_t k = len < m->rq_left ? len : (size_t)m->rq_left;
            m->rq_left -= k, d += k, len -= k;
            continue;
        }
        if (!m->rq_want) m->rq_want = m->rq_setup ? 4 : 12;
        size_t k = m->rq_want - m->rq_have < len ? m->rq_want - m->rq_have : len;
        memcpy(m->rq + m->rq_have, d, k);
        m->rq_have += (unsigned)k, d += k, len -= k;
        if (m->rq_have < m->rq_want) break;
        if (!m->rq_setup) {
            // The setup request: its authorization name and data follow.
            if (m->rq[0] != 'l') {
                m->off = true;
                break;
            }
            m->rq_left = pad4(half(m->rq + 6)) + pad4(half(m->rq + 8));
            m->rq_setup = true, m->rq_have = m->rq_want = 0;
            continue;
        }
        uint64_t total = 4ull * half(m->rq + 2);
        if (!total) {
            // BIG-REQUESTS: the length follows the header.
            if (m->rq_want < 8) {
                m->rq_want = 8;
                continue;
            }
            total = 4ull * word(m->rq + 4);
            if (total < 8) {
                m->off = true;
                break;
            }
        }
        unsigned want = total < sizeof(m->rq) ? (unsigned)total : (unsigned)sizeof(m->rq);
        if (m->rq_have < want) {
            m->rq_want = want;
            continue;
        }
        request(m);
        m->rq_left = total - m->rq_have, m->rq_have = m->rq_want = 0;
    }
}

static bool mode_size(const struct x11_modes *m, uint32_t id, uint32_t *size) {
    for (unsigned i = 0; i < m->modes_n; i++)
        if (m->modes[i].id == id) {
            *size = (uint32_t)m->modes[i].width << 16 | m->modes[i].height;
            return true;
        }
    return false;
}

// The next len bytes of the body of an answer that matters.
static void body(struct x11_modes *m, uint8_t *d, size_t len) {
    if (m->kind == KIND_RESOURCES) {
        // The modes' ids, widths and heights: the first 8 bytes of each 32-byte mode after the CRTCs and outputs.
        uint64_t start = 4ull * (m->c + m->o), end = start + 32ull * m->n;
        for (size_t i = 0; i < len; i++) {
            uint64_t at = m->at + i;
            if (at < start || at >= end) continue;
            unsigned k = (unsigned)((at - start) % 32);
            if (k >= 8) continue;
            m->entry[k] = d[i];
            if (k == 7 && m->modes_n < MODES) {
                m->modes[m->modes_n].id = word(m->entry);
                m->modes[m->modes_n].width = (uint16_t)half(m->entry + 4);
                m->modes[m->modes_n++].height = (uint16_t)half(m->entry + 6);
            }
        }
    } else if (m->kind == KIND_OUTPUT) {
        // The output's mode ids, after its CRTCs. One cut by the end of a read is left as it is.
        uint32_t screen = atomic_load_explicit(&screen_size, memory_order_relaxed), size;
        uint64_t start = 4 + 4ull * m->c, end = start + 4ull * m->n;
        uint64_t from = m->at > start ? start + (m->at - start + 3) / 4 * 4 : start;
        for (int pass = 0; pass < 2 && screen; pass++) {
            if (pass == 1 && !m->keep) {
                // None of the screen's size in this read yet: the first one the screen's modes hold.
                for (unsigned i = 0; i < m->modes_n && !m->keep; i++)
                    if (((uint32_t)m->modes[i].width << 16 | m->modes[i].height) == screen) m->keep = m->modes[i].id;
                if (!m->keep) break;
            }
            for (uint64_t at = from; at + 4 <= end && at + 4 <= m->at + len; at += 4) {
                uint8_t *id = d + (at - m->at);
                if (!mode_size(m, word(id), &size)) continue;
                if (pass == 0 && size == screen && !m->keep) m->keep = word(id);
                if (pass == 1 && size != screen) {
                    put_word(id, m->keep);
                    m->hidden++;
                }
            }
        }
    }
    m->at += len;
}

unsigned pinguin_x11_modes_replies(struct x11_modes *m, uint8_t *d, size_t len) {
    unsigned before = m->hidden;
    while (len && !m->off) {
        if (m->rp_left) {
            size_t k = len < m->rp_left ? len : (size_t)m->rp_left;
            if (m->kind) body(m, d, k);
            m->rp_left -= k, d += k, len -= k;
            if (!m->rp_left) m->kind = KIND_NONE;
            continue;
        }
        if (!m->rp_want) m->rp_want = m->rp_setup ? 32 : 8;
        size_t k = m->rp_want - m->rp_have < len ? m->rp_want - m->rp_have : len;
        memcpy(m->rp + m->rp_have, d, k);
        m->rp_have += (unsigned)k, d += k, len -= k;
        if (m->rp_have < m->rp_want) break;
        if (!m->rp_setup) {
            // The setup reply: the root's size is in its first screen, after the vendor and the pixmap formats.
            if (m->rp_want == 8) {
                m->rp_total = 8 + 4ull * half(m->rp + 6);
                unsigned want = m->rp_total < sizeof(m->rp) ? (unsigned)m->rp_total : (unsigned)sizeof(m->rp);
                if (m->rp[0] == 1 && want > 8) {
                    m->rp_want = want;
                    continue;
                }
            }
            if (m->rp[0] == 1 && m->rp_have >= 40) {
                unsigned screen = 40 + pad4(half(m->rp + 24)) + 8u * m->rp[29];
                if (screen + 24 <= m->rp_have) pinguin_x11_screen_size_is((int)half(m->rp + screen + 20),
                                                                        (int)half(m->rp + screen + 22));
            }
            m->rp_left = m->rp_total - m->rp_have, m->rp_setup = true, m->rp_have = m->rp_want = 0;
            continue;
        }
        m->rp_have = m->rp_want = 0;
        unsigned type = m->rp[0] & 0x7f;
        uint16_t seq = (uint16_t)half(m->rp + 2);
        if (type == 0) {  // an error ends its request
            pending_take(m, seq);
        } else if (type == 1) {
            m->rp_left = 4ull * word(m->rp + 4), m->at = 0, m->keep = 0;
            uint8_t kind = pending_take(m, seq);
            m->kind = KIND_NONE;
            if (kind == KIND_RANDR && m->rp[8]) {
                atomic_store_explicit(&randr_major, m->rp[9], memory_order_relaxed);
                atomic_store_explicit(&randr_event, m->rp[10], memory_order_relaxed);
            } else if (kind == KIND_RESOURCES) {
                m->c = half(m->rp + 16), m->o = half(m->rp + 18), m->n = half(m->rp + 20), m->modes_n = 0;
                m->kind = kind;
            } else if (kind == KIND_OUTPUT) {
                m->c = half(m->rp + 26), m->n = half(m->rp + 28);
                m->kind = kind;
            }
            if (!m->rp_left) m->kind = KIND_NONE;
        } else if (type == 35) {  // a generic event: its length says what follows
            m->rp_left = 4ull * word(m->rp + 4), m->kind = KIND_NONE;
        } else {
            unsigned event = atomic_load_explicit(&randr_event, memory_order_relaxed);
            if (event && type == event)  // RRScreenChangeNotify: the screen's new size
                pinguin_x11_screen_size_is((int)half(m->rp + 24), (int)half(m->rp + 26));
        }
    }
    if (m->hidden > before && !m->said) {
        m->said = true;
        return m->hidden;
    }
    return 0;
}
