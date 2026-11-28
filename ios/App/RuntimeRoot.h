#pragma once
#include <stddef.h>

typedef struct {
    unsigned directories, links, files;
    unsigned copied;  // files that could not be cloned and took space of their own
} runtime_counts;

// Steam stores its Linux runtime without its symbolic links and with some files under other names; PLATFORM/
// usr-mtree.txt.gz says where everything belongs, relative to the runtime's /usr. Builds that as a root at DEST,
// which must not exist: real directories, clones of PLATFORM/files and the links as listed (FEX resolves them inside
// the root), with /etc beside /usr and the merged-/usr links. Returns 0, or -1 with a message in `error`.
int runtime_root_assemble(const char *platform, const char *dest, runtime_counts *counts, char *error, size_t cap);
