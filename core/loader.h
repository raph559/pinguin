#pragma once
#include "proc.h"

// Loads the program at guest_path (an ELF file or a #! script) into p, sets p->exe and p->brk, and builds the
// initial stack. Returns 0 or -errno.
int pinguin_elf_load(struct pinguin_proc *p, const char *guest_path, const char *const *argv, const char *const *envp,
                uint64_t *entry, uint64_t *sp);
