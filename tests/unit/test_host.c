#include "mdtest.h"
#include "host.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

MD_TEST(jit_executes) {
    md_jit_region region;
    MD_EXPECT_EQ(md_host_jit_reserve(1 << 20, &region), 0);
    static const uint32_t code[] = {0x52800540, 0xd65f03c0};
    memcpy(region.rw, code, sizeof(code));
    md_host_jit_flush(region.rx, sizeof(code));
    int (*fn)(void) = (int (*)(void))region.rx;
    MD_EXPECT_EQ(fn(), 42);
}

MD_TEST(errno_identity_linux) {
    MD_EXPECT_EQ(md_host_errno_to_linux(ENOENT), 2);
    MD_EXPECT_EQ(md_host_errno_to_linux(EAGAIN), 11);
}

static _Atomic uint32_t wait_word;
static _Atomic int woke;

static void *waiter(void *unused) {
    struct timespec timeout = {2, 0};
    md_host_wait(&wait_word, 0, &timeout);
    atomic_store(&woke, atomic_load(&wait_word) == 1);
    return NULL;
}

MD_TEST(wait_wake) {
    pthread_t thread;
    atomic_store(&wait_word, 0);
    atomic_store(&woke, 0);
    pthread_create(&thread, NULL, waiter, NULL);
    struct timespec pause = {0, 50 * 1000 * 1000};
    nanosleep(&pause, NULL);
    atomic_store(&wait_word, 1);
    md_host_wake(&wait_word, 1);
    pthread_join(thread, NULL);
    MD_EXPECT(atomic_load(&woke));
}

MD_TEST(page_size_power_of_two) {
    size_t page = md_host_page_size();
    MD_EXPECT(page >= 4096 && (page & (page - 1)) == 0);
}

MD_TEST(hwcap_clears_cpuid) {
    MD_EXPECT_EQ(md_host_hwcap() & (1u << 11), 0);
}
