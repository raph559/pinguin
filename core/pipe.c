#include "pipe.h"
#include "linux_abi.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int (*md_wait_interrupted)(void);

struct md_pipe {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    char *data;
    size_t start, len, cap;
    int readers, writers;
};

struct md_pipe *md_pipe_new(void) {
    struct md_pipe *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->changed, NULL);
    p->readers = p->writers = 1;
    return p;
}

static void timed_wait(struct md_pipe *p) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 50 * 1000 * 1000;
    if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
    pthread_cond_timedwait(&p->changed, &p->lock, &until);
}

ssize_t md_pipe_read(struct md_pipe *p, void *buf, size_t len, bool nonblock) {
    pthread_mutex_lock(&p->lock);
    while (p->len == 0 && p->writers > 0) {
        if (nonblock) { pthread_mutex_unlock(&p->lock); return -MD_EAGAIN; }
        if (md_wait_interrupted) {
            pthread_mutex_unlock(&p->lock);
            int r = md_wait_interrupted();
            if (r) return r;
            pthread_mutex_lock(&p->lock);
            if (p->len || p->writers == 0) break;
        }
        timed_wait(p);
    }
    size_t n = len < p->len ? len : p->len;
    memcpy(buf, p->data + p->start, n);
    p->start += n;
    p->len -= n;
    if (!p->len) p->start = 0;
    pthread_cond_broadcast(&p->changed);
    pthread_mutex_unlock(&p->lock);
    return (ssize_t)n;
}

ssize_t md_pipe_write(struct md_pipe *p, const void *buf, size_t len) {
    pthread_mutex_lock(&p->lock);
    if (p->readers == 0) { pthread_mutex_unlock(&p->lock); return -MD_EPIPE; }
    if (p->start + p->len + len > p->cap) {
        if (p->start) { memmove(p->data, p->data + p->start, p->len); p->start = 0; }
        if (p->len + len > p->cap) {
            size_t cap = p->cap ? p->cap : 65536;
            while (cap < p->len + len) cap *= 2;
            char *grown = realloc(p->data, cap);
            if (!grown) { pthread_mutex_unlock(&p->lock); return -MD_ENOMEM; }
            p->data = grown;
            p->cap = cap;
        }
    }
    memcpy(p->data + p->start + p->len, buf, len);
    p->len += len;
    pthread_cond_broadcast(&p->changed);
    pthread_mutex_unlock(&p->lock);
    return (ssize_t)len;
}

void md_pipe_add_end(struct md_pipe *p, bool write_end) {
    pthread_mutex_lock(&p->lock);
    if (write_end) p->writers++; else p->readers++;
    pthread_mutex_unlock(&p->lock);
}

void md_pipe_close_end(struct md_pipe *p, bool write_end) {
    pthread_mutex_lock(&p->lock);
    if (write_end) p->writers--; else p->readers--;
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

int md_pipe_poll(struct md_pipe *p, bool write_end) {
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

size_t md_pipe_available(struct md_pipe *p) {
    pthread_mutex_lock(&p->lock);
    size_t n = p->len;
    pthread_mutex_unlock(&p->lock);
    return n;
}
