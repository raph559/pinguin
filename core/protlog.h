// Which host protection changes took access away, or failed: what a crash log needs when the host refuses an access
// the program's own memory map allows.
#ifndef PINGUIN_PROTLOG_H
#define PINGUIN_PROTLOG_H

#include <stddef.h>
#include <stdint.h>

// Records a change of [at, at + len) to prot if it leaves no access or failed with error.
void pinguin_prot_note(const void *at, size_t len, int prot, int error, const char *site);
// mprotect, recorded by pinguin_prot_note.
int pinguin_mprotect_at(void *at, size_t len, int prot, const char *site);
#define pinguin_mprotect(at, len, prot) pinguin_mprotect_at((at), (len), (prot), __func__)
// The latest records covering addr, newest first.
void pinguin_prot_describe(uint64_t addr, char *out, size_t cap);

#endif
