#include "pinguin_test.h"
#include "x11_modes.h"
#include <string.h>

static void put16(unsigned char *b, unsigned v) { b[0] = (unsigned char)v, b[1] = (unsigned char)(v >> 8); }
static void put32(unsigned char *b, unsigned v) { put16(b, v & 0xffff), put16(b + 2, v >> 16); }

// A client's connection as it goes: its requests and the server's answers, each fed in pieces of `piece` bytes (0:
// whole), but for GetOutputInfo's answer, read whole as Xlib and xcb read an answer this small. With app_width, the
// app makes the screen that size once the client is connected.
static void converse(size_t piece, unsigned char *output_info, size_t output_info_len, int app_width, int app_height) {
    struct x11_modes *m = pinguin_x11_modes_new();
    // The setup request; QueryExtension("RANDR"), sequence 1.
    unsigned char setup[12] = {'l', 0, 11, 0};
    unsigned char query[16] = {98, 0, 4, 0, 5, 0, 0, 0, 'R', 'A', 'N', 'D', 'R'};
    // RandR (major 140) GetScreenResourcesCurrent, sequence 2, and GetOutputInfo, sequence 3.
    unsigned char resources_rq[8] = {140, 25, 2, 0}, output_rq[12] = {140, 9, 3, 0};
    // The setup reply: 4 bytes of vendor, one pixmap format, a screen of 1368x950.
    unsigned char setup_reply[92] = {1, 0, 11, 0, 0, 0, 21, 0};
    put16(setup_reply + 24, 4);
    setup_reply[28] = 1, setup_reply[29] = 1;
    put16(setup_reply + 52 + 20, 1368), put16(setup_reply + 52 + 22, 950);
    // RandR is major 140, its events from 89.
    unsigned char query_reply[32] = {1, 0, 1, 0, 0, 0, 0, 0, 1, 140, 89};
    // One CRTC, one output, three modes: 101 2360x1640, 102 1920x1080, 103 1368x950.
    unsigned char resources[32 + 104] = {1, 0, 2, 0, 26, 0, 0, 0};
    put16(resources + 16, 1), put16(resources + 18, 1), put16(resources + 20, 3);
    const unsigned modes[3][3] = {{101, 2360, 1640}, {102, 1920, 1080}, {103, 1368, 950}};
    for (int i = 0; i < 3; i++) {
        unsigned char *mode = resources + 32 + 8 + 32 * i;
        put32(mode, modes[i][0]), put16(mode + 4, modes[i][1]), put16(mode + 6, modes[i][2]);
    }
    struct {
        unsigned char *data;
        size_t len;
        int answer;
    } steps[] = {{setup, sizeof(setup), 0},          {setup_reply, sizeof(setup_reply), 1},
                 {query, sizeof(query), 0},          {query_reply, sizeof(query_reply), 1},
                 {resources_rq, sizeof(resources_rq), 0}, {resources, sizeof(resources), 1},
                 {output_rq, sizeof(output_rq), 0},  {output_info, output_info_len, 2}};
    for (size_t s = 0; s < sizeof(steps) / sizeof(steps[0]); s++) {
        size_t step = piece && steps[s].answer != 2 ? piece : steps[s].len;
        for (size_t at = 0; at < steps[s].len; at += step) {
            size_t n = steps[s].len - at < step ? steps[s].len - at : step;
            if (steps[s].answer) pinguin_x11_modes_replies(m, steps[s].data + at, n);
            else pinguin_x11_modes_requests(m, steps[s].data + at, n);
        }
        if (s == 1 && app_width) pinguin_x11_screen_size_is(app_width, app_height);
    }
    pinguin_x11_modes_free(m);
}

PINGUIN_TEST(x11_modes_offer_the_screens_size_alone) {
    for (size_t piece = 0; piece <= 7; piece += piece ? 2 : 1) {
        // GetOutputInfo's answer, sequence 3: one CRTC, the three modes (the first preferred), the name "VNC-0".
        unsigned char output_info[32 + 28] = {1, 0, 3, 0, 7, 0, 0, 0};
        put16(output_info + 26, 1), put16(output_info + 28, 3), put16(output_info + 30, 1);
        put16(output_info + 34, 5);
        put32(output_info + 40, 101), put32(output_info + 44, 102), put32(output_info + 48, 103);
        memcpy(output_info + 52, "VNC-0", 5);
        converse(piece, output_info, sizeof(output_info), 0, 0);
        PINGUIN_EXPECT_EQ(pinguin_x11_screen_size(), 1368u << 16 | 950u);
        // The other sizes stand as the screen's own mode; the rest of the answer is as it was.
        for (int i = 0; i < 3; i++) PINGUIN_EXPECT_EQ(output_info[40 + 4 * i], 103);
        PINGUIN_EXPECT_EQ(output_info[28], 3);
        PINGUIN_EXPECT(!memcmp(output_info + 52, "VNC-0", 5));
    }
    // The app made the screen 1920x1080 after the client connected: that mode alone is offered.
    unsigned char output_info[32 + 28] = {1, 0, 3, 0, 7, 0, 0, 0};
    put16(output_info + 26, 1), put16(output_info + 28, 3);
    put32(output_info + 40, 101), put32(output_info + 44, 102), put32(output_info + 48, 103);
    converse(0, output_info, sizeof(output_info), 1920, 1080);
    for (int i = 0; i < 3; i++) PINGUIN_EXPECT_EQ(output_info[40 + 4 * i], 102);
    // A size no mode has: the answer is left as it is.
    put32(output_info + 40, 101), put32(output_info + 44, 102), put32(output_info + 48, 103);
    converse(0, output_info, sizeof(output_info), 1000, 700);
    PINGUIN_EXPECT_EQ(output_info[40], 101);
    PINGUIN_EXPECT_EQ(output_info[44], 102);
    PINGUIN_EXPECT_EQ(output_info[48], 103);
}

PINGUIN_TEST(x11_modes_leave_other_answers_and_clients_alone) {
    // The answer to a request that is no RandR one passes unchanged, whatever it holds; a big-endian client's too.
    for (int big = 0; big < 2; big++) {
        struct x11_modes *m = pinguin_x11_modes_new();
        unsigned char setup[12] = {big ? 'B' : 'l', 0, 11, 0};
        unsigned char geometry[8] = {14, 0, 2, 0};  // GetGeometry, sequence 1
        pinguin_x11_modes_requests(m, setup, sizeof(setup));
        pinguin_x11_modes_requests(m, geometry, sizeof(geometry));
        unsigned char setup_reply[8] = {0, 0, 11, 0, 0, 0, 0, 0};  // refused, without a reason
        pinguin_x11_modes_replies(m, setup_reply, sizeof(setup_reply));
        unsigned char reply[32 + 12] = {1, 0, 1, 0, 3, 0, 0, 0};
        put16(reply + 26, 0), put16(reply + 28, 3);
        put32(reply + 32, 101), put32(reply + 36, 102), put32(reply + 40, 103);
        unsigned char before[sizeof(reply)];
        memcpy(before, reply, sizeof(reply));
        PINGUIN_EXPECT_EQ(pinguin_x11_modes_replies(m, reply, sizeof(reply)), 0u);
        PINGUIN_EXPECT(!memcmp(reply, before, sizeof(reply)));
        pinguin_x11_modes_free(m);
    }
}
