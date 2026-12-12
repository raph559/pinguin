#include "x11_trace.h"
#include "proc.h"
#include <stdio.h>
#include <string.h>

static unsigned half(const uint8_t *b) { return b[0] | (unsigned)b[1] << 8; }
static uint32_t word(const uint8_t *b) { return half(b) | (uint32_t)half(b + 2) << 16; }

static void note_request(struct x11_trace *x, struct pinguin_proc *p, uint64_t id) {
    // BIG-REQUESTS adds a word after the first four bytes.
    const uint8_t *b = x->header + x->big;
    unsigned op = x->header[0], w = 0, h = 0;
    uint32_t dst = word(b + 4);
    const char *name;
    switch (op) {
    case 1:
        name = "CreateWindow";
        w = half(b + 16);
        h = half(b + 18);
        x->windows[x->creates++ % 16] = dst;
        break;
    case 4:
        for (int i = 0; i < 16; i++) if (x->windows[i] == dst) x->windows[i] = 0;
        return;
    case 8: name = "MapWindow"; x->maps++; break;
    case 61: name = "ClearArea"; x->clears++; break;
    case 62: name = "CopyArea"; dst = word(b + 8); w = half(b + 24); h = half(b + 26); x->draws++; break;
    case 70: name = "PolyFillRectangle"; x->fills++; break;
    case 72: name = "PutImage"; w = half(b + 12); h = half(b + 14); x->draws++; break;
    case 113: name = "KillClient"; break;
    default: return;
    }
    // A client often uploads many icon pixmaps before creating a window.
    // Keep distinct budgets for setup, transfers and disconnects.
    bool known = false;
    for (int i = 0; i < 16; i++) if (dst && x->windows[i] == dst) known = true;
    if (op == 62 || op == 72) {
        if (known) x->window_copies++;
        if (!known && ++x->unclassified > 2 && w < 64 && h < 64) return;
        if (x->draws > 1 && x->last_target == dst && (x->draws & (x->draws - 1))) return;
        if (!known && x->samples >= 4) return;
        if (x->samples >= 10) return;
        x->last_target = dst;
        x->samples++;
    } else if (op == 113) {
        if (x->reports >= 24) return;
    } else if ((op == 1 && (x->creates > 4 || w < 2 || h < 2)) ||
               (op == 70 && x->fills > 2) || (op == 61 && x->clears > 2) || (op == 8 && x->maps > 4)) return;
    if (x->reports >= 26) return;
    x->reports++;
    char detail[80] = {0};
    if (op == 1) snprintf(detail, sizeof(detail), " %ux%u parent 0x%x", w, h, word(b + 8));
    if (op == 62) snprintf(detail, sizeof(detail), " %ux%u source 0x%x", w, h, word(b + 4));
    if (op == 72) snprintf(detail, sizeof(detail), " %ux%u", w, h);
    pinguin_log(p, "x11 rx: server %d client %d socket %llu request %u %s xid 0x%x%s, copies %u (known windows %u) fills %u clears %u",
                p->pid, x->client, (unsigned long long)id, x->requests, name, dst, detail,
                x->draws, x->window_copies, x->fills, x->clears);
}

void pinguin_x11_requests(struct x11_trace *x, struct pinguin_proc *p, uint64_t id, const void *data, size_t len) {
    const uint8_t *src = data;
    while (len && x->need) {
        if (x->skip) {
            size_t n = x->skip < len ? (size_t)x->skip : len;
            x->skip -= n;
            src += n;
            len -= n;
            if (!x->skip && x->pending) {
                note_request(x, p, id);
                x->pending = 0;
            }
            continue;
        }
        size_t n = x->need - x->have;
        if (n > len) n = len;
        memcpy(x->header + x->have, src, n);
        x->have += (unsigned)n;
        src += n;
        len -= n;
        if (x->have < x->need) return;
        const uint8_t *b = x->header;
        if (!x->setup) {
            if (b[0] != 'l' || half(b + 2) != 11) { x->need = 0; return; }
            x->skip = ((half(b + 6) + 3) & ~3u) + ((half(b + 8) + 3) & ~3u);
            x->setup = 1;
        } else {
            x->big = half(b + 2) ? 0 : 4;
            if (x->big && x->have == 4) { x->need = 8; continue; }
            uint64_t size = 4ull * (x->big ? word(b + 4) : half(b + 2));
            unsigned fixed = 4;
            switch (b[0]) {
            case 1: fixed = 20; break;
            case 4: case 8: case 61: case 70: case 113: fixed = 8; break;
            case 62: fixed = 28; break;
            case 72: fixed = 16; break;
            }
            fixed += x->big;
            if (size < fixed) { x->need = 0; return; }
            if (x->have < fixed) { x->need = fixed; continue; }
            x->requests++;
            x->skip = size - fixed;
            if (fixed > 4 + x->big) {
                if (x->skip) x->pending = 1;
                else note_request(x, p, id);
            }
        }
        x->need = 4;
        x->have = 0;
    }
}
