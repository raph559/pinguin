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
#include <sys/stat.h>
#include <unistd.h>

#define HOSTERR() (-pinguin_host_errno_to_linux(errno))

enum { MAX_EXEC_REDIRECTS = 16 };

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
        if (handled && n != -PINGUIN_EINVAL) {  // EINVAL: an entry, not a link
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

static void read_dyn_str(int fd, uint64_t strtab_off, uint64_t strtab_max, uint64_t idx, char *out, size_t cap) {
    out[0] = '\0';
    if (!cap || idx >= strtab_max) return;
    size_t want = (size_t)(strtab_max - idx);
    if (want > cap - 1) want = cap - 1;
    ssize_t n = pread(fd, out, want, (off_t)(strtab_off + idx));
    if (n <= 0) { out[0] = '\0'; return; }
    out[n] = '\0';
}

// Reads DT_RPATH (when DT_RUNPATH is absent) or DT_RUNPATH from a little-endian x86-32 or x86-64 ELF.
static void read_x86_rpath(int fd, bool is_elf32, char *rpath, size_t rpath_cap, char *runpath, size_t runpath_cap) {
    rpath[0] = '\0';
    runpath[0] = '\0';
    uint64_t dyn_off = 0, dyn_sz = 0, strtab_vaddr = 0, strsz = 0, rpath_idx = 0, runpath_idx = 0;
    bool has_dyn = false, has_strtab = false, has_rpath = false, has_runpath = false;
    struct { uint64_t off, vaddr, filesz; } loads[64];
    unsigned nloads = 0;

    if (is_elf32) {
        Elf32_Ehdr eh;
        if (pread(fd, &eh, sizeof(eh), 0) != (ssize_t)sizeof(eh) || eh.e_ident[EI_DATA] != ELFDATA2LSB ||
            eh.e_phnum > 64 || eh.e_phentsize != sizeof(Elf32_Phdr))
            return;
        Elf32_Phdr ph[64];
        size_t len = (size_t)eh.e_phnum * sizeof(Elf32_Phdr);
        if (pread(fd, ph, len, (off_t)eh.e_phoff) != (ssize_t)len) return;
        for (int i = 0; i < eh.e_phnum; i++) {
            if (ph[i].p_type == PT_LOAD && nloads < 64)
                loads[nloads++] = (typeof(loads[0])){ph[i].p_offset, ph[i].p_vaddr, ph[i].p_filesz};
            else if (ph[i].p_type == PT_DYNAMIC && !has_dyn) {
                dyn_off = ph[i].p_offset;
                dyn_sz = ph[i].p_filesz;
                has_dyn = true;
            }
        }
        if (!has_dyn || dyn_sz < sizeof(Elf32_Dyn)) return;
        if (dyn_sz > 65536) dyn_sz = 65536;
        Elf32_Dyn *dyn = malloc((size_t)dyn_sz);
        if (!dyn) return;
        ssize_t got = pread(fd, dyn, (size_t)dyn_sz, (off_t)dyn_off);
        size_t count_dyn = got > 0 ? (size_t)got / sizeof(Elf32_Dyn) : 0;
        for (size_t i = 0; i < count_dyn && dyn[i].d_tag != DT_NULL; i++) {
            if (dyn[i].d_tag == DT_STRTAB) { strtab_vaddr = dyn[i].d_val; has_strtab = true; }
            else if (dyn[i].d_tag == DT_STRSZ) strsz = dyn[i].d_val;
            else if (dyn[i].d_tag == DT_RPATH) { rpath_idx = dyn[i].d_val; has_rpath = true; }
            else if (dyn[i].d_tag == DT_RUNPATH) { runpath_idx = dyn[i].d_val; has_runpath = true; }
        }
        free(dyn);
    } else {
        Elf64_Ehdr eh;
        if (pread(fd, &eh, sizeof(eh), 0) != (ssize_t)sizeof(eh) || eh.e_ident[EI_DATA] != ELFDATA2LSB ||
            eh.e_phnum > 64 || eh.e_phentsize != sizeof(Elf64_Phdr))
            return;
        Elf64_Phdr ph[64];
        size_t len = (size_t)eh.e_phnum * sizeof(Elf64_Phdr);
        if (pread(fd, ph, len, (off_t)eh.e_phoff) != (ssize_t)len) return;
        for (int i = 0; i < eh.e_phnum; i++) {
            if (ph[i].p_type == PT_LOAD && nloads < 64)
                loads[nloads++] = (typeof(loads[0])){ph[i].p_offset, ph[i].p_vaddr, ph[i].p_filesz};
            else if (ph[i].p_type == PT_DYNAMIC && !has_dyn) {
                dyn_off = ph[i].p_offset;
                dyn_sz = ph[i].p_filesz;
                has_dyn = true;
            }
        }
        if (!has_dyn || dyn_sz < sizeof(Elf64_Dyn)) return;
        if (dyn_sz > 65536) dyn_sz = 65536;
        Elf64_Dyn *dyn = malloc((size_t)dyn_sz);
        if (!dyn) return;
        ssize_t got = pread(fd, dyn, (size_t)dyn_sz, (off_t)dyn_off);
        size_t count_dyn = got > 0 ? (size_t)got / sizeof(Elf64_Dyn) : 0;
        for (size_t i = 0; i < count_dyn && dyn[i].d_tag != DT_NULL; i++) {
            if (dyn[i].d_tag == DT_STRTAB) { strtab_vaddr = dyn[i].d_val; has_strtab = true; }
            else if (dyn[i].d_tag == DT_STRSZ) strsz = dyn[i].d_val;
            else if (dyn[i].d_tag == DT_RPATH) { rpath_idx = dyn[i].d_val; has_rpath = true; }
            else if (dyn[i].d_tag == DT_RUNPATH) { runpath_idx = dyn[i].d_val; has_runpath = true; }
        }
        free(dyn);
    }
    if (!has_strtab || (!has_rpath && !has_runpath)) return;
    uint64_t strtab_off = 0, strtab_max = 0;
    bool mapped = false;
    for (unsigned i = 0; i < nloads; i++) {
        if (strtab_vaddr >= loads[i].vaddr && strtab_vaddr < loads[i].vaddr + loads[i].filesz) {
            uint64_t delta = strtab_vaddr - loads[i].vaddr;
            strtab_off = loads[i].off + delta;
            strtab_max = loads[i].filesz - delta;
            if (strsz && strsz < strtab_max) strtab_max = strsz;
            mapped = true;
            break;
        }
    }
    if (!mapped) return;
    if (has_runpath) read_dyn_str(fd, strtab_off, strtab_max, runpath_idx, runpath, runpath_cap);
    else if (has_rpath) read_dyn_str(fd, strtab_off, strtab_max, rpath_idx, rpath, rpath_cap);
}

static bool is_ident_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

static void expand_rpath_entry(const char *in, size_t in_len, const char *origin, const char *lib_tok,
                               char *out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; i < in_len && j + 1 < cap;) {
        if (in[i] == '$') {
            const char *rep = NULL;
            size_t skip = 0;
            if (i + 7 <= in_len && !memcmp(in + i, "$ORIGIN", 7) && (i + 7 == in_len || !is_ident_char(in[i + 7]))) {
                rep = origin; skip = 7;
            } else if (i + 9 <= in_len && !memcmp(in + i, "${ORIGIN}", 9)) {
                rep = origin; skip = 9;
            } else if (i + 4 <= in_len && !memcmp(in + i, "$LIB", 4) && (i + 4 == in_len || !is_ident_char(in[i + 4]))) {
                rep = lib_tok; skip = 4;
            } else if (i + 6 <= in_len && !memcmp(in + i, "${LIB}", 6)) {
                rep = lib_tok; skip = 6;
            }
            if (rep) {
                size_t rlen = strlen(rep);
                if (j + rlen >= cap) rlen = cap - 1 - j;
                memcpy(out + j, rep, rlen);
                j += rlen;
                i += skip;
                continue;
            }
        }
        out[j++] = in[i++];
    }
    out[j] = '\0';
}

static bool skip_hwcap_dir(const char *dir) {
    return !dir[0] || !strcmp(dir, "/") || !strcmp(dir, "/lib") || !strcmp(dir, "/lib64") ||
           !strcmp(dir, "/usr/lib") || !strcmp(dir, "/usr/lib64") || !strcmp(dir, "/usr/lib/i386-linux-gnu") ||
           !strcmp(dir, "/usr/lib/x86_64-linux-gnu") || !strncmp(dir, "/opt/pinguin/", 13) ||
           strstr(dir, "/steamrtarm64") != NULL;
}

static bool is_guest_dir(struct pinguin_proc *p, const char *guest_abs) {
    struct stat st;
    return fstatat(p->root_fd, pinguin_vfs_host_rel(guest_abs), &st, 0) == 0 && S_ISDIR(st.st_mode);
}

static bool path_list_contains(const char *list, const char *item) {
    if (!list || !list[0]) return false;
    size_t len = strlen(item);
    for (const char *cur = list; *cur;) {
        const char *colon = strchr(cur, ':');
        size_t n = colon ? (size_t)(colon - cur) : strlen(cur);
        if (n == len && !memcmp(cur, item, len)) return true;
        cur = colon ? colon + 1 : cur + n;
    }
    return false;
}

typedef struct {
    char *buf;
    size_t len, cap;
} path_buf;

static void path_buf_add(path_buf *b, const char *item, const char *existing_ld) {
    if (!item || !item[0]) return;
    if (path_list_contains(b->buf, item) || path_list_contains(existing_ld, item)) return;
    size_t ilen = strlen(item);
    size_t need = b->len + (b->len ? 1 : 0) + ilen + 1;
    if (need > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 1024;
        while (ncap < need) ncap *= 2;
        char *nb = realloc(b->buf, ncap);
        if (!nb) return;
        b->buf = nb;
        b->cap = ncap;
    }
    if (b->len) b->buf[b->len++] = ':';
    memcpy(b->buf + b->len, item, ilen);
    b->len += ilen;
    b->buf[b->len] = '\0';
}

static void probe_hwcap_sub(struct pinguin_proc *p, const char *dir, const char *sub, path_buf *out,
                            const char *existing_ld) {
    char cand[PINGUIN_PATH_MAX];
    int n = snprintf(cand, sizeof(cand), "%s/%s", dir, sub);
    if (n > 0 && n < (int)sizeof(cand) && is_guest_dir(p, cand)) path_buf_add(out, cand, existing_ld);
}

// glibc 2.37+ removed legacy hwcap subdirectories (i686/, x86_64/, tls/, sse2/, cmov/) from ld.so's RPATH and
// LD_LIBRARY_PATH search. Many older Linux games (e.g. Feral Interactive ports) keep their bundled libraries in
// <rpath>/i686 or <rpath>/x86_64 with DT_RPATH=$ORIGIN/../lib. Probe only existing legacy subdirectories.
static void probe_legacy_hwcaps(struct pinguin_proc *p, const char *dir, bool is_elf32, path_buf *out,
                                const char *existing_ld) {
    if (skip_hwcap_dir(dir)) return;
    char cand[PINGUIN_PATH_MAX];
    if (is_elf32) {
        if (snprintf(cand, sizeof(cand), "%s/tls", dir) < (int)sizeof(cand) && is_guest_dir(p, cand)) {
            if (snprintf(cand, sizeof(cand), "%s/tls/i686", dir) < (int)sizeof(cand) && is_guest_dir(p, cand)) {
                probe_hwcap_sub(p, dir, "tls/i686/sse2/cmov", out, existing_ld);
                probe_hwcap_sub(p, dir, "tls/i686/sse2", out, existing_ld);
                probe_hwcap_sub(p, dir, "tls/i686/cmov", out, existing_ld);
                path_buf_add(out, cand, existing_ld);
            }
            if (snprintf(cand, sizeof(cand), "%s/tls/sse2", dir) < (int)sizeof(cand) && is_guest_dir(p, cand)) {
                probe_hwcap_sub(p, dir, "tls/sse2/cmov", out, existing_ld);
                path_buf_add(out, cand, existing_ld);
            }
            probe_hwcap_sub(p, dir, "tls/cmov", out, existing_ld);
            probe_hwcap_sub(p, dir, "tls", out, existing_ld);
        }
        if (snprintf(cand, sizeof(cand), "%s/i686", dir) < (int)sizeof(cand) && is_guest_dir(p, cand)) {
            probe_hwcap_sub(p, dir, "i686/sse2/cmov", out, existing_ld);
            probe_hwcap_sub(p, dir, "i686/sse2", out, existing_ld);
            probe_hwcap_sub(p, dir, "i686/cmov", out, existing_ld);
            path_buf_add(out, cand, existing_ld);
        }
        if (snprintf(cand, sizeof(cand), "%s/sse2", dir) < (int)sizeof(cand) && is_guest_dir(p, cand)) {
            probe_hwcap_sub(p, dir, "sse2/cmov", out, existing_ld);
            path_buf_add(out, cand, existing_ld);
        }
        probe_hwcap_sub(p, dir, "cmov", out, existing_ld);
    } else {
        if (snprintf(cand, sizeof(cand), "%s/tls", dir) < (int)sizeof(cand) && is_guest_dir(p, cand)) {
            probe_hwcap_sub(p, dir, "tls/x86_64", out, existing_ld);
            path_buf_add(out, cand, existing_ld);
        }
        probe_hwcap_sub(p, dir, "x86_64", out, existing_ld);
    }
}

static void probe_rpath_list(struct pinguin_proc *p, const char *raw, const char *origin, bool is_elf32,
                             path_buf *out, const char *existing_ld) {
    if (!raw || !raw[0]) return;
    const char *lib_tok = is_elf32 ? "lib" : "lib64";
    for (const char *cur = raw; *cur;) {
        const char *colon = strchr(cur, ':');
        size_t n = colon ? (size_t)(colon - cur) : strlen(cur);
        if (n > 0) {
            char expanded[PINGUIN_PATH_MAX], resolved[PINGUIN_PATH_MAX];
            expand_rpath_entry(cur, n, origin, lib_tok, expanded, sizeof(expanded));
            if (expanded[0] && !pinguin_vfs_resolve(p, PINGUIN_AT_FDCWD, expanded, PINGUIN_FOLLOW_LAST, resolved))
                probe_legacy_hwcaps(p, resolved, is_elf32, out, existing_ld);
        }
        cur = colon ? colon + 1 : cur + n;
    }
}

// Returns a newly allocated envp with any existing legacy hwcap subdirectories added to LD_LIBRARY_PATH (preserving
// DT_RPATH > LD_LIBRARY_PATH > DT_RUNPATH precedence), or NULL if nothing needed adding. Caller frees both *ld_out
// and the returned array.
static const char **build_x86_hwcap_env(struct pinguin_proc *p, int fd, const char *abs, bool is_elf32,
                                        const char *const *envp, char **ld_out) {
    *ld_out = NULL;
    char rpath[4096], runpath[4096];
    read_x86_rpath(fd, is_elf32, rpath, sizeof(rpath), runpath, sizeof(runpath));

    const char *orig_ld = NULL;
    size_t envc = count(envp), ld_idx = SIZE_MAX;
    for (size_t i = 0; i < envc; i++) {
        if (!strncmp(envp[i], "LD_LIBRARY_PATH=", 16)) {
            orig_ld = envp[i] + 16;
            ld_idx = i;
            break;
        }
    }
    if (!rpath[0] && !runpath[0] && (!orig_ld || !orig_ld[0])) return NULL;

    char origin[PINGUIN_PATH_MAX];
    const char *slash = strrchr(abs, '/');
    if (slash && slash > abs) {
        size_t dlen = (size_t)(slash - abs);
        if (dlen >= sizeof(origin)) dlen = sizeof(origin) - 1;
        memcpy(origin, abs, dlen);
        origin[dlen] = '\0';
    } else {
        snprintf(origin, sizeof(origin), "/");
    }

    path_buf pre = {0}, mid = {0}, post = {0};
    probe_rpath_list(p, rpath, origin, is_elf32, &pre, orig_ld);
    if (orig_ld && orig_ld[0]) {
        for (const char *cur = orig_ld; *cur;) {
            const char *colon = strchr(cur, ':');
            size_t n = colon ? (size_t)(colon - cur) : strlen(cur);
            if (n > 0 && n < PINGUIN_PATH_MAX) {
                char ent[PINGUIN_PATH_MAX], resolved[PINGUIN_PATH_MAX];
                memcpy(ent, cur, n);
                ent[n] = '\0';
                if (!pinguin_vfs_resolve(p, PINGUIN_AT_FDCWD, ent, PINGUIN_FOLLOW_LAST, resolved))
                    probe_legacy_hwcaps(p, resolved, is_elf32, &mid, orig_ld);
            }
            cur = colon ? colon + 1 : cur + n;
        }
    }
    probe_rpath_list(p, runpath, origin, is_elf32, &post, orig_ld);

    if (!pre.len && !mid.len && !post.len) {
        free(pre.buf);
        free(mid.buf);
        free(post.buf);
        return NULL;
    }

    size_t orig_len = orig_ld ? strlen(orig_ld) : 0;
    size_t total = 16 + pre.len + mid.len + orig_len + post.len + 4;
    char *ld_env = malloc(total);
    const char **nenv = calloc(envc + 2, sizeof(char *));
    if (!ld_env || !nenv) {
        free(ld_env);
        free(nenv);
        free(pre.buf);
        free(mid.buf);
        free(post.buf);
        return NULL;
    }
    size_t pos = 0;
    memcpy(ld_env, "LD_LIBRARY_PATH=", 16);
    pos = 16;
    const char *parts[4] = {pre.buf, mid.buf, orig_ld, post.buf};
    bool first = true;
    for (int k = 0; k < 4; k++) {
        if (!parts[k] || !parts[k][0]) continue;
        for (const char *cur = parts[k]; *cur;) {
            const char *colon = strchr(cur, ':');
            size_t plen = colon ? (size_t)(colon - cur) : strlen(cur);
            if (plen > 0) {
                // Skip entries already emitted by an earlier section (e.g. RPATH and LD_LIBRARY_PATH sharing a dir).
                ld_env[pos] = '\0';
                bool dup = false;
                for (const char *prev = ld_env + 16; *prev;) {
                    const char *pc = strchr(prev, ':');
                    size_t n = pc ? (size_t)(pc - prev) : strlen(prev);
                    if (n == plen && !memcmp(prev, cur, plen)) { dup = true; break; }
                    prev = pc ? pc + 1 : prev + n;
                }
                if (!dup) {
                    if (!first) ld_env[pos++] = ':';
                    memcpy(ld_env + pos, cur, plen);
                    pos += plen;
                    first = false;
                }
            }
            cur = colon ? colon + 1 : cur + plen;
        }
    }
    ld_env[pos] = '\0';
    free(pre.buf);
    free(mid.buf);
    free(post.buf);

    for (size_t i = 0; i < envc; i++) nenv[i] = envp[i];
    if (ld_idx != SIZE_MAX) nenv[ld_idx] = ld_env;
    else { nenv[envc] = ld_env; nenv[envc + 1] = NULL; }
    *ld_out = ld_env;
    return nenv;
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
        bool is_elf32 = eh[EI_CLASS] == ELFCLASS32 && machine == EM_386;
        bool is_elf64 = eh[EI_CLASS] == ELFCLASS64 && machine == EM_X86_64;
        if ((is_elf32 || is_elf64) && depth < 4) {
            char x86_interp[PINGUIN_PATH_MAX];
            if (get_x86_interp(x86_interp) && strcmp(abs, x86_interp) != 0) {
                char *ld_env = NULL;
                const char **nenv = build_x86_hwcap_env(p, fd, abs, is_elf32, envp, &ld_env);
                close(fd);
                int r = load_wrapped(p, x86_interp, abs, argv, nenv ? nenv : envp, entry, sp, depth + 1);
                free(nenv);
                free(ld_env);
                return r;
            }
        }
    }
    // FEX self-re-execing via /proc/self/exe for a child x86 binary passed as argv[1]: apply legacy hwcap probe to
    // that child as well (no-op if its directories are already in LD_LIBRARY_PATH).
    char *fex_ld_env = NULL;
    const char **fex_nenv = NULL;
    bool fex_x86_32 = false;
    if (suffix_matches(abs, "/FEX", 4) && argv && argv[0] && argv[1] && argv[1][0] && argv[1][0] != '-') {
        char child_abs[PINGUIN_PATH_MAX];
        int cfd = open_guest(p, argv[1], child_abs);
        if (cfd >= 0) {
            uint8_t ceh[20];
            if (pread(cfd, ceh, sizeof(ceh), 0) == (ssize_t)sizeof(ceh) && memcmp(ceh, ELFMAG, SELFMAG) == 0) {
                uint16_t cmach = (uint16_t)ceh[18] | ((uint16_t)ceh[19] << 8);
                bool c32 = ceh[EI_CLASS] == ELFCLASS32 && cmach == EM_386;
                bool c64 = ceh[EI_CLASS] == ELFCLASS64 && cmach == EM_X86_64;
                if (c32 || c64) fex_nenv = build_x86_hwcap_env(p, cfd, child_abs, c32, envp, &fex_ld_env);
                fex_x86_32 = c32;
            }
            close(cfd);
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
        p->x86_32 = fex_x86_32;
        // The kernel starts brk on a page boundary; glibc's malloc asserts it.
        p->brk_start = p->brk_cur = p->brk_end = (exe->load_end + pinguin_mm_page() - 1) & ~(pinguin_mm_page() - 1);
        r = build_stack(p, exe, has_interp ? interp : NULL, path, argv, fex_nenv ? fex_nenv : envp, sp);
        *entry = has_interp ? interp->base + interp->eh.e_entry : exe->base + exe->eh.e_entry;
    }
    free(fex_nenv);
    free(fex_ld_env);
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
