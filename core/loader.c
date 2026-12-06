#define _GNU_SOURCE
#include "loader.h"
#include "host.h"
#include "linux_abi.h"
#include "pinguin.h"
#include "mm.h"
#include "vfs.h"
#include "elf_types.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define HOSTERR() (-pinguin_host_errno_to_linux(errno))

enum { MAX_EXEC_REDIRECTS = 16, ELFCLASS32_L = 1, EM_386_L = 3, EM_X86_64_L = 62 };

static pthread_mutex_t exec_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static char x86_interp_path[PINGUIN_PATH_MAX];
static struct { char suffix[256]; char target[PINGUIN_PATH_MAX]; } exec_redirects[MAX_EXEC_REDIRECTS];
static size_t exec_redirect_count;

void pinguin_native_set_x86_interp(const char *guest_path) {
    pthread_mutex_lock(&exec_cfg_lock);
    if (guest_path && guest_path[0]) snprintf(x86_interp_path, sizeof(x86_interp_path), "%s", guest_path);
    else x86_interp_path[0] = '\0';
    pthread_mutex_unlock(&exec_cfg_lock);
}

void pinguin_native_add_exec_redirect(const char *suffix, const char *replacement) {
    if (!suffix || !suffix[0] || !replacement || !replacement[0]) return;
    pthread_mutex_lock(&exec_cfg_lock);
    if (exec_redirect_count < MAX_EXEC_REDIRECTS) {
        snprintf(exec_redirects[exec_redirect_count].suffix, sizeof(exec_redirects[0].suffix), "%s", suffix);
        snprintf(exec_redirects[exec_redirect_count].target, sizeof(exec_redirects[0].target), "%s", replacement);
        exec_redirect_count++;
    }
    pthread_mutex_unlock(&exec_cfg_lock);
}

void pinguin_native_clear_exec_redirects(void) {
    pthread_mutex_lock(&exec_cfg_lock);
    exec_redirect_count = 0;
    pthread_mutex_unlock(&exec_cfg_lock);
}

static bool get_x86_interp(char out[PINGUIN_PATH_MAX]) {
    pthread_mutex_lock(&exec_cfg_lock);
    bool set = x86_interp_path[0] != '\0';
    if (set) snprintf(out, PINGUIN_PATH_MAX, "%s", x86_interp_path);
    pthread_mutex_unlock(&exec_cfg_lock);
    if (set) return true;
    const char *env = getenv("PINGUIN_NATIVE_X86_INTERP");
    if (env && env[0]) { snprintf(out, PINGUIN_PATH_MAX, "%s", env); return true; }
    return false;
}

static bool suffix_matches(const char *path, const char *suffix, size_t suf_len) {
    size_t len = strlen(path);
    return suf_len > 0 && len >= suf_len && !memcmp(path + len - suf_len, suffix, suf_len);
}

static bool match_exec_redirect(const char *abs, char target[PINGUIN_PATH_MAX]) {
    pthread_mutex_lock(&exec_cfg_lock);
    for (size_t i = 0; i < exec_redirect_count; i++) {
        if (suffix_matches(abs, exec_redirects[i].suffix, strlen(exec_redirects[i].suffix))) {
            snprintf(target, PINGUIN_PATH_MAX, "%s", exec_redirects[i].target);
            pthread_mutex_unlock(&exec_cfg_lock);
            return strcmp(abs, target) != 0;
        }
    }
    pthread_mutex_unlock(&exec_cfg_lock);
    const char *env = getenv("PINGUIN_NATIVE_EXEC_REDIRECT");
    while (env && *env) {
        const char *comma = strchr(env, ',');
        const char *end = comma ? comma : env + strlen(env);
        const char *eq = memchr(env, '=', (size_t)(end - env));
        if (eq && eq > env && eq + 1 < end && suffix_matches(abs, env, (size_t)(eq - env))) {
            size_t tlen = (size_t)(end - (eq + 1));
            if (tlen >= PINGUIN_PATH_MAX) tlen = PINGUIN_PATH_MAX - 1;
            memcpy(target, eq + 1, tlen);
            target[tlen] = '\0';
            return strcmp(abs, target) != 0;
        }
        env = comma ? comma + 1 : NULL;
    }
    return false;
}

typedef struct {
    Elf64_Ehdr eh;
    Elf64_Phdr ph[64];
    uint64_t base, load_end, phdr_addr;
    char interp[PINGUIN_PATH_MAX];
} image;

static int open_guest(struct pinguin_proc *p, const char *path, char abs[PINGUIN_PATH_MAX]) {
    int r = pinguin_vfs_resolve(p, PINGUIN_AT_FDCWD, path, PINGUIN_FOLLOW_LAST, abs);
    if (r) return r;
    // /proc links such as /proc/self/exe name other files: FEX runs itself again that way for every new program.
    if (pinguin_vfs_is_special(abs)) {
        char target[PINGUIN_PATH_MAX];
        bool handled;
        int n = pinguin_vfs_readlink_special(p, abs, target, sizeof(target) - 1, &handled);
        if (handled) {
            if (n < 0) return n;
            target[n] = 0;
            r = pinguin_vfs_resolve(p, PINGUIN_AT_FDCWD, target, PINGUIN_FOLLOW_LAST, abs);
            if (r) return r;
        }
    }
    int fd = openat(p->root_fd, pinguin_vfs_host_rel(abs), O_RDONLY | O_CLOEXEC);
    return fd < 0 ? HOSTERR() : fd;
}

static int read_headers(int fd, image *im) {
    if (pread(fd, &im->eh, sizeof(im->eh), 0) != (ssize_t)sizeof(im->eh)) return -PINGUIN_ENOEXEC;
    if (memcmp(im->eh.e_ident, ELFMAG, SELFMAG) || im->eh.e_ident[EI_CLASS] != ELFCLASS64 ||
        im->eh.e_machine != EM_AARCH64 || (im->eh.e_type != ET_EXEC && im->eh.e_type != ET_DYN))
        return -PINGUIN_ENOEXEC;
    if (im->eh.e_phnum > 64 || im->eh.e_phentsize != sizeof(Elf64_Phdr)) return -PINGUIN_ENOEXEC;
    size_t len = (size_t)im->eh.e_phnum * sizeof(Elf64_Phdr);
    if (pread(fd, im->ph, len, (off_t)im->eh.e_phoff) != (ssize_t)len) return -PINGUIN_ENOEXEC;
    im->interp[0] = '\0';
    for (int i = 0; i < im->eh.e_phnum; i++) {
        if (im->ph[i].p_type != PT_INTERP) continue;
        size_t n = im->ph[i].p_filesz < sizeof(im->interp) - 1 ? im->ph[i].p_filesz : sizeof(im->interp) - 1;
        if (pread(fd, im->interp, n, (off_t)im->ph[i].p_offset) != (ssize_t)n) return -PINGUIN_ENOEXEC;
        im->interp[n] = '\0';
    }
    return 0;
}

static int prot_of(uint32_t flags) {
    return (flags & PF_R ? PINGUIN_PROT_READ : 0) | (flags & PF_W ? PINGUIN_PROT_WRITE : 0) | (flags & PF_X ? PINGUIN_PROT_EXEC : 0);
}

static int map_image(struct pinguin_proc *p, int fd, image *im, const char *path, uint64_t room) {
    uint64_t page = pinguin_mm_page();
    uint64_t lo = ~0ull, hi = 0;
    for (int i = 0; i < im->eh.e_phnum; i++) {
        const Elf64_Phdr *ph = &im->ph[i];
        if (ph->p_type != PT_LOAD) continue;
        if (ph->p_vaddr < lo) lo = ph->p_vaddr;
        if (ph->p_vaddr + ph->p_memsz > hi) hi = ph->p_vaddr + ph->p_memsz;
    }
    if (lo == ~0ull) return -PINGUIN_ENOEXEC;
    lo &= ~(page - 1);
    hi = (hi + page - 1) & ~(page - 1);
    uint64_t base = 0;
    if (im->eh.e_type == ET_DYN) {
        // Aligned to the page size the guest is told (AT_PAGESZ), which the host may not give by itself.
        // For the program itself, `room` bytes after the image are held too (and stay unrecorded, so the guest sees
        // them free): Linux keeps the area past a program's break clear, and FEX-Emu claims it at startup and gave up
        // on iOS, which places the next mapping right there.
        void *res = pinguin_host_map_anywhere(hi - lo + room + page, 0, 0, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (res == MAP_FAILED) return -PINGUIN_ENOMEM;
        uint64_t raw = (uint64_t)(uintptr_t)res, aligned = (raw + page - 1) & ~(page - 1);
        uint64_t end = aligned + (hi - lo) + room;
        if (aligned > raw) munmap(res, aligned - raw);
        if (end < raw + hi - lo + room + page) munmap((void *)(uintptr_t)end, raw + hi - lo + room + page - end);
        base = aligned - lo;
        if (room) {
            // Record the reservation before loading the segments or looking for the interpreter can fail.
            p->brk_start = base + hi;
            p->brk_room = true;
        }
    } else {
        // A fixed-address image needs exactly its range free: never map over what is already there.
        if (lo < (1ull << 32) && pinguin_mm_low_emulated()) {
            pinguin_log(p, "cannot place a fixed-address (non-PIE) image at 0x%llx: the host keeps that range; this program "
                  "needs a position-independent build", (unsigned long long)lo);
            return -PINGUIN_ENOMEM;
        }
        void *res = mmap((void *)(uintptr_t)lo, hi - lo, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (res == MAP_FAILED) return -PINGUIN_ENOMEM;
        if (res != (void *)(uintptr_t)lo) {
            munmap(res, hi - lo);
            pinguin_log(p, "cannot place a fixed-address (non-PIE) image at 0x%llx: the host keeps that range; this program "
                  "needs a position-independent build", (unsigned long long)lo);
            return -PINGUIN_ENOMEM;
        }
    }
    pinguin_mm_record(p, base + lo, base + hi, 0, PINGUIN_MAP_PRIVATE | PINGUIN_MAP_ANONYMOUS);
    im->phdr_addr = 0;
    for (int i = 0; i < im->eh.e_phnum; i++) {
        const Elf64_Phdr *ph = &im->ph[i];
        if (ph->p_type == PT_PHDR) im->phdr_addr = base + ph->p_vaddr;
        if (ph->p_type != PT_LOAD) continue;
        if (ph->p_offset <= im->eh.e_phoff && im->eh.e_phoff < ph->p_offset + ph->p_filesz && !im->phdr_addr)
            im->phdr_addr = base + ph->p_vaddr + (im->eh.e_phoff - ph->p_offset);
        int prot = prot_of(ph->p_flags);
        uint64_t seg = base + ph->p_vaddr;
        uint64_t map_at = seg & ~4095ull;
        uint64_t head = seg - map_at;
        if (ph->p_filesz) {
            int64_t r = pinguin_mm_map(p, map_at, ph->p_filesz + head, prot | PINGUIN_PROT_WRITE, PINGUIN_MAP_PRIVATE | PINGUIN_MAP_FIXED, fd,
                                  ph->p_offset - head);
            if (r < 0) return (int)r;
        }
        uint64_t file_end = seg + ph->p_filesz, mem_end = seg + ph->p_memsz;
        if (mem_end > file_end) {
            // Guest pages are 4 KiB whatever the host's: the file part covers up to its 4 KiB boundary, so the
            // zero-filled part starts there and no byte of the segment stays outside the map.
            uint64_t zero_end = (file_end + 4095) & ~4095ull;
            if (ph->p_filesz && zero_end > file_end)
                memset((void *)(uintptr_t)file_end, 0, (zero_end < mem_end ? zero_end : mem_end) - file_end);
            uint64_t anon = ph->p_filesz ? zero_end : (seg & ~4095ull);
            if (mem_end > anon) {
                int64_t r = pinguin_mm_map(p, anon, mem_end - anon, prot | PINGUIN_PROT_WRITE,
                                      PINGUIN_MAP_PRIVATE | PINGUIN_MAP_ANONYMOUS | PINGUIN_MAP_FIXED, -1, 0);
                if (r < 0) return (int)r;
            }
        }
        if (!(prot & PINGUIN_PROT_WRITE)) pinguin_mm_protect(p, map_at, (mem_end - map_at), prot);
        if (prot & PINGUIN_PROT_EXEC) pinguin_mm_note_code(map_at, mem_end - map_at, ph->p_offset - head, path);
    }
    im->base = base;
    im->load_end = base + hi;
    return 0;
}

static int load_script(struct pinguin_proc *p, int fd, const char *path, const char *const *argv,
                       const char *const *envp, uint64_t *entry, uint64_t *sp, int depth) ;

static int load(struct pinguin_proc *p, const char *path, const char *const *argv, const char *const *envp,
                uint64_t *entry, uint64_t *sp, int depth);

static size_t count(const char *const *v) {
    size_t n = 0;
    while (v && v[n]) n++;
    return n;
}

static int build_stack(struct pinguin_proc *p, const image *exe, const image *interp, const char *execfn,
                       const char *const *argv, const char *const *envp, uint64_t *sp_out) {
    const uint64_t size = 8ull << 20;
    int64_t base = pinguin_mm_map(p, 0, size, PINGUIN_PROT_READ | PINGUIN_PROT_WRITE, PINGUIN_MAP_PRIVATE | PINGUIN_MAP_ANONYMOUS | PINGUIN_MAP_STACK, -1, 0);
    if (base < 0) return (int)base;
    // A guard page: an overflow faults instead of writing into whatever is mapped below the stack.
    pinguin_mm_protect(p, (uint64_t)base, pinguin_mm_page(), 0);
    uint64_t top = (uint64_t)base + size;
    size_t argc = count(argv), envc = count(envp);
    // Strings at the top of the stack.
    uint64_t at = top;
    uint64_t *argp = calloc(argc + 1, sizeof(uint64_t)), *envpp = calloc(envc + 1, sizeof(uint64_t));
    if (!argp || !envpp) { free(argp); free(envpp); return -PINGUIN_ENOMEM; }
#define PUSH_STR(s) ({ size_t _n = strlen(s) + 1; at -= _n; memcpy((void *)(uintptr_t)at, (s), _n); at; })
    uint64_t execfn_at = PUSH_STR(execfn);
    for (size_t i = 0; i < envc; i++) envpp[i] = PUSH_STR(envp[i]);
    for (size_t i = 0; i < argc; i++) argp[i] = PUSH_STR(argv[i]);
    uint64_t platform = PUSH_STR("aarch64");
#undef PUSH_STR
    at &= ~15ull;
    at -= 16;
    uint64_t random_at = at;
    int rfd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (rfd >= 0) { ssize_t ignored = read(rfd, (void *)(uintptr_t)random_at, 16); (void)ignored; close(rfd); }
    // Guests are told 4 KiB pages whatever the host's: AArch64 Linux software is built for them, and glibc's loader
    // rejects a library whose segments are only 4 KiB-congruent (Steam's libSDL3) when told 16 KiB. The guest map
    // keeps 4 KiB granularity on 16 KiB hosts and copies file data a host page cannot map in place.
    uint64_t aux[][2] = {
        {PINGUIN_AT_PHDR, exe->phdr_addr}, {PINGUIN_AT_PHENT, sizeof(Elf64_Phdr)}, {PINGUIN_AT_PHNUM, exe->eh.e_phnum},
        {PINGUIN_AT_PAGESZ, 4096}, {PINGUIN_AT_BASE, interp ? interp->base : 0}, {PINGUIN_AT_FLAGS, 0},
        {PINGUIN_AT_ENTRY, exe->base + exe->eh.e_entry}, {PINGUIN_AT_UID, 1000}, {PINGUIN_AT_EUID, 1000}, {PINGUIN_AT_GID, 1000},
        {PINGUIN_AT_EGID, 1000}, {PINGUIN_AT_HWCAP, pinguin_host_hwcap()}, {PINGUIN_AT_HWCAP2, pinguin_host_hwcap2()}, {PINGUIN_AT_CLKTCK, 100},
        {PINGUIN_AT_SECURE, 0}, {PINGUIN_AT_RANDOM, random_at}, {PINGUIN_AT_EXECFN, execfn_at}, {PINGUIN_AT_PLATFORM, platform},
        {PINGUIN_AT_MINSIGSTKSZ, 5120}, {PINGUIN_AT_NULL, 0},
    };
    size_t words = 1 + argc + 1 + envc + 1 + sizeof(aux) / sizeof(uint64_t);
    at -= words * 8;
    at &= ~15ull;
    uint64_t *w = (uint64_t *)(uintptr_t)at;
    *w++ = argc;
    for (size_t i = 0; i < argc; i++) *w++ = argp[i];
    *w++ = 0;
    for (size_t i = 0; i < envc; i++) *w++ = envpp[i];
    *w++ = 0;
    memcpy(w, aux, sizeof(aux));
    free(argp);
    free(envpp);
    *sp_out = at;
    return 0;
}

static int load_wrapped(struct pinguin_proc *p, const char *wrapper, const char *orig_abs, const char *const *argv,
                        const char *const *envp, uint64_t *entry, uint64_t *sp, int depth) {
    size_t argc = count(argv);
    const char **nargv = calloc(argc + 3, sizeof(char *));
    if (!nargv) return -PINGUIN_ENOMEM;
    size_t k = 0;
    nargv[k++] = wrapper;
    nargv[k++] = orig_abs;
    for (size_t i = 1; i < argc; i++) nargv[k++] = argv[i];
    nargv[k] = NULL;
    int r = load(p, wrapper, nargv, envp, entry, sp, depth);
    free(nargv);
    return r;
}

static int load(struct pinguin_proc *p, const char *path, const char *const *argv, const char *const *envp,
                uint64_t *entry, uint64_t *sp, int depth) {
    char abs[PINGUIN_PATH_MAX];
    int fd = open_guest(p, path, abs);
    if (fd < 0) return fd;
    if (depth == 0) {
        char redirect[PINGUIN_PATH_MAX];
        if (match_exec_redirect(abs, redirect)) {
            close(fd);
            return load_wrapped(p, redirect, abs, argv, envp, entry, sp, depth + 1);
        }
    }
    char magic[2] = {0};
    if (pread(fd, magic, 2, 0) == 2 && magic[0] == '#' && magic[1] == '!') {
        int r = depth < 4 ? load_script(p, fd, abs, argv, envp, entry, sp, depth) : -PINGUIN_ELOOP;
        close(fd);
        return r;
    }
    // binfmt_misc-style dispatch for x86-64 and i386 ELFs when an interpreter is configured.
    uint8_t eh[20];
    if (pread(fd, eh, sizeof(eh), 0) == (ssize_t)sizeof(eh) && memcmp(eh, ELFMAG, SELFMAG) == 0) {
        uint16_t machine = (uint16_t)eh[18] | ((uint16_t)eh[19] << 8);
        bool is_x86 = (eh[EI_CLASS] == ELFCLASS64 && machine == EM_X86_64_L) ||
                      (eh[EI_CLASS] == ELFCLASS32_L && machine == EM_386_L);
        if (is_x86 && depth < 4) {
            char x86_interp[PINGUIN_PATH_MAX];
            if (get_x86_interp(x86_interp) && strcmp(abs, x86_interp) != 0) {
                close(fd);
                return load_wrapped(p, x86_interp, abs, argv, envp, entry, sp, depth + 1);
            }
        }
    }
    image *exe = calloc(1, sizeof(*exe)), *interp = calloc(1, sizeof(*interp));
    int r = !exe || !interp ? -PINGUIN_ENOMEM : read_headers(fd, exe);
    if (!r) r = map_image(p, fd, exe, abs, pinguin_brk_room());
    close(fd);
    bool has_interp = !r && exe->interp[0];
    if (has_interp) {
        char iabs[PINGUIN_PATH_MAX];
        int ifd = open_guest(p, exe->interp, iabs);
        if (ifd < 0) r = ifd;
        else {
            r = read_headers(ifd, interp);
            if (!r) r = map_image(p, ifd, interp, iabs, 0);
            close(ifd);
        }
    }
    if (!r) {
        snprintf(p->exe, sizeof(p->exe), "%s", abs);
        // The kernel starts brk on a page boundary; glibc's malloc asserts it.
        p->brk_start = p->brk_cur = p->brk_end = (exe->load_end + pinguin_mm_page() - 1) & ~(pinguin_mm_page() - 1);
        r = build_stack(p, exe, has_interp ? interp : NULL, path, argv, envp, sp);
        *entry = has_interp ? interp->base + interp->eh.e_entry : exe->base + exe->eh.e_entry;
    }
    free(exe);
    free(interp);
    return r;
}

static int load_script(struct pinguin_proc *p, int fd, const char *path, const char *const *argv,
                       const char *const *envp, uint64_t *entry, uint64_t *sp, int depth) {
    char line[256];
    ssize_t n = pread(fd, line, sizeof(line) - 1, 0);
    if (n < 3) return -PINGUIN_ENOEXEC;
    line[n] = '\0';
    char *nl = strchr(line, '\n');
    if (nl) *nl = '\0';
    char *interp = line + 2;
    while (*interp == ' ' || *interp == '\t') interp++;
    char *arg = interp;
    while (*arg && *arg != ' ' && *arg != '\t') arg++;
    if (*arg) {
        *arg++ = '\0';
        while (*arg == ' ' || *arg == '\t') arg++;
        char *end = arg + strlen(arg);
        while (end > arg && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) *--end = '\0';
    }
    if (!*interp) return -PINGUIN_ENOEXEC;
    size_t argc = count(argv);
    const char **nargv = calloc(argc + 4, sizeof(char *));
    if (!nargv) return -PINGUIN_ENOMEM;
    size_t k = 0;
    nargv[k++] = interp;
    if (*arg) nargv[k++] = arg;
    nargv[k++] = path;
    for (size_t i = 1; i < argc; i++) nargv[k++] = argv[i];
    nargv[k] = NULL;
    int r = load(p, interp, nargv, envp, entry, sp, depth + 1);
    free(nargv);
    return r;
}

int pinguin_elf_load(struct pinguin_proc *p, const char *guest_path, const char *const *argv, const char *const *envp,
                uint64_t *entry, uint64_t *sp) {
    return load(p, guest_path, argv, envp, entry, sp, 0);
}
