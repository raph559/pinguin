#include "pinguin_test.h"
#include "pinguin.h"
#include "syscall.h"
#include <string.h>

// The paths a program opens most come first, with how many of those calls failed; a report starts a new count.
PINGUIN_TEST(path_report_lists_the_most_opened_first) {
    char out[600];
    pinguin_native_path_report(out, sizeof(out));
    for (int i = 0; i < 3; i++) pinguin_syscall_note_path("/home/deck/.steam/registry.vdf", i == 0 ? -2 : 3);
    pinguin_syscall_note_path("/etc/hosts", 4);
    pinguin_native_path_report(out, sizeof(out));
    PINGUIN_EXPECT_EQ(strcmp(out, "/home/deck/.steam/registry.vdf 3 x (1 failed); /etc/hosts 1 x (0 failed)"), 0);
    pinguin_native_path_report(out, sizeof(out));
    PINGUIN_EXPECT_EQ(out[0], 0);
}

// A long path keeps its end, where the file's name is.
PINGUIN_TEST(path_report_shortens_long_paths_to_their_end) {
    char path[200], out[600];
    memset(path, 'a', sizeof(path) - 1);
    path[sizeof(path) - 1] = 0;
    memcpy(path + sizeof(path) - 10, "/file.txt", 9);
    pinguin_syscall_note_path(path, 0);
    pinguin_native_path_report(out, sizeof(out));
    PINGUIN_EXPECT_EQ(strncmp(out, "...", 3), 0);
    PINGUIN_EXPECT_EQ(strstr(out, "/file.txt 1 x (0 failed)") != NULL, 1);
}
