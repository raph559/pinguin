## Summary

Explain what this change does and why.

## Verification

- [ ] Built cleanly with `-Wall -Wextra -Werror`
- [ ] `make check` passes with default 4 KiB pages
- [ ] `make check` passes with `MD_NATIVE_PAGE_SIZE=16384`
- [ ] Relevant `tests/test_native_*.py` integration tests pass (if applicable)
- [ ] Updated `docs/syscalls.md` / `docs/architecture.md` / `docs/embedding.md` (if applicable)
