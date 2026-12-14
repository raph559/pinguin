// A game's frame loop under a simulated memory limit (core/filemem.c). Buffers made before the floor, a cold heap that
// takes the app under it, then frames: a buffer freed and mapped again, another given back in place (madvise) and
// written again. Both must stay anonymous memory (they cost what sysinfo reports free), while a mapping that adds to
// the total still goes to the file, and so does one that takes back what the file gave back: the cold heap made the
// app fall by more than is left. argv[1]: the floor in MB. With argv[2] "back", the app is under the floor from the
// start and falls by nothing: memory the file gave back, mapped again or in place, comes back in RAM, but buffers
// mapped back to back before any is written take no more than a quarter of the floor leaves. With "small", every
// mapping is in the file (PINGUIN_NATIVE_FILE_MEMORY=always): pieces under 128 KiB given back stay there.
// With "family" (PINGUIN_NATIVE_FAMILY=1), a fork child that runs beside its parent takes the app under the floor and
// unmaps a buffer its parent keeps and gives back in place another: nothing comes back, so a new mapping of that
// size and the memory given back must still go to the file.
static long call(long nr, long a, long b, long c, long d, long e, long f) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}

#define MB (1l << 20)

static void say(const char *text) {
    long n = 0;
    while (text[n]) n++;
    call(64, 1, (long)text, n, 0, 0, 0);
}

static void say_number(long v) {
    char text[24];
    int n = sizeof(text);
    text[--n] = 0;
    text[--n] = ' ';
    if (v < 0) v = -v;
    do text[--n] = (char)('0' + v % 10); while ((v /= 10) && n > 1);
    say(text + n);
}

static __attribute__((noreturn)) void fail(const char *why, long a, long b) {
    say("memrecycle: ");
    say(why);
    say(": ");
    say_number(a);
    say_number(b);
    say("\n");
    call(94, 1, 0, 0, 0, 0, 0);
    for (;;) {}
}

static long allocate(long bytes) {
    long at = call(222, 0, bytes, 3, 0x22, -1, 0);  // mmap private anonymous
    if (at < 0 && at > -4096) fail("mmap", bytes, at);
    return at;
}

static long available(void) {
    long info[32];
    if (call(179, (long)info, 0, 0, 0, 0, 0)) fail("sysinfo", 0, 0);
    return info[5];  // freeram: what the simulated limit leaves
}

static void nap(long ns) {
    long delay[] = {0, ns};
    call(101, (long)delay, 0, 0, 0, 0, 0);  // nanosleep
}

static void fill(long at, long bytes, char value) {
    for (long i = 0; i < bytes; i += 4096) ((volatile char *)at)[i] = value;
}

static void check(long at, long bytes, char value, const char *what) {
    for (long i = 0; i < bytes; i += 4096)
        if (((volatile char *)at)[i] != value) fail(what, i, ((volatile char *)at)[i]);
}

__asm__(".global _start\n_start: mov x0, sp\n b start\n");

static long cost_of_filling(long at, long bytes, char value) {
    long before = available();
    fill(at, bytes, value);
    return before - available();
}

static __attribute__((noreturn)) void back_from_the_file(void) {
    const long frame = 16 * MB, given = 8 * MB;
    long buffer = allocate(frame), reused = allocate(given);
    if (cost_of_filling(buffer, frame, 1) > frame / 4) fail("the first buffer stayed in RAM", 0, 0);
    if (cost_of_filling(reused, given, 1) > given / 4) fail("the second buffer stayed in RAM", 0, 0);
    if (call(215, buffer, frame, 0, 0, 0, 0)) fail("munmap", 0, 0);
    buffer = allocate(frame);
    long cost = cost_of_filling(buffer, frame, 2);
    if (cost < frame * 3 / 4) fail("memory the file gave back stayed in the file", 0, cost);
    if (call(233, reused, given, 4, 0, 0, 0)) fail("madvise", 0, 0);
    check(reused, given, 0, "given back");
    cost = cost_of_filling(reused, given, 2);
    if (cost < given * 3 / 4) fail("memory the file gave back in place stayed in the file", 0, cost);
    check(buffer, frame, 2, "buffer");
    // Twenty buffers kept in the file, given back, then mapped again back to back and written only after: what the
    // file gave back may not all come back in RAM, since none of it shows as used until written.
    enum { N = 20 };
    long many[N];
    for (int i = 0; i < N; i++) {
        many[i] = allocate(frame);
        if (cost_of_filling(many[i], frame, 5) > frame / 4) fail("a buffer stayed in RAM", i, 0);
    }
    for (int i = 0; i < N; i++)
        if (call(215, many[i], frame, 0, 0, 0, 0)) fail("munmap", i, 0);
    for (int i = 0; i < N; i++) many[i] = allocate(frame);
    long before = available();
    for (int i = 0; i < N; i++) fill(many[i], frame, 6);
    cost = before - available();
    if (cost < 4 * frame) fail("none of them came back in RAM", cost, before);
    if (cost > before - 256 * MB + frame) fail("more came back in RAM than the margin leaves", cost, before);
    say("memrecycle: ok\n");
    call(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}

static __attribute__((noreturn)) void small_pieces(void) {
    const long size = 4 * MB, piece = 112 << 10;
    long at = allocate(size);
    if (cost_of_filling(at, size, 1) > size / 4) fail("the mapping stayed in RAM", 0, 0);
    for (long off = 0; off < size; off += 256 << 10)
        if (call(233, at + off, piece, 4, 0, 0, 0)) fail("madvise", off, 0);
    long before = available();
    for (long off = 0; off < size; off += 256 << 10) fill(at + off, piece, 2);
    long cost = before - available();
    if (cost > 16 * piece / 4) fail("pieces given back left the file", cost, before);
    for (long off = 0; off < size; off += 256 << 10) check(at + off, piece, 2, "piece");
    say("memrecycle: ok\n");
    call(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}

static __attribute__((noreturn)) void family(long floor) {
    const long frame = 16 * MB;
    const long given = 8 * MB;
    long buffer = allocate(frame), kept = allocate(given);
    fill(buffer, frame, 1);
    fill(kept, given, 1);
    long pid = call(220, 17, 0, 0, 0, 0, 0);  // fork: clone(SIGCHLD)
    if (pid < 0) fail("fork", pid, 0);
    if (pid == 0) {
        long cold = available() - (floor - 48 * MB);
        if (cold <= 256 * MB) fail("too little left for the cold heap", available(), floor);
        long heap = allocate(cold);
        fill(heap, cold, 7);
        if (available() >= floor) fail("still above the floor", available(), floor);
        for (int i = 0; i < 8; i++) {
            long probe = allocate(256 << 10);
            call(215, probe, 256 << 10, 0, 0, 0, 0);
            nap(500000000);
        }
        // The parent keeps these pages: unmapping them gives nothing back.
        if (call(215, buffer, frame, 0, 0, 0, 0)) fail("munmap", 0, 0);
        long fresh = allocate(frame);
        long cost = cost_of_filling(fresh, frame, 2);
        if (cost > frame / 4) fail("a mapping took back memory another member keeps", cost, available());
        if (call(233, kept, given, 4, 0, 0, 0)) fail("madvise", 0, 0);
        check(kept, given, 0, "given back");
        cost = cost_of_filling(kept, given, 2);
        if (cost > given / 4) fail("memory given back in place took back memory another member keeps", cost, available());
        check(heap, cold, 7, "cold heap");
        call(94, 0, 0, 0, 0, 0, 0);
        for (;;) {}
    }
    int status = -1;
    if (call(260, pid, (long)&status, 0, 0, 0, 0) != pid) fail("wait4", pid, 0);
    if (status != 0) fail("the child failed", status, 0);
    check(buffer, frame, 1, "the parent's buffer");
    check(kept, given, 1, "the parent's buffer given back by its child");
    say("memrecycle: ok\n");
    call(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}

__attribute__((used, noreturn)) static void start(long *sp) {
    const long frame = 16 * MB, given = 8 * MB;
    long floor = 0;
    for (const char *c = sp[0] > 1 ? (const char *)sp[2] : "0"; *c >= '0' && *c <= '9'; c++) floor = floor * 10 + *c - '0';
    floor *= MB;
    if (!floor) fail("no floor given", 0, 0);
    if (sp[0] > 2 && ((const char *)sp[3])[0] == 's') small_pieces();
    if (sp[0] > 2 && ((const char *)sp[3])[0] == 'f') family(floor);
    if (sp[0] > 2) back_from_the_file();
    // Made while far from the limit: anonymous memory.
    long buffer = allocate(frame), reused = allocate(given);
    fill(buffer, frame, 1);
    fill(reused, given, 1);
    // A cold heap takes the app 48 MB under the floor in one mapping.
    long cold = available() - (floor - 48 * MB);
    if (cold <= 256 * MB) fail("too little left for the cold heap", available(), floor);
    long heap = allocate(cold);
    fill(heap, cold, 7);
    if (available() >= floor) fail("still above the floor", available(), floor);
    // Let the trend see the level hold: small mappings sample it.
    for (int i = 0; i < 8; i++) {
        long probe = allocate(256 << 10);
        call(215, probe, 256 << 10, 0, 0, 0, 0);
        nap(500000000);
    }
    for (char f = 2; f < 10; f++) {
        // Freed and mapped again: the same memory, so the same cost.
        if (call(215, buffer, frame, 0, 0, 0, 0)) fail("munmap", f, 0);
        buffer = allocate(frame);
        long before = available();
        fill(buffer, frame, f);
        long cost = before - available();
        if (cost < frame * 3 / 4) fail("a buffer mapped again went to the file", f, cost);
        check(buffer, frame, f, "buffer");
        // Given back in place and written again.
        if (call(233, reused, given, 4, 0, 0, 0)) fail("madvise", f, 0);
        check(reused, given, 0, "given back");
        before = available();
        fill(reused, given, f);
        cost = before - available();
        if (cost < given * 3 / 4) fail("memory given back in place went to the file", f, cost);
        nap(100000000);
    }
    // A mapping that adds to the total goes to the file: it costs nothing under the limit.
    long more = allocate(frame);
    long before = available();
    fill(more, frame, 3);
    long cost = before - available();
    if (cost > frame / 4) fail("new memory stayed in RAM below the floor", cost, before);
    // The file gave it back, but the cold heap fell by more than is left: it stays in the file.
    if (call(215, more, frame, 0, 0, 0, 0)) fail("munmap", 0, 0);
    more = allocate(frame);
    cost = cost_of_filling(more, frame, 4);
    if (cost > frame / 4) fail("memory the file gave back came to RAM after a larger fall", cost, available());
    check(heap, cold, 7, "cold heap");
    if (available() <= 0) fail("over the limit", available(), 0);
    say("memrecycle: ok\n");
    call(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}
