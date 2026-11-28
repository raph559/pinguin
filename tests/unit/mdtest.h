#pragma once
#include <stdio.h>

typedef void (*md_test_fn)(int *failed);
void md_test_register(const char *name, md_test_fn fn);

#define MD_TEST(name)                                                              \
    static void md_test_##name(int *md_failed);                                    \
    __attribute__((constructor)) static void md_test_register_##name(void) {       \
        md_test_register(#name, md_test_##name);                                   \
    }                                                                              \
    static void md_test_##name(int *md_failed)

#define MD_EXPECT(cond)                                                            \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "  %s:%d: expected %s\n", __FILE__, __LINE__, #cond);  \
            *md_failed = 1;                                                        \
        }                                                                          \
    } while (0)

#define MD_EXPECT_EQ(actual, expected)                                             \
    do {                                                                           \
        unsigned long long md_a = (unsigned long long)(actual);                    \
        unsigned long long md_e = (unsigned long long)(expected);                  \
        if (md_a != md_e) {                                                        \
            fprintf(stderr, "  %s:%d: %s == 0x%llx, expected 0x%llx\n", __FILE__,  \
                    __LINE__, #actual, md_a, md_e);                                \
            *md_failed = 1;                                                        \
        }                                                                          \
    } while (0)
