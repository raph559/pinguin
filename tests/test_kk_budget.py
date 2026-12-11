"""Exercise the actual KosmicKrisp budget calculations on the PC without a Metal device."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

PATCH = Path(__file__).resolve().parents[1] / "tools/kosmickrisp/patches/0020-kk-app-memory.patch"
HEADER = Path("src/kosmickrisp/vulkan/kk_pinguin_budget.h")

PROBE = r"""
#include "kk_pinguin_budget.h"
#include <assert.h>

#define M (UINT64_C(1) << 20)
int main(void) {
    /* A fixed heap and a changing amount of CPU memory in the same process. */
    uint64_t heap = kk_app_budget(4096*M, 166*M, 2800*M, 0);
    assert(heap == 166*M + 2800*M - KK_APP_RESERVE);
    assert(kk_app_room(heap, 1499*M, 1161*M, 0) == 1161*M - KK_APP_RESERVE);
    assert(kk_app_budget(heap, 1499*M, 1161*M, 0) == 2660*M - KK_APP_RESERVE);
    assert(kk_app_room(heap, 1499*M, KK_APP_RESERVE, 0) == 0);
    assert(kk_app_budget(heap, 1499*M, KK_APP_RESERVE - 1, 0) == 1499*M);
    assert(kk_app_budget(heap, 1499*M, 4096*M, 0) == heap);

    /* Do not promise another allocation the space already reserved by a concurrent call. */
    uint64_t free = KK_APP_RESERVE + 192*M;
    assert(kk_app_room(heap, 1499*M, free, 128*M) == 64*M);
    assert(kk_app_room(heap, 1499*M, free, 192*M) == 0);
    assert(kk_app_room(heap, 1499*M, free, 193*M) == 0);
    assert(kk_app_budget(heap, 1499*M, free, 128*M) == 1563*M);

    /* Zero headroom, Metal beyond the heap and addition near UINT64_MAX. */
    assert(kk_app_room(heap, 0, 0, 0) == 0);
    assert(kk_app_budget(heap, 0, 0, 0) == 1);
    assert(kk_app_room(heap, heap + 1, UINT64_MAX, 0) == 0);
    assert(kk_app_budget(heap, heap + 1, UINT64_MAX, 0) == heap);
    assert(kk_app_budget(UINT64_MAX, UINT64_MAX - 4, UINT64_MAX, 0) == UINT64_MAX);
}
"""


@unittest.skipUnless(shutil.which("cc") and shutil.which("git"), "requires cc and git")
class BudgetTests(unittest.TestCase):
    def test_shared_heap_tracks_the_process_budget(self):
        with tempfile.TemporaryDirectory(prefix="pinguin-budget-") as tmp:
            subprocess.run(["git", "apply", f"--include={HEADER.as_posix()}", PATCH], cwd=tmp, check=True)
            probe = Path(tmp) / "probe"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", HEADER.parent,
                            "-x", "c", "-", "-o", probe], input=PROBE.encode(), cwd=tmp, check=True)
            subprocess.run([probe], check=True)


if __name__ == "__main__":
    unittest.main()
