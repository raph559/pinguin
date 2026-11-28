#include "SteamPackages.h"
#include <archive.h>
#include <archive_entry.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <sys/stat.h>
#include <zlib.h>

struct vzip_stream {
    FILE *file;
    size_t remaining;
    int header_sent;
    unsigned char header[13];
    unsigned char contents[128 * 1024];
};

static la_ssize_t read_vzip(struct archive *archive, void *context, const void **data) {
    struct vzip_stream *stream = context;
    if (!stream->header_sent) {
        *data = stream->header;
        stream->header_sent = 1;
        return sizeof(stream->header);
    }
    size_t count = stream->remaining < sizeof(stream->contents) ? stream->remaining : sizeof(stream->contents);
    *data = stream->contents;
    if (fread(stream->contents, 1, count, stream->file) != count) {
        archive_set_error(archive, 0, "The VZip stream ended early.");
        return -1;
    }
    stream->remaining -= count;
    return (la_ssize_t)count;
}

static uint32_t little_endian_u32(const unsigned char *bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

int pinguin_steam_unwrap(const char *path, const char *zip, char *error, size_t capacity) {
    FILE *input = fopen(path, "rb"), *output = NULL;
    struct archive *decoder = NULL;
    unsigned char header[12], trailer[10], buffer[128 * 1024];
    int result = -1;
    snprintf(error, capacity, "invalid or incomplete VZip package");
    if (!input || fread(header, 1, sizeof(header), input) != sizeof(header) || memcmp(header, "VZa", 3) ||
        fseek(input, -(long)sizeof(trailer), SEEK_END)) goto finish;
    long end = ftell(input);
    if (end <= (long)sizeof(header) || fread(trailer, 1, sizeof(trailer), input) != sizeof(trailer) ||
        memcmp(trailer + 8, "zv", 2) || fseek(input, sizeof(header), SEEK_SET)) goto finish;
    uint32_t expected = little_endian_u32(trailer + 4);
    if (!expected || expected > 1024U * 1024 * 1024) goto finish;

    // The header holds the LZMA properties (after "VZa" and a 4-byte time), the footer the unpacked size: together
    // they make the 13-byte header of an LZMA-alone stream.
    struct vzip_stream stream = {.file = input, .remaining = (size_t)end - sizeof(header)};
    memcpy(stream.header, header + 7, 5);
    memcpy(stream.header + 5, trailer + 4, 4);
    struct archive_entry *entry;
    decoder = archive_read_new();
    if (!decoder || archive_read_support_format_raw(decoder) != ARCHIVE_OK ||
        archive_read_append_filter(decoder, ARCHIVE_FILTER_LZMA) != ARCHIVE_OK ||
        archive_read_open(decoder, &stream, NULL, read_vzip, NULL) != ARCHIVE_OK ||
        archive_read_next_header(decoder, &entry) != ARCHIVE_OK) goto finish;
    output = fopen(zip, "wb");
    if (!output) goto finish;
    uint32_t total = 0;
    uLong crc = crc32(0, Z_NULL, 0);
    la_ssize_t count;
    while ((count = archive_read_data(decoder, buffer, sizeof(buffer))) > 0) {
        if ((size_t)count > expected - total || fwrite(buffer, 1, (size_t)count, output) != (size_t)count) goto finish;
        total += (uint32_t)count;
        crc = crc32(crc, buffer, (uInt)count);
    }
    if (!count && total == expected && crc == little_endian_u32(trailer)) result = 0;
    else snprintf(error, capacity, "VZip size or CRC mismatch");
finish:
    if (decoder) {
        const char *detail = archive_error_string(decoder);
        if (result && detail) snprintf(error, capacity, "%s", detail);
        archive_read_free(decoder);
    }
    if (output && fclose(output)) {
        snprintf(error, capacity, "could not write the unwrapped package");
        result = -1;
    }
    if (input) fclose(input);
    return result;
}

// A relative path that stays inside its directory, starting `depth` levels below it.
static int safe_path(const char *path, int depth) {
    if (!path || !*path || path[0] == '/' || path[0] == '\\') return 0;
    while (*path) {
        size_t n = strcspn(path, "/\\");
        if (n == 2 && !strncmp(path, "..", 2)) {
            if (--depth < 0) return 0;
        } else if (n && !(n == 1 && *path == '.')) depth++;
        path += n;
        if (*path) path++;
    }
    return 1;
}

int pinguin_steam_extract(const char *zip, const char *destination, char *error, size_t capacity) {
    // libarchive refuses to extract through a symbolic link anywhere in the path, and iOS app data lives under /var,
    // a link to /private/var: entries are named from the directory's real path.
    char dest[PATH_MAX];
    if (!realpath(destination, dest)) { snprintf(error, capacity, "cannot resolve %s", destination); return -1; }
    struct archive *in = archive_read_new(), *out = archive_write_disk_new();
    struct archive_entry *entry = NULL;
    int result = -1, status;
    snprintf(error, capacity, "cannot open the package");
    if (!in || !out || archive_read_support_format_zip(in) != ARCHIVE_OK ||
        archive_read_open_filename(in, zip, 128 * 1024) != ARCHIVE_OK) goto finish;
    // Entries get their full destination path below (after safe_path), so absolute paths are expected here.
    archive_write_disk_set_options(out, ARCHIVE_EXTRACT_PERM | ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_SECURE_NODOTDOT |
                                            ARCHIVE_EXTRACT_SECURE_SYMLINKS);
    while ((status = archive_read_next_header(in, &entry)) == ARCHIVE_OK) {
        const char *path = archive_entry_pathname(entry);
        if (!safe_path(path, 0)) { snprintf(error, capacity, "unsafe path in package: %s", path ? path : "?"); goto finish; }
        size_t length = strlen(dest) + 1 + strlen(path) + 1;
        char *full = malloc(length);
        if (!full) goto finish;
        snprintf(full, length, "%s/%s", dest, path);
        int depth = 0;
        for (char *c = full + strlen(dest) + 1; *c; c++) {
            if (*c == '\\') *c = '/';
            if (*c == '/') depth++;
        }
        const char *link = archive_entry_symlink(entry);
        int type = archive_entry_filetype(entry);
        int allowed = (type == AE_IFREG || type == AE_IFDIR || (type == AE_IFLNK && safe_path(link, depth))) &&
                      !archive_entry_hardlink(entry);
        archive_entry_set_pathname(entry, full);
        if (!allowed) { free(full); snprintf(error, capacity, "unsupported entry in package"); goto finish; }
        if (archive_write_header(out, entry) != ARCHIVE_OK) { free(full); goto finish; }
        const void *block;
        size_t size;
        la_int64_t offset;
        int r, executable = 0;
        while ((r = archive_read_data_block(in, &block, &size, &offset)) == ARCHIVE_OK) {
            // Valve's zips are MS-DOS archives without Unix modes (0666): programs and scripts, recognised by their
            // first bytes, are made executable as Steam's updater does.
            if (offset == 0 && size >= 4 && (!memcmp(block, "\177ELF", 4) || !memcmp(block, "#!", 2))) executable = 1;
            if (archive_write_data_block(out, block, size, offset) != ARCHIVE_OK) { free(full); goto finish; }
        }
        if (r != ARCHIVE_EOF || archive_write_finish_entry(out) != ARCHIVE_OK) { free(full); goto finish; }
        if (executable && type == AE_IFREG) chmod(full, 0755);
        free(full);
    }
    if (status == ARCHIVE_EOF) result = 0;
finish:
    if (result) {
        const char *why = in ? archive_error_string(in) : NULL;
        if (!why && out) why = archive_error_string(out);
        if (why) snprintf(error, capacity, "%s", why);
    }
    if (in) archive_read_free(in);
    if (out) archive_write_free(out);
    return result;
}
