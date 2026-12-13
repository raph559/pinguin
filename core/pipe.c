#include "pipe.h"
#include "linux_abi.h"
#include <errno.h>
#include <stdatomic.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int (*pinguin_wait_interrupted)(void);
void (*pinguin_memory_hold)(void);
bool (*pinguin_memory_held)(void);

enum { PIPE_CAPACITY = 64 * 1024, PIPE_ATOMIC = 4096 };
static _Atomic int64_t peak_bytes;

int64_t pinguin_pipe_peak_bytes(void) { return peak_bytes; }

struct pinguin_pipe {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    char *data;
    size_t start, len, cap;
    int readers, writers;
    atomic_uint_fast64_t read_seq, write_seq;
};

struct pinguin_pipe *pinguin_pipe_new(void) {
    struct pinguin_pipe *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->changed, NULL);
    p->readers = p->writers = 1;
    atomic_init(&p->read_seq, 0);
    atomic_init(&p->write_seq, 0);
    return p;
}

static void timed_wait(struct pinguin_pipe *p) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 50 * 1000 * 1000;
    if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
    pthread_cond_timedwait(&p->changed, &p->lock, &until);
}

ssize_t pinguin_pipe_read(struct pinguin_pipe *p, void *buf, size_t len, bool nonblock) {
    pthread_mutex_lock(&p->lock);
    while (p->len == 0 && p->writers > 0) {
        if (nonblock) { pthread_mutex_unlock(&p->lock); return -PINGUIN_EAGAIN; }
        if (pinguin_wait_interrupted) {
            pthread_mutex_unlock(&p->lock);
            int r = pinguin_wait_interrupted();
            if (r) return r;
            pthread_mutex_lock(&p->lock);
            if (p->len || p->writers == 0) break;
        }
        timed_wait(p);
    }
    size_t n = len < p->len ? len : p->len;
    // A wait gave the guest's memory up: the bytes go through a copy of the layer's until it is back.
    char *bounce = NULL;
    if (n && pinguin_memory_held && !pinguin_memory_held()) {
        bounce = malloc(n);
        if (!bounce) { pthread_mutex_unlock(&p->lock); return -PINGUIN_ENOMEM; }
    }
    memcpy(bounce ? bounce : buf, p->data + p->start, n);
    p->start += n;
    p->len -= n;
    if (!p->len) p->start = 0;
    if (n) atomic_fetch_add_explicit(&p->read_seq, 1, memory_order_release);
    pthread_cond_broadcast(&p->changed);
    pthread_mutex_unlock(&p->lock);
    if (bounce) {
        pinguin_memory_hold();
        memcpy(buf, bounce, n);
        free(bounce);
    }
    return (ssize_t)n;
}

static bool append_locked(struct pinguin_pipe *p, const void *buf, size_t len) {
    if (p->start + p->len + len > p->cap) {
        if (p->start) { memmove(p->data, p->data + p->start, p->len); p->start = 0; }
        if (p->len + len > p->cap) {
            size_t cap = p->cap ? p->cap : 65536;
            while (cap < p->len + len) cap *= 2;
            char *grown = realloc(p->data, cap);
            if (!grown) return false;
            p->data = grown;
            p->cap = cap;
        }
    }
    memcpy(p->data + p->start + p->len, buf, len);
    p->len += len;
    int64_t peak = atomic_load(&peak_bytes);
    while ((int64_t)p->len > peak && !atomic_compare_exchange_weak(&peak_bytes, &peak, (int64_t)p->len)) {}
    return true;
}

ssize_t pinguin_pipe_write(struct pinguin_pipe *p, const void *buf, size_t len, bool bounded, bool nonblock) {
    const char *at = buf;
    size_t done = 0;
    pthread_mutex_lock(&p->lock);
    while (done < len) {
        if (p->readers == 0) { pthread_mutex_unlock(&p->lock); return done ? (ssize_t)done : -PINGUIN_EPIPE; }
        size_t room = !bounded ? len - done : p->len < PIPE_CAPACITY ? PIPE_CAPACITY - p->len : 0;
        size_t want = len - done;
        // Writes up to PIPE_BUF are atomic: they wait for room for all of it.
        bool fits = want <= PIPE_ATOMIC ? room >= want : room > 0;
        if (fits && pinguin_memory_held && !pinguin_memory_held()) {  // the bytes are in guest memory
            pthread_mutex_unlock(&p->lock);
            pinguin_memory_hold();
            pthread_mutex_lock(&p->lock);
            continue;
        }
        if (fits) {
            size_t n = want < room ? want : room;
            if (!append_locked(p, at + done, n)) { pthread_mutex_unlock(&p->lock); return done ? (ssize_t)done : -PINGUIN_ENOMEM; }
            done += n;
            atomic_fetch_add_explicit(&p->write_seq, 1, memory_order_release);
            pthread_cond_broadcast(&p->changed);
            continue;
        }
        if (nonblock) { pthread_mutex_unlock(&p->lock); return done ? (ssize_t)done : -PINGUIN_EAGAIN; }
        pthread_mutex_unlock(&p->lock);
        int r = pinguin_wait_interrupted ? pinguin_wait_interrupted() : 0;
        if (r) return done ? (ssize_t)done : r;
        pthread_mutex_lock(&p->lock);
        if (p->len >= PIPE_CAPACITY) timed_wait(p);
    }
    pthread_mutex_unlock(&p->lock);
    return (ssize_t)len;
}

void pinguin_pipe_add_end(struct pinguin_pipe *p, bool write_end) {
    pthread_mutex_lock(&p->lock);
    if (write_end) p->writers++; else p->readers++;
    pthread_mutex_unlock(&p->lock);
}

void pinguin_pipe_close_end(struct pinguin_pipe *p, bool write_end) {
    pthread_mutex_lock(&p->lock);
    if (write_end) {
        p->writers--;
        atomic_fetch_add_explicit(&p->write_seq, 1, memory_order_release);
    } else {
        p->readers--;
        atomic_fetch_add_explicit(&p->read_seq, 1, memory_order_release);
    }
    bool gone = p->readers == 0 && p->writers == 0;
    pthread_cond_broadcast(&p->changed);
    pthread_mutex_unlock(&p->lock);
    if (gone) {
        pthread_mutex_destroy(&p->lock);
        pthread_cond_destroy(&p->changed);
        free(p->data);
        free(p);
    }
}

int pinguin_pipe_poll(struct pinguin_pipe *p, bool write_end) {
    pthread_mutex_lock(&p->lock);
    int r = 0;
    if (write_end) {
        r = p->readers ? 4 : (4 | 8);  // POLLOUT, plus POLLERR without readers
    } else {
        if (p->len) r |= 1;
        if (!p->writers) r |= 16;
    }
    pthread_mutex_unlock(&p->lock);
    return r;
}

size_t pinguin_pipe_available(struct pinguin_pipe *p) {
    pthread_mutex_lock(&p->lock);
    size_t n = p->len;
    pthread_mutex_unlock(&p->lock);
    return n;
}

uint64_t pinguin_pipe_seq(struct pinguin_pipe *p, bool write_end) {
    return atomic_load_explicit(write_end ? &p->read_seq : &p->write_seq, memory_order_acquire);
}
