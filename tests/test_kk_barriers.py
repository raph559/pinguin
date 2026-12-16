"""KosmicKrisp's barriers as Metal sees them, from its own code built on the PC without a Metal device."""
import glob
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[1] / "tools/kosmickrisp"
COMMIT = re.search(r"^commit=(\w+)", (TOOLS / "build-kosmickrisp.sh").read_text(), re.M)[1]
MAP = "src/kosmickrisp/bridge/vk_to_mtl_map.c"
TYPES = "src/kosmickrisp/bridge/mtl_types.h"
KHR = Path(os.environ.get("PINGUIN_KHR", Path.home() / ".cache/pinguin/khr/usr/include"))


def mesa_git():
    """A Mesa checkout holding the commit KosmicKrisp is built from: PINGUIN_MESA_GIT, or the source tree
    tools/kosmickrisp/build-kosmickrisp.sh fetched into a cache."""
    candidates = [os.environ.get("PINGUIN_MESA_GIT", "")]
    candidates += sorted(glob.glob(str(Path.home() / f".cache/pinguin*/kosmickrisp/src-{COMMIT[:12]}-*")))
    for path in filter(None, candidates):
        if subprocess.run(["git", "-C", path, "cat-file", "-e", f"{COMMIT}^{{commit}}"],
                          capture_output=True).returncode == 0:
            return path
    return None


PROBE = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>
#include "mtl_types.h"
#define u_foreach_bit64(b, dword) \
   for (uint64_t __dword = (dword), b; ((b) = __builtin_ffsll(__dword) - 1, __dword); __dword &= ~(1ull << (b)))
%s
int main(void) {
    /* What a draw reads before it draws: also read by a compute dispatch when KosmicKrisp unrolls the draw or runs its
     * vertex stage as compute, so a barrier before those reads holds dispatches too, as source and as destination. */
    const VkPipelineStageFlagBits2 reads[] = {VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
                                              VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT,
                                              VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT};
    for (unsigned i = 0; i < sizeof(reads) / sizeof(reads[0]); i++) {
        for (int src = 0; src < 2; src++) {
            enum mtl_stages stages = vk_pipeline_stages_to_mtl_stages(reads[i], src, false);
            assert(stages & MTL_STAGE_VERTEX);
            assert(stages & MTL_STAGE_DISPATCH);
        }
    }
    /* A copy's side of the barrier is its blit. */
    assert(vk_pipeline_stages_to_mtl_stages(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, true, false) & MTL_STAGE_BLIT);
    assert(vk_pipeline_stages_to_mtl_stages(VK_PIPELINE_STAGE_2_COPY_BIT, true, false) & MTL_STAGE_BLIT);
    /* Fragment reads keep to the fragment stage. */
    assert(vk_pipeline_stages_to_mtl_stages(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, false, false) == MTL_STAGE_FRAGMENT);
    return 0;
}
"""


@unittest.skipUnless(shutil.which("cc") and shutil.which("git") and mesa_git() and (KHR / "vulkan/vulkan_core.h").exists(),
                     "requires cc, git, the Vulkan headers and a Mesa checkout at KosmicKrisp's commit (PINGUIN_MESA_GIT)")
class BarrierTests(unittest.TestCase):
    def test_a_copy_before_a_draw_holds_the_draws_compute_work_too(self):
        # Garry's Mod's menus made 4300-5400 buffer copies a second on the GPU (iPhone build 348), each followed by a
        # barrier to the draw's index and vertex reads. A draw that KosmicKrisp unrolls (fans, primitive restart,
        # robustness, 8-bit indices) has them read by a compute dispatch first, which the barrier did not hold: in the
        # copy's own compute encoder nothing ordered the copy before it (tools/kosmickrisp/patches/0028).
        with tempfile.TemporaryDirectory(prefix="pinguin-kk-") as tmp:
            for name in (MAP, TYPES):
                text = subprocess.run(["git", "-C", mesa_git(), "show", f"{COMMIT}:{name}"], capture_output=True,
                                      text=True, check=True).stdout
                (Path(tmp) / name).parent.mkdir(parents=True, exist_ok=True)
                (Path(tmp) / name).write_text(text)
            # Our patches to those files, in order.
            for patch in sorted(TOOLS.glob("patches/*.patch")):
                body = patch.read_text(errors="replace")
                touched = [name for name in (MAP, TYPES) if f"+++ b/{name}" in body]
                if touched:
                    subprocess.run(["git", "apply", *(f"--include={name}" for name in touched), patch], cwd=tmp,
                                   check=True)
            source = (Path(tmp) / MAP).read_text()
            function = re.search(r"^enum mtl_stages\nvk_pipeline_stages_to_mtl_stages\(.*?^}\n", source, re.M | re.S)
            self.assertTrue(function, "vk_pipeline_stages_to_mtl_stages not found")
            probe = Path(tmp) / "probe"
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wno-unused-function", "-I", str(KHR), "-I",
                            str((Path(tmp) / TYPES).parent), "-x", "c", "-", "-o", str(probe)],
                           input=(PROBE % function[0]).encode(), check=True)
            subprocess.run([str(probe)], check=True)


if __name__ == "__main__":
    unittest.main()
