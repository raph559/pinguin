## Summary

What this changes and why.

## Checks

- [ ] Builds with no warnings under `-Wall -Wextra -Werror`
- [ ] `make check` passes with the default 4 KiB pages
- [ ] `make check` passes with `PINGUIN_NATIVE_PAGE_SIZE=16384`
- [ ] The relevant `tests/test_native_*.py` tests pass, if any apply
- [ ] `docs/syscalls.md`, `docs/architecture.md` or `docs/embedding.md` updated, if needed
