// Which host protection changes took access away, or failed: what a crash log needs when the host refuses an access
// the program's own memory map allows.
#ifndef MD_PROTLOG_H
#define MD_PROTLOG_H

#include <stddef.h>
#include <stdint.h>

// Records a change of [at, at + len) to prot if it leaves no access or failed with error.
void md_prot_note(const void *at, size_t len, int prot, int error, const char *site);
// mprotect, recorded by md_prot_note.
int md_mprotect_at(void *at, size_t len, int prot, const char *site);
#define md_mprotect(at, len, prot) md_mprotect_at((at), (len), (prot), __func__)
// The latest records covering addr, newest first.
void md_prot_describe(uint64_t addr, char *out, size_t cap);

#endif
