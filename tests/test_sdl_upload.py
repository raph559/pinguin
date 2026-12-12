"""x86-64 FNA3D selection and SDL dynamic API dispatch, without a game install."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]


class UploadTests(unittest.TestCase):
    def test_dispatch(self):
        with tempfile.TemporaryDirectory() as tmp:
            for name, src in (("adapter", "steam/sdl_upload.c"), ("mock", "tests/sdl_upload_mock.c")):
                subprocess.run(["gcc", "-Wall", "-Wextra", "-Werror", "-fPIC", "-shared", "-O2",
                                REPO / src, "-o", name + ".so", "-ldl", "-pthread"], cwd=tmp, check=True)
            subprocess.run([sys.executable, "-c", """
from ctypes import CDLL
adapter = CDLL("./adapter.so")
mock = CDLL("./mock.so")
mock.exercise(adapter.SDL_DYNAPI_entry)
"""], cwd=tmp, check=True)

    def test_launcher(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            game = root / "example game"
            libs = game / "lib64"
            libs.mkdir(parents=True)
            fex = root / "usr/bin/FEX"
            fex.parent.mkdir(parents=True)
            fex.write_text('#!/bin/bash\necho "${SDL3_DYNAMIC_API-unset}"\n')
            fex.chmod(0o755)
            adapter = root / "sdl-upload.so"
            adapter.touch()
            launcher = (REPO / "steam/x86-exec").read_text().replace("/opt/pinguin/x86/sdl-upload.so", str(adapter))

            def run(target="demo.x86_64", **env):
                return subprocess.check_output(["bash", "-c", launcher, "x86-exec", str(game / target)],
                                               env={"PATH": os.defpath, "PINGUIN_FEX_DIR": tmp, **env},
                                               stderr=subprocess.PIPE, text=True).rstrip()

            (libs / "libSDL3.so.0").touch()
            self.assertEqual(run(), "unset")
            (libs / "libFNA3D.so.0").touch()
            self.assertEqual(run(), str(adapter))
            self.assertEqual(run("demo.x86"), "unset")
            self.assertEqual(run(SDL3_DYNAMIC_API="alternative"), "alternative")
            self.assertEqual(run(SDL3_DYNAMIC_API=""), "")
            (libs / "libSDL3.so.0").unlink()
            self.assertEqual(run(SDL3_DYNAMIC_API=str(adapter)), "unset")
