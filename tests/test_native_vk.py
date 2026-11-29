import json
import shutil
import tempfile
import unittest
from pathlib import Path

from native_helpers import BUILD, ROOT, build
from test_native_x11 import mdlinux

LIBS = ROOT / "usr/lib/aarch64-linux-gnu"


class VulkanTests(unittest.TestCase):
    """selftest/vkprobe.c through the guest libvulkan, served by the host's Vulkan (Mesa's lavapipe here, MoltenVK on
    iOS). This covers the generated stubs and signatures, not MoltenVK or Darwin's calling convention."""

    def test_lists_and_uses_a_gpu(self):
        build()
        (ROOT / "opt/pinguin/vk").mkdir(parents=True, exist_ok=True)
        for name in ("libvulkan.so.1", "vkprobe"):
            shutil.copy2(BUILD / "vk" / name, ROOT / "opt/pinguin/vk" / name)
        with tempfile.TemporaryDirectory(prefix="md-vk-") as tmp:
            driver = Path(tmp) / "lvp.json"
            driver.write_text(json.dumps({"file_format_version": "1.0.0",
                                          "ICD": {"library_path": str(LIBS / "libvulkan_lvp.so"),
                                                  "api_version": "1.3.0"}}))
            session = mdlinux(
                [["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "/opt/pinguin/vk/vkprobe"]],
                env=[], options=[], host_libs=ROOT,
                host_env={"MD_TEST_VK": str(LIBS / "libvulkan.so.1"), "VK_DRIVER_FILES": str(driver)})
            try:
                output = session.communicate(timeout=300)[0].decode(errors="replace")
            finally:
                session.kill()
        self.assertIn("vkprobe: passed", output, output[-3000:])
        self.assertIn("filled 16384 of 16384 words", output)
        self.assertEqual(session.returncode, 0, output[-3000:])


if __name__ == "__main__":
    unittest.main()
