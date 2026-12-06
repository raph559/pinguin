#pragma once
#include <stdio.h>

typedef void (*pinguin_test_fn)(int *failed);
void pinguin_test_register(const char *name, pinguin_test_fn fn);

#define PINGUIN_TEST(name)                                                              \
    static void pinguin_test_##name(int *pinguin_failed);                                    \
    __attribute__((constructor)) static void pinguin_test_register_##name(void) {       \
        pinguin_test_register(#name, pinguin_test_##name);                                   \
    }                                                                              \
    static void pinguin_test_##name(int *pinguin_failed)

#define PINGUIN_EXPECT(cond)                                                            \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "  %s:%d: expected %s\n", __FILE__, __LINE__, #cond);  \
            *pinguin_failed = 1;                                                        \
        }                                                                          \
    } while (0)

#define PINGUIN_EXPECT_EQ(actual, expected)                                             \
    do {                                                                           \
        unsigned long long pinguin_a = (unsigned long long)(actual);                    \
        unsigned long long pinguin_e = (unsigned long long)(expected);                  \
        if (pinguin_a != pinguin_e) {                                                        \
            fprintf(stderr, "  %s:%d: %s == 0x%llx, expected 0x%llx\n", __FILE__,  \
                    __LINE__, #actual, pinguin_a, pinguin_e);                                \
            *pinguin_failed = 1;                                                        \
        }                                                                          \
    } while (0)
