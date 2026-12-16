"""Frame generation on the PC: the Metal source in ios/Engine/FrameGen.m, compiled as C++ through
tools/framegen/msl_shim.h and driven as the app drives it (tools/framegen/fgcpu.cpp), runs the app's own check: a
picture moved by known amounts with a still bar and cross on top, and a patch moved over it another way. Each preset
must beat repeating and blending the frames, keep the bar and cross still and the patch's edges better than a blend,
as the check on a device requires. On build 256's iPhone and on the PC the figures agree (motion 26,6: error 0.26, found
25.6 and 25.5 px; motion -200,8 with the wide search: error 0.03, found 189.4 and 189.2 px).

The source is also compiled by Apple's Metal compiler for the app's iOS target when it is installed (Metal Developer
Tools for Windows, used from WSL; PINGUIN_METAL names it elsewhere): the app compiles the shaders when it starts, so a
mistake would otherwise first show on a device, as frame generation off. Run it by hand after changing FrameGen.m
(clang++ with C++20)."""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
NATIVE = HERE.parent
TOOL = NATIVE / "tools/framegen"
CXX = shutil.which("clang++-18") or shutil.which("clang++")
METAL = os.environ.get("PINGUIN_METAL") or next(
    (p for p in ("/mnt/c/Program Files/Metal Developer Tools/bin/metal.exe", shutil.which("metal")) if p and Path(p).exists()),
    None)


class MetalCompileTests(unittest.TestCase):
    @unittest.skipUnless(METAL, "no Metal compiler (Metal Developer Tools for Windows, or PINGUIN_METAL)")
    def test_the_shaders_compile_for_ios(self):
        # The app's deployment target (ios/tools/package.py). The compiler is a Windows program under WSL: relative
        # paths, with the temporary folder as its working directory.
        with tempfile.TemporaryDirectory(prefix="framegen-metal-") as directory:
            subprocess.run([sys.executable, str(TOOL / "prep.py"), "--metal", str(NATIVE / "ios/Engine/FrameGen.m"),
                            str(Path(directory) / "framegen.metal")], check=True)
            result = subprocess.run([METAL, "-target", "air64-apple-ios15.0", "-c", "framegen.metal", "-o", "framegen.air"],
                                    cwd=directory, capture_output=True, text=True, timeout=300)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertNotIn("error:", result.stderr)


def build(directory):
    subprocess.run([sys.executable, str(TOOL / "prep.py"), str(NATIVE / "ios/Engine/FrameGen.m"),
                    str(directory / "framegen.inc")], check=True)
    subprocess.run([CXX, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unknown-attributes",
                    "-Wno-gnu-anonymous-struct", "-Wno-nested-anon-types", "-I", str(directory), "-I", str(TOOL),
                    "-o", str(directory / "fgcpu"), str(TOOL / "fgcpu.cpp"), "-lpthread"], check=True)
    return directory / "fgcpu"


@unittest.skipUnless(CXX, "no clang++")
class FrameGenCpuTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = Path(tempfile.mkdtemp(prefix="framegen-"))
        cls.fgcpu = build(cls.dir)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir, ignore_errors=True)

    def test_the_presets_pass_the_apps_check(self):
        said = subprocess.run([str(self.fgcpu), "--check", "1310x602"], capture_output=True, text=True,
                              timeout=1800).stdout
        motion = re.findall(r"(\w+) motion (-?\d+),(-?\d+)( without the wide search)?( \(cut\)| \(held\))?: error "
                            r"([\d.]+) \(repeat ([\d.]+), blend ([\d.]+)\), still bar and cross ([\d.]+)", said)
        patch = re.findall(r"(\w+) patch [-\d,]+ over [-\d,]+( \(cut\)| \(held\))?: edges ([\d.]+) \(repeat ([\d.]+), "
                           r"blend ([\d.]+)\), all [\d.]+, still bar and cross ([\d.]+)", said)
        self.assertEqual((len(motion), len(patch)), (16, 4), said)
        for name, _, _, narrow, how, error, again, mixed, still in motion:
            if name == "201" or narrow:
                continue  # reported only, as on a device
            with self.subTest(preset=name, line=f"{error} {again} {mixed} {still}{how}"):
                self.assertLess(float(error), min(float(again), float(mixed)))
                self.assertLessEqual(float(still), 3.0)
                self.assertNotEqual(how, " (cut)")
        for name, how, edges, _, mixed, still in patch:
            if name == "201":
                continue
            with self.subTest(preset=name, patch=f"{edges} {mixed} {still}"):
                self.assertLess(float(edges), float(mixed))
                self.assertLessEqual(float(still), 3.0)
                self.assertNotEqual(how, " (cut)")


if __name__ == "__main__":
    unittest.main()
