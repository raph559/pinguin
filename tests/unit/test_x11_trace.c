#include "pinguin_test.h"
#include "proc.h"
#include "x11_trace.h"
#include <fcntl.h>
#include <unistd.h>

PINGUIN_TEST(x11_trace_counts_complete_requests_only) {
    struct pinguin_proc p = {.log_fd = open("/dev/null", O_WRONLY)};
    struct x11_trace x = {.need = 12};
    // Auth bytes and the image body resemble MapWindow and KillClient.
    // The following CopyArea has a BIG-REQUESTS length word.
    const unsigned char stream[] = {
        'l',0,11,0,0,0,1,0,3,0,0,0, 8,0,2,0,1,0,0,0,
        72,2,8,0, 4,0,0,0, 0,0,0,0, 2,0,1,0, 0,0,0,0, 0,24,0,0, 113,0,2,0,1,0,0,0,
        62,0,0,0, 8,0,0,0, 4,0,0,0, 9,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 2,0,1,0
    };
    for (size_t i = 0; i < sizeof(stream); i++) {
        pinguin_x11_requests(&x, &p, 1, stream + i, 1);
        if (i == 50) PINGUIN_EXPECT_EQ(x.draws, 0);
    }
    PINGUIN_EXPECT_EQ(x.draws, 2);
    PINGUIN_EXPECT_EQ(x.requests, 2);
    PINGUIN_EXPECT_EQ(x.maps, 0);
    PINGUIN_EXPECT_EQ(x.reports, 2);
    PINGUIN_EXPECT_EQ(x.last_target, 9);
    for (int i = 0; i < 50; i++) pinguin_x11_requests(&x, &p, 1, stream + 20, sizeof(stream) - 20);
    PINGUIN_EXPECT_EQ(x.reports, 2);
    // Repeated icon pixmaps must not exhaust the budget for a window.
    const unsigned char create[32] = {1,0,8,0,9,0,0,0,1,0,0,0,0,0,0,0,80,0,60,0};
    pinguin_x11_requests(&x, &p, 1, create, sizeof(create));
    for (int i = 0; i < 50; i++) pinguin_x11_requests(&x, &p, 1, stream + 52, sizeof(stream) - 52);
    PINGUIN_EXPECT_EQ(x.window_copies, 50);
    PINGUIN_EXPECT(x.reports > 3 && x.reports <= 12);
    const unsigned char bad[] = {62,0,1,0};
    pinguin_x11_requests(&x, &p, 1, bad, sizeof(bad));
    PINGUIN_EXPECT_EQ(x.need, 0);
    close(p.log_fd);
}
