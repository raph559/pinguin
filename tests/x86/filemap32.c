// An i386 program (freestanding, raw int 0x80 system calls) that maps a file as Chromium's base::MemoryMappedFile
// does with icudtl.dat: open read-only, the size from fstat64, then mmap2(NULL, size, PROT_READ, MAP_SHARED, fd, 0).
// Tomb Raider's CEF failed that ("Couldn't mmap .../Tomb Raider/bin/icudtl.dat") and aborted.
// The file is argv[1]; each 32-bit word of it holds its own offset. Prints "filemap32: ok" when every step gives
// what Linux gives, else "filemap32: <step> <value>" for each step that does not, then "filemap32: done".
typedef unsigned int u32;
typedef unsigned long long u64;

static int sys(int n, int a, int b, int c, int d, int e, int f) {
    int r;
    __asm__ volatile("push %%ebp\n\tmov %7, %%ebp\n\tint $0x80\n\tpop %%ebp"
                     : "=a"(r) : "a"(n), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e), "g"(f) : "memory");
    return r;
}

static void out(const char *s) {
    int n = 0;
    while (s[n]) n++;
    sys(4, 1, (int)s, n, 0, 0, 0);
}

static void hex(u64 v) {
    char b[19] = "0x";
    int n = 2;
    for (int shift = 60; shift >= 0; shift -= 4) {
        int digit = (int)(v >> shift) & 15;
        if (n > 2 || digit || !shift) b[n++] = "0123456789abcdef"[digit];
    }
    b[n] = 0;
    out(b);
}

static int bad;

static void report(const char *step, u64 value) {
    bad++;
    out("filemap32: ");
    out(step);
    out(" ");
    hex(value);
    out("\n");
}

static int failed(int r) { return r < 0 && r > -4096; }

// The words at the start, the middle and the end of a mapping of the file.
static void check_words(const char *step, int at, u32 size) {
    u32 offsets[3] = {0, size / 2 & ~3u, size - 4};
    for (int i = 0; i < 3; i++) {
        u32 word = *(volatile u32 *)(at + offsets[i]);
        if (word != offsets[i]) report(step, offsets[i]);
    }
}

struct stat64 {  // i386
    u64 st_dev;
    u32 pad0, ino32, mode, nlink, uid, gid;
    u64 rdev;
    u32 pad3;
    long long size __attribute__((packed, aligned(4)));
    u32 blksize;
    u64 blocks;
    u32 atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
    u64 ino;
} __attribute__((packed));

struct statx {
    u32 mask, blksize;
    u64 attributes;
    u32 nlink, uid, gid;
    unsigned short mode, pad1;
    u64 ino, size, blocks, attributes_mask;
    char rest[256 - 64];
};

void start(int *stack) {
    const char *path = (const char *)stack[2];
    if (stack[0] < 2) {
        out("filemap32: no file named\n");
        sys(1, 2, 0, 0, 0, 0, 0);
    }
    int fd = sys(5, (int)path, 0x88000, 0, 0, 0, 0);  // open(path, O_RDONLY | O_LARGEFILE | O_CLOEXEC)
    if (failed(fd)) {
        report("open", (u32)-fd);
        out("filemap32: done\n");
        sys(1, 1, 0, 0, 0, 0, 0);
    }
    struct stat64 st;
    for (u32 i = 0; i < sizeof(st); i++) ((char *)&st)[i] = (char)0xa5;
    int r = sys(197, fd, (int)&st, 0, 0, 0, 0);  // fstat64
    if (failed(r)) report("fstat64", (u32)-r);
    u32 size = (u32)st.size;
    if ((u64)st.size >> 32) report("fstat64 size", (u64)st.size);
    if ((st.mode & 0170000) != 0100000) report("fstat64 mode", st.mode);
    struct stat64 at;
    r = sys(300, -100, (int)path, (int)&at, 0, 0, 0);  // fstatat64(AT_FDCWD, path, &at, 0)
    if (failed(r)) report("fstatat64", (u32)-r);
    else if (at.size != st.size) report("fstatat64 size", (u64)at.size);
    struct statx sx;
    r = sys(383, fd, (int)"", 0x1000, 0x7ff, (int)&sx, 0);  // statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS)
    if (failed(r)) {
        if (r != -38) report("statx", (u32)-r);
    } else if (sx.size != (u64)st.size) report("statx size", sx.size);
    u32 high = 0, low = 0;
    u64 end = 0;
    r = sys(140, fd, (int)high, (int)low, (int)&end, 2, 0);  // _llseek(fd, 0, &end, SEEK_END)
    if (failed(r)) report("_llseek", (u32)-r);
    else if (end != (u64)st.size) report("_llseek size", end);
    sys(140, fd, 0, 0, (int)&end, 0, 0);
    int map = sys(192, 0, (int)size, 1, 1, fd, 0);  // mmap2(NULL, size, PROT_READ, MAP_SHARED, fd, 0)
    if (failed(map)) report("mmap2 shared", (u32)-map);
    else check_words("mapped shared, wrong word at", map, size);
    int private = sys(192, 0, (int)size, 1, 2, fd, 0);  // the same, MAP_PRIVATE
    if (failed(private)) report("mmap2 private", (u32)-private);
    else check_words("mapped private, wrong word at", private, size);
    u32 word = 0;
    r = sys(180, fd, (int)&word, 4, (int)(size - 4), 0, 0);  // pread64(fd, &word, 4, size - 4)
    if (r != 4 || word != size - 4) report("pread64", (u32)r);
    out(bad ? "filemap32: done\n" : "filemap32: ok\n");
    sys(1, bad ? 1 : 0, 0, 0, 0, 0, 0);
    for (;;) {}
}

// The kernel enters with the stack holding argc, then argv: start gets its address.
__asm__(".globl _start\n_start:\n\txor %ebp, %ebp\n\tmov %esp, %eax\n\tpush %eax\n\tcall start\n");
