#ifndef __APPLE__
#define _GNU_SOURCE
#endif
#include "RuntimeRoot.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif

enum { PATH_CAP = 1024, LINE_CAP = 8192 };

static int fail(char *error, size_t cap, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(error, cap, format, args);
    va_end(args);
    return -1;
}

// Undoes mtree's escapes in place: \ooo is the byte with that octal value.
static void unescape(char *s) {
    char *out = s;
    while (*s) {
        if (s[0] == '\\' && s[1] >= '0' && s[1] <= '3' && s[2] >= '0' && s[2] <= '7' && s[3] >= '0' && s[3] <= '7') {
            *out++ = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 + (s[3] - '0'));
            s += 4;
        } else {
            *out++ = *s++;
        }
    }
    *out = 0;
}

// "./a/b" naming something below the starting directory: no empty or ".." component.
static bool inside(const char *path) {
    if (strncmp(path, "./", 2) || !path[2]) return false;
    for (const char *part = path + 2;; ) {
        size_t n = strcspn(part, "/");
        if (!n || (n == 2 && !memcmp(part, "..", 2))) return false;
        if (!part[n]) return true;
        part += n + 1;
    }
}

// Creates the directories above `path`, from `start` characters on.
static int parents(char *path, size_t start) {
    for (char *slash = strchr(path + start, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash = 0;
        int r = mkdir(path, 0755);
        *slash = '/';
        if (r && errno != EEXIST) return -1;
    }
    return 0;
}

static int copy(const char *from, const char *to) {
    int in = open(from, O_RDONLY);
    if (in < 0) return -1;
    int out = open(to, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (out < 0) { close(in); return -1; }
    char buffer[65536];
    ssize_t n;
    while ((n = read(in, buffer, sizeof(buffer))) > 0)
        if (write(out, buffer, (size_t)n) != n) { n = -1; break; }
    close(in);
    if (close(out)) n = -1;
    return n < 0 ? -1 : 0;
}

static int place_file(const char *from, const char *to, runtime_counts *counts) {
#ifdef __APPLE__
    if (!clonefile(from, to, 0)) return 0;
    if (errno == ENOENT) return -1;
#endif
    if (copy(from, to)) return -1;
    counts->copied++;
    return 0;
}

int runtime_root_assemble(const char *platform, const char *dest, runtime_counts *counts, char *error, size_t cap) {
    memset(counts, 0, sizeof(*counts));
    char manifest[PATH_CAP], target[PATH_CAP], source[PATH_CAP], line[LINE_CAP];
    snprintf(manifest, sizeof(manifest), "%s/usr-mtree.txt.gz", platform);
    gzFile in = gzopen(manifest, "rb");
    if (!in) return fail(error, cap, "cannot open %s", manifest);
    snprintf(target, sizeof(target), "%s/usr", dest);
    int result = 0;
    if (mkdir(dest, 0755) || mkdir(target, 0755)) result = fail(error, cap, "cannot create %s: %s", dest, strerror(errno));
    while (!result && gzgets(in, line, sizeof(line))) {
        size_t length = strlen(line);
        if (length && line[length - 1] != '\n' && !gzeof(in)) { result = fail(error, cap, "manifest line too long"); break; }
        char *save = NULL, *path = strtok_r(line, " \n", &save);
        if (!path || path[0] == '#' || !strcmp(path, ".")) continue;
        char *type = NULL, *link = NULL, *contents = NULL, *mode = NULL, *size = NULL;
        for (char *word; (word = strtok_r(NULL, " \n", &save));) {
            if (!strncmp(word, "type=", 5)) type = word + 5;
            else if (!strncmp(word, "link=", 5)) link = word + 5;
            else if (!strncmp(word, "contents=", 9)) contents = word + 9;
            else if (!strncmp(word, "mode=", 5)) mode = word + 5;
            else if (!strncmp(word, "size=", 5)) size = word + 5;
        }
        unescape(path);
        if (link) unescape(link);
        if (contents) unescape(contents);
        if (!type || !inside(path) || (contents && !inside(contents))) {
            result = fail(error, cap, "unexpected manifest entry %s", path);
            break;
        }
        const char *name = path + 2;
        // The runtime's /usr/etc is the root's /etc, as the links naming /etc expect.
        bool etc = !strncmp(name, "etc", 3) && (!name[3] || name[3] == '/');
        int n = snprintf(target, sizeof(target), "%s/%s%s", dest, etc ? "" : "usr/", name);
        if (n < 0 || n >= (int)sizeof(target) || parents(target, strlen(dest) + 1)) {
            result = fail(error, cap, "cannot create the directories of %s", name);
            break;
        }
        if (!strcmp(type, "dir")) {
            if (mkdir(target, 0755) && errno != EEXIST) result = fail(error, cap, "directory %s: %s", name, strerror(errno));
            counts->directories++;
        } else if (!strcmp(type, "link") && link) {
            if (symlink(link, target)) result = fail(error, cap, "link %s: %s", name, strerror(errno));
            counts->links++;
        } else if (!strcmp(type, "file")) {
            snprintf(source, sizeof(source), "%s/files/%s", platform, contents ? contents + 2 : name);
            if (place_file(source, target, counts)) {
                // An empty file need not be stored at all.
                int empty = size && !strcmp(size, "0") ? open(target, O_WRONLY | O_CREAT | O_EXCL, 0644) : -1;
                if (empty < 0) result = fail(error, cap, "file %s from %s: %s", name, source, strerror(errno));
                else close(empty);
            }
            if (!result && chmod(target, mode ? (mode_t)strtoul(mode, NULL, 8) & 0777 : 0644))
                result = fail(error, cap, "mode of %s: %s", name, strerror(errno));
            counts->files++;
        } else {
            result = fail(error, cap, "unexpected manifest entry %s of type %s", name, type);
        }
    }
    int code = 0;
    gzerror(in, &code);
    if (!result && code != Z_OK && code != Z_STREAM_END) result = fail(error, cap, "damaged %s", manifest);
    gzclose(in);
    if (!result && !counts->files) result = fail(error, cap, "%s lists no files", manifest);
    static const char *const merged[] = {"bin", "sbin", "lib", "lib32", "lib64"};
    for (size_t i = 0; !result && i < sizeof(merged) / sizeof(merged[0]); i++) {
        struct stat st;
        char within[16];
        snprintf(target, sizeof(target), "%s/usr/%s", dest, merged[i]);
        if (stat(target, &st)) continue;
        snprintf(within, sizeof(within), "usr/%s", merged[i]);
        snprintf(target, sizeof(target), "%s/%s", dest, merged[i]);
        if (symlink(within, target)) result = fail(error, cap, "link %s: %s", merged[i], strerror(errno));
    }
    return result;
}

static const char *const MULTIARCH_DIRS[2] = {"usr/lib/x86_64-linux-gnu", "usr/lib/i386-linux-gnu"};

// Core C/C++ runtime and graphics/driver libraries must always come from the base runtime (SteamRT 4) or FEX thunks,
// never from an older fallback layer such as scout (1070560).
static bool is_core_runtime_lib(const char *name) {
    static const char *const blocked[] = {
        "libc.so.", "libm.so.", "libdl.so.", "libpthread.so.", "librt.so.", "libresolv.so.",
        "libnss_", "libnsl.so.", "libanl.so.", "libBrokenLocale.so.", "libmvec.so.", "libthread_db.so.",
        "ld-linux", "libgcc_s.so.", "libstdc++.so.",
        "libGL.so.", "libGLX", "libGLdispatch", "libOpenGL.so.", "libEGL", "libGLES",
        "libvulkan.so.", "libdrm", "libgbm.so.", "libwayland-",
    };
    for (size_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++)
        if (!strncmp(name, blocked[i], strlen(blocked[i]))) return true;
    return false;
}

static size_t major_key_len(const char *name, const char *so) {
    return so[3] == '.' ? (size_t)(so + 4 - name) + strcspn(so + 4, ".") : strlen(name);
}

static void append_added(char *added, size_t added_cap, const char *name, bool *truncated) {
    if (!added_cap || *truncated) return;
    size_t used = strlen(added), nlen = strlen(name);
    if (used + nlen + 7 < added_cap) {
        snprintf(added + used, added_cap - used, "%s%s", used ? ", " : "", name);
    } else {
        if (used + 5 < added_cap) snprintf(added + used, added_cap - used, "%s...", used ? ", " : "");
        *truncated = true;
    }
}

static int add_missing_arch(const char *extra, const char *dest, const char *libs, char *added, size_t added_cap,
                            bool *truncated, bool *opened_any, char *error, size_t cap) {
    char from[PATH_CAP], to[PATH_CAP], link[PATH_CAP];
    struct stat dst_dir;
    snprintf(to, sizeof(to), "%s/%s", dest, libs);
    if (stat(to, &dst_dir) || !S_ISDIR(dst_dir.st_mode)) return 0;
    snprintf(from, sizeof(from), "%s/%s", extra, libs);
    DIR *dir = opendir(from);
    if (!dir) {
        if (errno == ENOENT) return 0;
        return fail(error, cap, "cannot open %s: %s", from, strerror(errno));
    }
    *opened_any = true;
    // First the names to add, all decided on DEST as the runtime made it: a library whose name up to its major version
    // (libSDL2-2.0.so.0 for libSDL2-2.0.so.0.3200.4) DEST has is the runtime's to give, in whatever version it has.
    size_t listed = 0, list_cap = 4096;
    char *list = malloc(list_cap);
    if (!list) { closedir(dir); return fail(error, cap, "out of memory"); }
    for (struct dirent *entry; (entry = readdir(dir));) {
        const char *name = entry->d_name, *so = strstr(name, ".so");
        if (strncmp(name, "lib", 3) || !so || is_core_runtime_lib(name)) continue;
        size_t key = major_key_len(name, so);
        struct stat st;
        snprintf(to, sizeof(to), "%s/%s/%.*s", dest, libs, (int)key, name);
        if (!lstat(to, &st)) continue;
        snprintf(to, sizeof(to), "%s/%s/%s", dest, libs, name);
        if (!lstat(to, &st)) continue;
        size_t length = strlen(name) + 1;
        if (listed + length > list_cap) {
            char *grown = realloc(list, list_cap *= 2);
            if (!grown) { free(list); closedir(dir); return fail(error, cap, "out of memory"); }
            list = grown;
        }
        memcpy(list + listed, name, length);
        listed += length;
    }
    closedir(dir);
    int count = 0;
    runtime_counts unused = {0};
    for (size_t at = 0; at < listed; at += strlen(list + at) + 1) {
        const char *name = list + at;
        struct stat st;
        snprintf(to, sizeof(to), "%s/%s/%s", dest, libs, name);
        if (!lstat(to, &st)) continue;
        snprintf(from, sizeof(from), "%s/%s/%s", extra, libs, name);
        if (lstat(from, &st)) continue;
        if (S_ISLNK(st.st_mode)) {
            ssize_t n = readlink(from, link, sizeof(link) - 1);
            if (n >= 0) link[n] = 0;
            if (n < 0 || symlink(link, to)) { count = fail(error, cap, "link %s: %s", name, strerror(errno)); break; }
        } else if (S_ISREG(st.st_mode)) {
            if (place_file(from, to, &unused) || chmod(to, st.st_mode & 0777)) {
                count = fail(error, cap, "file %s: %s", name, strerror(errno));
                break;
            }
        } else {
            continue;
        }
        count++;
        append_added(added, added_cap, name, truncated);
    }
    free(list);
    return count;
}

int runtime_root_add_missing(const char *extra, const char *dest, char *added, size_t added_cap, char *error,
                             size_t cap) {
    if (added_cap) added[0] = 0;
    bool truncated = false, opened_any = false;
    int total = 0;
    for (size_t i = 0; i < 2; i++) {
        int n = add_missing_arch(extra, dest, MULTIARCH_DIRS[i], added, added_cap, &truncated, &opened_any, error, cap);
        if (n < 0) return -1;
        total += n;
    }
    if (!opened_any) return fail(error, cap, "cannot open %s/%s: %s", extra, MULTIARCH_DIRS[0], strerror(ENOENT));
    return total;
}

typedef struct {
    unsigned arch;
    bool is_link;
    mode_t mode;
    char *name;
    char *src;  // symlink target when is_link, else host source file path
} scout_item;

static void free_scout_items(scout_item *items, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(items[i].name);
        free(items[i].src);
    }
    free(items);
}

// Scout's libnss3 opens these modules at runtime. Keep the matching integrity files beside them.
// No other subtrees (in particular old glibc modules and graphics drivers) belong in this fallback.
static bool scout_nss_module(const char *name) {
    static const char *const files[] = {
        "libsoftokn3.so", "libsoftokn3.chk", "libfreebl3.so", "libfreebl3.chk", "libfreeblpriv3.so",
        "libfreeblpriv3.chk", "libnssdbm3.so", "libnssdbm3.chk", "libnssckbi.so",
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++)
        if (!strcmp(name, files[i])) return true;
    return false;
}

int runtime_root_add_scout_missing(const char *scout, const char *dest, char *added, size_t added_cap, char *error,
                                   size_t cap) {
    if (added_cap) added[0] = 0;
    char manifest[PATH_CAP], line[LINE_CAP], to[PATH_CAP], source[PATH_CAP];
    snprintf(manifest, sizeof(manifest), "%s/mtree.txt.gz", scout);
    gzFile in = gzopen(manifest, "rb");
    if (!in) return fail(error, cap, "cannot open %s", manifest);

    bool has_dest[2] = {false, false};
    bool needs_nss[2] = {false, false};
    for (unsigned a = 0; a < 2; a++) {
        struct stat st;
        snprintf(to, sizeof(to), "%s/%s", dest, MULTIARCH_DIRS[a]);
        has_dest[a] = !lstat(to, &st) && S_ISDIR(st.st_mode);
        // A runtime that supplies NSS already has its own modules, sometimes directly in the library directory.
        snprintf(to, sizeof(to), "%s/%s/libnss3.so", dest, MULTIARCH_DIRS[a]);
        needs_nss[a] = lstat(to, &st) && errno == ENOENT;
    }

    static const struct { const char *prefix; unsigned arch; } prefixes[] = {
        {"./steam-runtime/lib/x86_64-linux-gnu/", 0},
        {"./steam-runtime/usr/lib/x86_64-linux-gnu/", 0},
        {"./steam-runtime/lib/i386-linux-gnu/", 1},
        {"./steam-runtime/usr/lib/i386-linux-gnu/", 1},
    };

    scout_item *items = NULL;
    size_t nitems = 0, items_cap = 0;
    int result = 0;
    while (!result && gzgets(in, line, sizeof(line))) {
        size_t length = strlen(line);
        if (length && line[length - 1] != '\n' && !gzeof(in)) { result = fail(error, cap, "manifest line too long"); break; }
        char *save = NULL, *path = strtok_r(line, " \n", &save);
        if (!path || path[0] == '#' || !strcmp(path, ".")) continue;
        char *type = NULL, *link = NULL, *contents = NULL, *mode = NULL;
        for (char *word; (word = strtok_r(NULL, " \n", &save));) {
            if (!strncmp(word, "type=", 5)) type = word + 5;
            else if (!strncmp(word, "link=", 5)) link = word + 5;
            else if (!strncmp(word, "contents=", 9)) contents = word + 9;
            else if (!strncmp(word, "mode=", 5)) mode = word + 5;
        }
        if (!type || (strcmp(type, "file") && strcmp(type, "link"))) continue;
        unescape(path);
        if (!inside(path)) continue;
        unsigned arch = 2;
        const char *name = NULL;
        for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
            size_t plen = strlen(prefixes[i].prefix);
            if (!strncmp(path, prefixes[i].prefix, plen)) {
                arch = prefixes[i].arch;
                name = path + plen;
                break;
            }
        }
        if (arch >= 2 || !has_dest[arch] || !name) continue;
        bool module = needs_nss[arch] && !strncmp(name, "nss/", 4) && scout_nss_module(name + 4);
        const char *so = strstr(name, ".so");
        if (module) {
            if (strcmp(type, "file")) continue;
        } else if (strchr(name, '/') || strncmp(name, "lib", 3) || !so || is_core_runtime_lib(name)) continue;

        // Pass 1: decide against DEST before writing anything so symlinks and their versioned target files match.
        struct stat st;
        const char *base = module ? name + 4 : name;
        size_t key = module ? strlen(base) : major_key_len(name, so);
        snprintf(to, sizeof(to), "%s/%s/%.*s", dest, MULTIARCH_DIRS[arch], (int)key, base);
        if (!lstat(to, &st)) continue;
        snprintf(to, sizeof(to), "%s/%s/%s", dest, MULTIARCH_DIRS[arch], name);
        if (!lstat(to, &st)) continue;

        bool is_link = !strcmp(type, "link");
        const char *src_str = NULL;
        if (is_link) {
            if (!link) continue;
            unescape(link);
            if (!link[0] || strchr(link, '/')) continue;
            src_str = link;
        } else {
            if (contents) {
                unescape(contents);
                if (!inside(contents)) { result = fail(error, cap, "unexpected manifest entry %s", path); break; }
            }
            int n = snprintf(source, sizeof(source), "%s/%s", scout, contents ? contents + 2 : path + 2);
            if (n < 0 || n >= (int)sizeof(source)) continue;
            src_str = source;
        }
        if (nitems == items_cap) {
            size_t ncap = items_cap ? items_cap * 2 : 256;
            scout_item *grown = realloc(items, ncap * sizeof(*items));
            if (!grown) { result = fail(error, cap, "out of memory"); break; }
            items = grown;
            items_cap = ncap;
        }
        char *dup_name = strdup(name), *dup_src = strdup(src_str);
        if (!dup_name || !dup_src) {
            free(dup_name);
            free(dup_src);
            result = fail(error, cap, "out of memory");
            break;
        }
        items[nitems++] = (scout_item){
            .arch = arch,
            .is_link = is_link,
            .mode = mode ? (mode_t)strtoul(mode, NULL, 8) & 0777 : 0644,
            .name = dup_name,
            .src = dup_src,
        };
    }
    int code = 0;
    gzerror(in, &code);
    if (!result && code != Z_OK && code != Z_STREAM_END) result = fail(error, cap, "damaged %s", manifest);
    gzclose(in);
    if (result) {
        free_scout_items(items, nitems);
        return -1;
    }

    int count = 0;
    bool truncated = false;
    runtime_counts unused = {0};
    for (size_t i = 0; i < nitems; i++) {
        const scout_item *it = &items[i];
        struct stat st;
        bool module = !strncmp(it->name, "nss/", 4);
        if (module) {
            int n = snprintf(to, sizeof(to), "%s/%s/nss", dest, MULTIARCH_DIRS[it->arch]);
            if (n < 0 || n >= (int)sizeof(to) || (mkdir(to, 0755) && errno != EEXIST) ||
                lstat(to, &st) || !S_ISDIR(st.st_mode)) {
                count = fail(error, cap, "cannot create NSS directory %s", to);
                break;
            }
        }
        int n = snprintf(to, sizeof(to), "%s/%s/%s", dest, MULTIARCH_DIRS[it->arch], it->name);
        if (n < 0 || n >= (int)sizeof(to)) { count = fail(error, cap, "library path too long"); break; }
        if (!lstat(to, &st)) continue;
        if (it->is_link) {
            if (symlink(it->src, to)) {
                count = fail(error, cap, "link %s: %s", it->name, strerror(errno));
                break;
            }
        } else {
            if (place_file(it->src, to, &unused) || chmod(to, it->mode)) {
                count = fail(error, cap, "file %s from %s: %s", it->name, it->src, strerror(errno));
                break;
            }
        }
        if (module) {
            // A bare dlopen("libsoftokn3.so") searches the multiarch directory. The runtime 4 loader cache
            // has no entries for Scout's nss/ directory. A relative link also works inside FEX's guest root.
            snprintf(to, sizeof(to), "%s/%s/%s", dest, MULTIARCH_DIRS[it->arch], it->name + 4);
            if (symlink(it->name, to) && errno != EEXIST) {
                count = fail(error, cap, "link %s: %s", it->name, strerror(errno));
                break;
            }
        }
        count++;
        append_added(added, added_cap, it->name, &truncated);
    }
    free_scout_items(items, nitems);
    return count;
}

#ifdef RUNTIME_ROOT_TOOL  // tests/test_runtime_root.py builds this on the PC
// runtime-root PLATFORM DEST [EXTRA [SCOUT]]
int main(int argc, char **argv) {
    runtime_counts counts;
    char error[PATH_CAP * 2], added[PATH_CAP * 4];
    if (argc < 3 || argc > 5) return 2;
    if (runtime_root_assemble(argv[1], argv[2], &counts, error, sizeof(error))) {
        fprintf(stderr, "%s\n", error);
        return 1;
    }
    printf("%u directories, %u links, %u files, %u copied\n", counts.directories, counts.links, counts.files,
           counts.copied);
    if (argc >= 4 && strcmp(argv[3], "-")) {
        int n = runtime_root_add_missing(argv[3], argv[2], added, sizeof(added), error, sizeof(error));
        if (n < 0) {
            fprintf(stderr, "%s\n", error);
            return 1;
        }
        printf("added %d: %s\n", n, added);
    }
    if (argc == 5) {
        int n = runtime_root_add_scout_missing(argv[4], argv[2], added, sizeof(added), error, sizeof(error));
        if (n < 0) {
            fprintf(stderr, "%s\n", error);
            return 1;
        }
        printf("scout %d: %s\n", n, added);
    }
    return 0;
}
#endif
