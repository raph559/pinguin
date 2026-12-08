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


if __name__ == "__main__":
    unittest.main()
