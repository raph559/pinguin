"""Frame generation on the PC: the Metal source in ios/Engine/FrameGen.m, compiled as C++ through
tools/framegen/msl_shim.h and driven as the app drives it (tools/framegen/fgcpu.cpp), runs the app's own check: a
picture moved by known amounts with a still bar and cross on top, and a patch moved over it another way. Each preset
must beat repeating and blending the frames by far, keep the bar and cross still and the patch's edges better than a
blend, as the check on a device requires, and stay within what the source made before the lighting pass. On the same
made-up blocks at 1310x602, build 250's iPhone and the PC agree line for line (quality, motion 26,6: error 0.25 and 0.26,
found 25.6 px both; motion -200,8: error 0.14 and found 188.3 px both).

Both builds are checked: with the lighting pass (FG_LIGHT=1, what the app compiles first) and without it (its fallback
when that does not compile on a device). The source is also compiled both ways by Apple's Metal compiler for the app's
iOS target when it is installed (Metal Developer Tools for Windows, used from WSL; PINGUIN_METAL names it elsewhere): the
app compiles its shaders when it starts, so a mistake would otherwise first show on a device, as frame generation off.
Run it by hand after changing FrameGen.m (clang++ with C++20); PINGUIN_FRAMEGEN_SOURCE tries another FrameGen.m."""
import contextlib
import fcntl
import json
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
SOURCE = Path(os.environ.get("PINGUIN_FRAMEGEN_SOURCE", NATIVE / "ios/Engine/FrameGen.m"))
METAL = os.environ.get("PINGUIN_METAL") or next(
    (p for p in ("/mnt/c/Program Files/Metal Developer Tools/bin/metal.exe", shutil.which("metal")) if p and Path(p).exists()),
    None)


class MetalCompileTests(unittest.TestCase):
    @unittest.skipUnless(METAL, "no Metal compiler (Metal Developer Tools for Windows, or PINGUIN_METAL)")
    def test_the_shaders_compile_for_ios(self):
        # The app's deployment target (ios/tools/package.py). The compiler is a Windows program under WSL: relative
        # paths, with the temporary folder as its working directory.
        with tempfile.TemporaryDirectory(prefix="framegen-metal-") as directory:
            subprocess.run([sys.executable, str(TOOL / "prep.py"), "--metal", str(SOURCE),
                            str(Path(directory) / "framegen.metal")], check=True)
            # The variants the app tries in turn (FrameGenerator's generatorWithDevice:error:).
            for light, depth in ((1, 1), (1, 0), (0, 0)):
                with self.subTest(FG_LIGHT=light, FG_DEPTH=depth):
                    result = subprocess.run([METAL, "-target", "air64-apple-ios15.0", f"-DFG_LIGHT={light}",
                                             f"-DFG_DEPTH={depth}", "-c", "framegen.metal", "-o", "framegen.air"],
                                            cwd=directory, capture_output=True, text=True, timeout=300)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertNotIn("error:", result.stderr)


@contextlib.contextmanager
def one_at_a_time():
    # fgcpu uses 2 threads (FGCPU_THREADS): one run at a time on the machine, even from test processes started side by
    # side, keeps these tests to 2 cores.
    with open(os.path.join(tempfile.gettempdir(), "pinguin-fgcpu.lock"), "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        yield


def run_fgcpu(arguments, timeout=1800):
    with one_at_a_time():
        return subprocess.run(arguments, capture_output=True, text=True, timeout=timeout).stdout


def build(directory, light):
    # With the lighting pass and depth (what the app compiles first), or without either (its last fallback).
    name = f"fgcpu-{light}"
    subprocess.run([sys.executable, str(TOOL / "prep.py"), *([] if light else ["--no-light", "--no-depth"]), str(SOURCE),
                    str(directory / "framegen.inc")], check=True)
    subprocess.run([CXX, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unknown-attributes",
                    "-Wno-gnu-anonymous-struct", "-Wno-nested-anon-types", "-I", str(directory), "-I", str(TOOL),
                    "-o", str(directory / name), str(TOOL / "fgcpu.cpp"), "-lpthread"], check=True)
    return directory / name


@unittest.skipUnless(CXX, "no clang++")
class FrameGenCpuTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = Path(tempfile.mkdtemp(prefix="framegen-"))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir, ignore_errors=True)

    def check(self, light, most):
        # most: the largest error a preset may make on a judged motion. Without the pass the source made 0.07 to 0.26
        # (out of 255); with it, 0.33 to 0.71: the lighting pass costs a little precision on these random high-contrast
        # blocks moved as a whole, and wins it back on real pictures (tools/framegen's scenes).
        fgcpu = build(self.dir, light)
        said = run_fgcpu([str(fgcpu), "--check", "1310x602"])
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
                self.assertLessEqual(float(error), most)
                self.assertLessEqual(float(still), 3.0)
                self.assertNotEqual(how, " (cut)")
        for name, how, edges, _, mixed, still in patch:
            if name == "201":
                continue
            with self.subTest(preset=name, patch=f"{edges} {mixed} {still}"):
                self.assertLess(float(edges), float(mixed))
                self.assertLessEqual(float(edges), 13.0)  # 9.97 to 12.06 either way
                self.assertLessEqual(float(still), 3.0)
                self.assertNotEqual(how, " (cut)")

    def test_the_presets_pass_the_apps_check(self):
        self.check(1, 1.0)

    def test_without_the_lighting_pass_as_before(self):
        self.check(0, 0.4)


BENCH = re.compile(r"bench (\w+) (\w+): (.*?); motion off by ([\d.]+) px")
REGION = re.compile(r"(\w+) ([\d.]+) \(repeat ([\d.]+), blend ([\d.]+), known motion [\d.]+\) ([\d.]+)%")
REFERENCE = HERE / "fixtures/framegen_bench.json"


@unittest.skipUnless(CXX, "no clang++")
class FrameGenBenchTests(unittest.TestCase):
    """The bench (fgcpu --bench, tools/framegen/scenes.h): made-up 3D scenes drawn with their exact depth and motion,
    the generator given frames n-1 and n+1 and its frame measured against the true frame n, in the whole picture and
    where generation goes wrong (edges of what moves, what one frame does not show, foliage, motion past 256 pixels, the
    HUD, a torch's flame, what moves by itself), beside repeating the later frame, blending the two, and the frame made with the true motion.
    Each scene and region must stay within 5% (+0.1) of what tests/fixtures/framegen_bench.json recorded, so a change
    that helps one case cannot quietly hurt another; PINGUIN_FRAMEGEN_BENCH_RECORD=1 writes the file again from this run
    (after a change that improves it). Quality only: with the lighting pass and the depth buffers, with the lighting pass
    alone (the app before a game's depth is found), and without either. 2 to 3 minutes each, on 2 cores: on GitHub
    (.github/workflows/framegen.yml), not on a developer's PC."""

    @classmethod
    def setUpClass(cls):
        cls.dir = Path(tempfile.mkdtemp(prefix="framegen-bench-"))
        cls.found = {}

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir, ignore_errors=True)
        if os.environ.get("PINGUIN_FRAMEGEN_BENCH_RECORD") and cls.found:
            recorded = json.loads(REFERENCE.read_text()) if REFERENCE.exists() else {}
            recorded.update(cls.found)
            REFERENCE.write_text(json.dumps(recorded, indent=1, sort_keys=True) + "\n")

    def bench(self, light, depth=True):
        fgcpu = build(self.dir, light)
        said = run_fgcpu([str(fgcpu), "--bench", "--setting", "quality", *([] if depth else ["--no-depth"])])
        scenes = {}
        for scene, _, regions, _ in BENCH.findall(said):
            if scene != "scenes":
                scenes[scene] = {name: (float(made), float(again), float(mixed), float(share))
                                 for name, made, again, mixed, share in REGION.findall(regions)}
        self.assertEqual(len(scenes), 9, said)
        key = f"light {light}" + ("" if depth or not light else " no depth")
        self.found[key] = {scene: {name: v[0] for name, v in regions.items() if v[3] >= 0.2}
                           for scene, regions in scenes.items()}
        if os.environ.get("PINGUIN_FRAMEGEN_BENCH_RECORD"):
            return
        reference = json.loads(REFERENCE.read_text())[key]
        for scene, regions in scenes.items():
            for name, (made, again, mixed, share) in regions.items():
                if share < 0.2:
                    continue  # too few pixels to compare
                with self.subTest(scene=scene, region=name):
                    self.assertLessEqual(made, reference[scene][name] * 1.05 + 0.1, said)
            # The whole picture better than repeating or blending the frames.
            with self.subTest(scene=scene, region="all"):
                made, again, mixed, _ = regions["all"]
                self.assertLess(made, min(again, mixed))

    def test_the_scenes_with_the_lighting_pass_and_depth(self):
        self.bench(1)

    def test_the_scenes_with_the_lighting_pass_alone(self):
        self.bench(1, depth=False)

    def test_the_scenes_without_it(self):
        self.bench(0)

    def test_a_depth_all_one_value_is_left_out(self):
        # An empty depth copy, or one the game cleared after drawing its scene (Tomb Raider on the iPhone: no outline
        # at all): the camera must not be fitted on it, and the frames made are those made without depth.
        if os.environ.get("PINGUIN_FRAMEGEN_BENCH_RECORD"):
            self.skipTest("recording")
        fgcpu = build(self.dir, 1)
        reference = json.loads(REFERENCE.read_text())["light 1 no depth"]
        for level in ("0", "1", "nan"):
            said = run_fgcpu([str(fgcpu), "--bench", "--setting", "quality", "--scenes", "strafe,walk", "--depth-flat", level])
            with self.subTest(level=level):
                self.assertRegex(said, r"bench scenes \w+: .*camera from depth on 0%", said)
                for scene, _, regions, _ in BENCH.findall(said):
                    if scene == "scenes":
                        continue
                    made = dict((name, float(v)) for name, v, *_ in REGION.findall(regions))["all"]
                    self.assertLessEqual(made, reference[scene]["all"] * 1.05 + 0.1, f"{level} {scene}: {said}")

    def test_the_depth_is_read_the_right_way_up_whatever_the_host_said(self):
        # The host goes by GL's convention: a GL program's own framebuffer is upside down. A D3D game drawn through GL
        # (wined3d, Valve's ToGL) keeps its own the other way, and a depth may come turned over without a word. The
        # vote on the depth's outlines against the picture's edges (depthVote, depthWay) must read it the right way up
        # in every scene here, and the frames made must be those made with the depth flagged right.
        if os.environ.get("PINGUIN_FRAMEGEN_BENCH_RECORD"):
            self.skipTest("recording")
        fgcpu = build(self.dir, 1)
        reference = json.loads(REFERENCE.read_text())["light 1"]
        scenes = ["pan", "strafe", "crossing", "torch"]
        for case, way in (("--flipped-depth-unsaid", "turned over"), ("--depth-said-flipped", "as given")):
            said = run_fgcpu([str(fgcpu), "--bench", "--setting", "quality", "--scenes", ",".join(scenes), case])
            read = re.findall(r"depth read as given in (\d+), turned over in (\d+), as said for want of an answer in (\d+)",
                              said)
            with self.subTest(case=case):
                self.assertTrue(read, said)
                given, turned, unanswered = map(int, read[-1])  # the scenes' line, last
                self.assertEqual((given, turned, unanswered), (0, 4, 0) if way == "turned over" else (4, 0, 0), said)
                for scene, _, regions, _ in BENCH.findall(said):
                    if scene == "scenes":
                        continue
                    made = dict((name, float(v)) for name, v, *_ in REGION.findall(regions))["all"]
                    self.assertLessEqual(made, reference[scene]["all"] * 1.05 + 0.1, f"{case} {scene}: {said}")


if __name__ == "__main__":
    unittest.main()
