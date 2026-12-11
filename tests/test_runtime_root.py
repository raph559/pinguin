"""The app's assembly of Steam's Linux runtime from its manifest (ios/Engine/RuntimeRoot.c), built for this PC."""

import gzip
import os
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1] / "ios/Engine/RuntimeRoot.c"

MANIFEST = r"""#mtree
. type=dir
./bin type=dir
./etc type=dir
./lib type=dir
./lib64 type=dir
./lib/x86_64-linux-gnu type=dir
./lib/x86_64-linux-gnu/libdemo.so.1.2 type=file mode=644 size=4
./lib/x86_64-linux-gnu/libdemo.so.1 type=link link=libdemo.so.1.2
./lib64/ld-demo.so type=link link=../lib/x86_64-linux-gnu/libdemo.so.1
./bin/\133 type=file mode=755 size=7 contents=./65/abc-1.bin
./bin/empty type=file mode=644 size=0
./share/Default\040name type=file mode=644 size=3 contents=./0b/def-1.bin
./etc/demo.conf type=link link=/usr/share/Default\040name
"""


class RuntimeRootTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory()
        cls.tool = Path(cls.build.name) / "runtime-root"
        subprocess.run(["gcc", "-Wall", "-Wextra", "-Werror", "-DRUNTIME_ROOT_TOOL", "-o", cls.tool, SOURCE, "-lz"],
                       check=True)

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.platform = Path(self.dir.name) / "platform"
        self.root = Path(self.dir.name) / "root"
        files = self.platform / "files"
        for path, text in (("lib/x86_64-linux-gnu/libdemo.so.1.2", "demo"), ("65/abc-1.bin", "bracket"),
                           ("0b/def-1.bin", "abc")):
            (files / path).parent.mkdir(parents=True, exist_ok=True)
            (files / path).write_text(text)

    def tearDown(self):
        self.dir.cleanup()

    def assemble(self, manifest, *extra):
        with gzip.open(self.platform / "usr-mtree.txt.gz", "wt") as out:
            out.write(manifest)
        return subprocess.run([self.tool, self.platform, self.root, *extra], capture_output=True, text=True, timeout=60)

    def test_builds_the_listed_tree(self):
        result = self.assemble(MANIFEST)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "5 directories, 3 links, 4 files, 3 copied\n")
        usr = self.root / "usr"
        # Through the merged-/usr link, the loader's link and the library's own.
        self.assertEqual((self.root / "lib64/ld-demo.so").read_text(), "demo")
        self.assertEqual(os.readlink(self.root / "lib"), "usr/lib")
        self.assertEqual((usr / "bin/[").read_text(), "bracket")
        self.assertEqual(stat.S_IMODE((usr / "bin/[").stat().st_mode), 0o755)
        self.assertEqual((usr / "bin/empty").read_text(), "")
        # A directory the manifest does not list, and a name with a space.
        self.assertEqual((usr / "share/Default name").read_text(), "abc")
        # /etc sits beside /usr; its absolute links are left for the root to resolve.
        self.assertEqual(os.readlink(self.root / "etc/demo.conf"), "/usr/share/Default name")
        self.assertFalse((usr / "etc").exists())

    def test_rejects_paths_that_leave_the_root(self):
        for line in ("./../escape type=dir", "./x type=file size=1 contents=./../../secret", "/etc type=dir"):
            with self.subTest(line=line):
                result = self.assemble("#mtree\n" + line + "\n")
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("unexpected manifest entry", result.stderr)
                self.assertFalse((Path(self.dir.name) / "escape").exists())
                subprocess.run(["rm", "-rf", self.root], check=True)

    def test_adds_the_libraries_the_runtime_lacks(self):
        libs = Path(self.dir.name) / "extra/usr/lib/x86_64-linux-gnu"
        libs.mkdir(parents=True)
        (libs / "libdemo.so.1.2").write_text("other")  # the runtime has this name: kept as it is
        (libs / "libdemo.so.1.5").write_text("newer")  # another version of a library the runtime has (libdemo.so.1)
        (libs / "libGLU.so.1.3.1").write_text("glu")
        os.symlink("libGLU.so.1.3.1", libs / "libGLU.so.1")
        (libs / "notes.txt").write_text("not a library")
        (libs / "pulseaudio").mkdir()
        result = self.assemble(MANIFEST, libs.parents[2])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r"added 2: (libGLU.so.1, libGLU.so.1.3.1|libGLU.so.1.3.1, libGLU.so.1)\n")
        usr = self.root / "usr/lib/x86_64-linux-gnu"
        self.assertEqual((usr / "libdemo.so.1.2").read_text(), "demo")
        self.assertEqual(os.readlink(usr / "libGLU.so.1"), "libGLU.so.1.3.1")
        self.assertEqual((usr / "libGLU.so.1").read_text(), "glu")
        self.assertFalse((usr / "notes.txt").exists())
        self.assertFalse((usr / "libdemo.so.1.5").exists())

    def test_reports_a_missing_file(self):
        result = self.assemble("#mtree\n./bin type=dir\n./bin/gone type=file mode=755 size=9\n")
        self.assertEqual(result.returncode, 1)
        self.assertIn("bin/gone", result.stderr)

    def test_adds_missing_i386_and_x86_64_libraries(self):
        manifest = MANIFEST + "./lib/i386-linux-gnu type=dir\n"
        extra = Path(self.dir.name) / "extra"
        for arch, lib, body in (("x86_64-linux-gnu", "libGLU.so.1.3.1", "glu64"),
                                ("i386-linux-gnu", "libopenal.so.1.24.0", "al32")):
            d = extra / "usr/lib" / arch
            d.mkdir(parents=True)
            (d / lib).write_text(body)
            os.symlink(lib, d / lib.rsplit(".", 2)[0])
            # Core runtime and thunked graphics libraries are never overlaid.
            (d / "libGL.so.1").write_text("badgl")
            (d / "libvulkan.so.1").write_text("badvk")
            (d / "libc.so.6").write_text("badc")
        result = self.assemble(manifest, extra)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("added 4:", result.stdout)
        self.assertEqual((self.root / "usr/lib/x86_64-linux-gnu/libGLU.so.1").read_text(), "glu64")
        self.assertEqual((self.root / "usr/lib/i386-linux-gnu/libopenal.so.1").read_text(), "al32")
        for bad in ("libGL.so.1", "libvulkan.so.1", "libc.so.6"):
            self.assertFalse((self.root / "usr/lib/i386-linux-gnu" / bad).exists())

    def test_scout_nss_modules_follow_the_library_that_loads_them(self):
        manifest = (MANIFEST + "./lib/i386-linux-gnu type=dir\n"
                    "./lib/x86_64-linux-gnu/libnss3.so type=file contents=./0b/def-1.bin\n"
                    "./lib/x86_64-linux-gnu/libsoftokn3.so type=file contents=./0b/def-1.bin\n")
        scout = Path(self.dir.name) / "scout"
        scout.mkdir()
        modules = ["libsoftokn3.so", "libfreebl3.so", "libfreeblpriv3.so", "libnssdbm3.so", "libnssckbi.so",
                   "libsoftokn3.chk", "libfreebl3.chk", "libfreeblpriv3.chk", "libnssdbm3.chk"]
        with gzip.open(scout / "mtree.txt.gz", "wt") as out:
            for arch in ("i386", "x86_64"):
                base = f"steam-runtime/usr/lib/{arch}-linux-gnu"
                for name in (["libnss3.so"] + ["nss/" + lib for lib in modules] +
                             ["nss/libc.so.6", "nss/libnss_files.so.2", "nss/extra/libbad.so", "dri/libdriver.so"]):
                    source = scout / base / name
                    source.parent.mkdir(parents=True, exist_ok=True)
                    source.write_text(arch + name)
                    print(f"./{base}/{name} type=file", file=out)

        result = self.assemble(manifest, "-", scout)
        self.assertEqual(result.returncode, 0, result.stderr)
        i386 = self.root / "usr/lib/i386-linux-gnu"
        self.assertEqual((i386 / "libnss3.so").read_text(), "i386libnss3.so")
        for name in modules:
            self.assertEqual((i386 / "nss" / name).read_text(), "i386nss/" + name)
            self.assertTrue((i386 / name).samefile(i386 / "nss" / name))
        self.assertEqual(sorted(p.name for p in (i386 / "nss").iterdir()), sorted(modules))
        self.assertFalse((i386 / "dri").exists())
        x64 = self.root / "usr/lib/x86_64-linux-gnu"
        self.assertEqual((x64 / "libsoftokn3.so").read_text(), "abc")
        self.assertFalse((x64 / "libsoftokn3.chk").exists())
        self.assertFalse((x64 / "nss").exists())

    def test_scout_never_writes_through_an_nss_directory_link(self):
        elsewhere = Path(self.dir.name) / "elsewhere"
        elsewhere.mkdir()
        manifest = MANIFEST + f"./lib/x86_64-linux-gnu/nss type=link link={elsewhere}\n"
        scout = Path(self.dir.name) / "scout"
        base = "steam-runtime/usr/lib/x86_64-linux-gnu"
        (scout / base / "nss").mkdir(parents=True)
        with gzip.open(scout / "mtree.txt.gz", "wt") as out:
            for name in ("libnss3.so", "nss/libsoftokn3.so"):
                (scout / base / name).write_text("module")
                print(f"./{base}/{name} type=file", file=out)
        result = self.assemble(manifest, "-", scout)
        self.assertEqual(result.returncode, 1)
        self.assertIn("cannot create NSS directory", result.stderr)
        self.assertEqual(list(elsewhere.iterdir()), [])

    def test_adds_scout_legacy_libraries_without_overwriting_runtime(self):
        manifest = (MANIFEST +
                    "./lib/i386-linux-gnu type=dir\n"
                    "./lib/i386-linux-gnu/libdemo.so.1.9 type=file mode=644 size=4\n"
                    "./lib/i386-linux-gnu/libdemo.so.1 type=link link=libdemo.so.1.9\n")
        (self.platform / "files/lib/i386-linux-gnu").mkdir(parents=True, exist_ok=True)
        (self.platform / "files/lib/i386-linux-gnu/libdemo.so.1.9").write_text("rt4!")

        extra = Path(self.dir.name) / "extra"
        (extra / "usr/lib/x86_64-linux-gnu").mkdir(parents=True)
        (extra / "usr/lib/x86_64-linux-gnu/libGLU.so.1.3.1").write_text("glu-extra64")
        os.symlink("libGLU.so.1.3.1", extra / "usr/lib/x86_64-linux-gnu/libGLU.so.1")

        scout = Path(self.dir.name) / "SteamLinuxRuntime"
        scout_files = {
            "steam-runtime/lib/i386-linux-gnu/libssl.so.1.0.0": "ssl32",
            "steam-runtime/usr/lib/i386-linux-gnu/libSDL2_image-2.0.so.0.800.12": "sdlimg32",
            "steam-runtime/usr/lib/i386-linux-gnu/libGLU.so.1.3.08004": "glu-scout32",
            "steam-runtime/usr/lib/i386-linux-gnu/libdemo.so.1.0": "old-demo32",
            "steam-runtime/usr/lib/i386-linux-gnu/libstdc++.so.6.0.21": "old-cpp32",
            "steam-runtime/usr/lib/i386-linux-gnu/libvulkan.so.1.3.239": "old-vk32",
            "steam-runtime/usr/lib/i386-linux-gnu/libnss_files.so.2": "old-nss32",
            "steam-runtime/usr/lib/x86_64-linux-gnu/libGLU.so.1.3.08004": "glu-scout64",
            "steam-runtime/usr/lib/x86_64-linux-gnu/libSDL2_image-2.0.so.0.800.12": "sdlimg64",
        }
        for rel, body in scout_files.items():
            p = scout / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(body)
        scout_mtree = """#mtree
. type=dir
./steam-runtime/lib/i386-linux-gnu/libssl.so.1.0.0 type=file mode=644 size=5
./steam-runtime/usr/lib/i386-linux-gnu/libSDL2_image-2.0.so.0 type=link link=libSDL2_image-2.0.so.0.800.12
./steam-runtime/usr/lib/i386-linux-gnu/libSDL2_image-2.0.so.0.800.12 type=file mode=644 size=8
./steam-runtime/usr/lib/i386-linux-gnu/libGLU.so.1 type=link link=libGLU.so.1.3.08004
./steam-runtime/usr/lib/i386-linux-gnu/libGLU.so.1.3.08004 type=file mode=644 size=11
./steam-runtime/usr/lib/i386-linux-gnu/libdemo.so.1 type=link link=libdemo.so.1.0
./steam-runtime/usr/lib/i386-linux-gnu/libdemo.so.1.0 type=file mode=644 size=10
./steam-runtime/usr/lib/i386-linux-gnu/libstdc++.so.6 type=link link=libstdc++.so.6.0.21
./steam-runtime/usr/lib/i386-linux-gnu/libstdc++.so.6.0.21 type=file mode=644 size=9
./steam-runtime/usr/lib/i386-linux-gnu/libvulkan.so.1 type=link link=libvulkan.so.1.3.239
./steam-runtime/usr/lib/i386-linux-gnu/libvulkan.so.1.3.239 type=file mode=644 size=8
./steam-runtime/usr/lib/i386-linux-gnu/libnss_files.so.2 type=file mode=644 size=9
./steam-runtime/usr/lib/x86_64-linux-gnu/libGLU.so.1 type=link link=libGLU.so.1.3.08004
./steam-runtime/usr/lib/x86_64-linux-gnu/libGLU.so.1.3.08004 type=file mode=644 size=11
./steam-runtime/usr/lib/x86_64-linux-gnu/libSDL2_image-2.0.so.0 type=link link=libSDL2_image-2.0.so.0.800.12
./steam-runtime/usr/lib/x86_64-linux-gnu/libSDL2_image-2.0.so.0.800.12 type=file mode=644 size=8
"""
        with gzip.open(scout / "mtree.txt.gz", "wt") as out:
            out.write(scout_mtree)

        result = self.assemble(manifest, extra, scout)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("added 2:", result.stdout)
        # Scout adds: i386 libssl + libSDL2_image (2) + libGLU (2), x86_64 libSDL2_image (2) = 7 entries.
        self.assertIn("scout 7:", result.stdout)
        i386 = self.root / "usr/lib/i386-linux-gnu"
        x64 = self.root / "usr/lib/x86_64-linux-gnu"
        self.assertEqual((i386 / "libssl.so.1.0.0").read_text(), "ssl32")
        self.assertEqual((i386 / "libSDL2_image-2.0.so.0").read_text(), "sdlimg32")
        self.assertEqual((i386 / "libGLU.so.1").read_text(), "glu-scout32")
        self.assertEqual((i386 / "libdemo.so.1").read_text(), "rt4!")
        self.assertFalse((i386 / "libdemo.so.1.0").exists())
        for blocked in ("libstdc++.so.6", "libvulkan.so.1", "libnss_files.so.2"):
            self.assertFalse((i386 / blocked).exists())
        # x86_64 libGLU came from extra (Debian trixie) and was not overwritten by scout.
        self.assertEqual((x64 / "libGLU.so.1").read_text(), "glu-extra64")
        self.assertFalse((x64 / "libGLU.so.1.3.08004").exists())
        self.assertEqual((x64 / "libSDL2_image-2.0.so.0").read_text(), "sdlimg64")


if __name__ == "__main__":
    unittest.main()
