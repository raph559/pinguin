"""MoltenVK names two fragment inputs that share a location alike, and Metal then refuses the shader. zink splits a
texture coordinate that way when a fragment shader reads only some of it (Minecraft's fixed-function drawing).
vk/merge_inputs.c puts them back together. Runs natively on the PC, with glslang and spirv-tools."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
TOOLS = ("cc", "glslangValidator", "spirv-val", "spirv-dis")

SPLIT = """#version 450
layout(location = 0) in vec4 colour;
layout(location = 1, component = 0) in vec2 at;
layout(location = 1, component = 3) in float q;
layout(location = 2, component = 0) in float first;
layout(location = 2, component = 2) in vec2 last;
layout(location = 0) out vec4 result;
void main() {
    vec2 divided = at / q;
    float x = at.x;
    result = colour + vec4(divided, x, q) + vec4(first, last, 1.0);
}
"""

WHOLE = """#version 450
layout(location = 0) in vec4 colour;
layout(location = 1) in vec2 at;
layout(location = 0) out vec4 result;
void main() { result = colour + vec4(at, 0, 1); }
"""


@unittest.skipUnless(all(shutil.which(tool) for tool in TOOLS), "needs a C compiler, glslang and spirv-tools")
class MergeInputsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = Path(tempfile.mkdtemp())
        cls.tool = cls.dir / "merge"
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I", REPO / "vk", "-o", cls.tool,
                        REPO / "selftest/merge_inputs_main.c", REPO / "vk/merge_inputs.c"], check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir)

    def merged(self, source):
        """The tool's exit code and, when it changed the shader, the result's disassembly (validated)."""
        shader, module, out = self.dir / "s.frag", self.dir / "s.spv", self.dir / "out.spv"
        shader.write_text(source)
        subprocess.run(["glslangValidator", "-V", "-o", module, shader], check=True, capture_output=True)
        code = subprocess.run([self.tool, module, out]).returncode
        if code:
            return code, ""
        subprocess.run(["spirv-val", out], check=True)
        return 0, subprocess.run(["spirv-dis", "--raw-id", out], check=True, capture_output=True, text=True).stdout

    def test_split_inputs_become_one(self):
        code, text = self.merged(SPLIT)
        self.assertEqual(code, 0)
        self.assertNotIn(" Component ", text)
        for location in (0, 1, 2):
            self.assertEqual(text.count(f" Location {location}\n"), 2 if location == 0 else 1, text)
        # q is component 3, `at` components 0 and 1, `last` components 2 and 3 of their merged inputs.
        self.assertRegex(text, r"OpCompositeExtract %\d+ %\d+ 3\n")
        self.assertRegex(text, r"OpVectorShuffle %\d+ %\d+ %\d+ 0 1\n")
        self.assertRegex(text, r"OpVectorShuffle %\d+ %\d+ %\d+ 2 3\n")

    def test_a_shader_without_split_inputs_is_left_alone(self):
        self.assertEqual(self.merged(WHOLE)[0], 2)


if __name__ == "__main__":
    unittest.main()
