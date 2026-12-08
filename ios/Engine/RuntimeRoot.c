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

int runtime_root_add_missing(const char *extra, const char *dest, char *added, size_t added_cap, char *error,
                             size_t cap) {
    static const char libs[] = "usr/lib/x86_64-linux-gnu";
    char from[PATH_CAP], to[PATH_CAP], link[PATH_CAP];
    if (added_cap) added[0] = 0;
    snprintf(from, sizeof(from), "%s/%s", extra, libs);
    DIR *dir = opendir(from);
    if (!dir) return fail(error, cap, "cannot open %s: %s", from, strerror(errno));
    // First the names to add, all decided on DEST as the runtime made it: a library whose name up to its major version
    // (libSDL2-2.0.so.0 for libSDL2-2.0.so.0.3200.4) DEST has is the runtime's to give, in whatever version it has.
    size_t listed = 0, list_cap = 4096;
    char *list = malloc(list_cap);
    if (!list) { closedir(dir); return fail(error, cap, "out of memory"); }
    for (struct dirent *entry; (entry = readdir(dir));) {
        const char *name = entry->d_name, *so = strstr(name, ".so");
        if (strncmp(name, "lib", 3) || !so) continue;
        size_t key = so[3] == '.' ? (size_t)(so + 4 - name) + strcspn(so + 4, ".") : strlen(name);
        struct stat st;
        snprintf(to, sizeof(to), "%s/%s/%.*s", dest, libs, (int)key, name);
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
        size_t used = strlen(added);
        if (used + strlen(name) + 3 < added_cap) snprintf(added + used, added_cap - used, "%s%s", used ? ", " : "", name);
    }
    free(list);
    return count;
}

#ifdef RUNTIME_ROOT_TOOL  // tests/test_runtime_root.py builds this on the PC
// runtime-root PLATFORM DEST [EXTRA]
int main(int argc, char **argv) {
    runtime_counts counts;
    char error[PATH_CAP * 2], added[PATH_CAP * 4];
    if (argc != 3 && argc != 4) return 2;
    if (runtime_root_assemble(argv[1], argv[2], &counts, error, sizeof(error))) {
        fprintf(stderr, "%s\n", error);
        return 1;
    }
    printf("%u directories, %u links, %u files, %u copied\n", counts.directories, counts.links, counts.files,
           counts.copied);
    if (argc == 4) {
        int n = runtime_root_add_missing(argv[3], argv[2], added, sizeof(added), error, sizeof(error));
        if (n < 0) {
            fprintf(stderr, "%s\n", error);
            return 1;
        }
        printf("added %d: %s\n", n, added);
    }
    return 0;
}
#endif
