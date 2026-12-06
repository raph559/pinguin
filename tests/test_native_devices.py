import tempfile
import time
import unittest
from pathlib import Path

from native_helpers import BUILD, ROOT, build, run_guest


class DeviceTests(unittest.TestCase):
    """The layer's own devices: the virtual controller and the audio device (tests/guest/devices.c)."""

    def test_controller_and_audio(self):
        build()
        target = ROOT / "opt/pinguin/devices"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "guest/devices").read_bytes())
        target.chmod(0o755)
        with tempfile.TemporaryDirectory(prefix="pinguin-devices-") as tmp:
            audio = Path(tmp) / "audio.raw"
            result = run_guest(["/opt/pinguin/devices"], host_env={"PINGUIN_TEST_DEVICES": str(audio)}, timeout=120)
            output = result.stdout.decode() + result.stderr.decode()
            self.assertNotIn("FAIL", result.stdout.decode(), output)
            self.assertEqual(result.returncode, 0, output)
            # The recording thread may finish just after the program.
            for _ in range(50):
                if audio.exists() and audio.stat().st_size >= 65536:
                    break
                time.sleep(0.1)
            data = audio.read_bytes()
        self.assertEqual(data[:4096], bytes(i & 255 for i in range(4096)))
        self.assertGreaterEqual(len(data), 4096 * 8, "most of the audio arrived")


if __name__ == "__main__":
    unittest.main()
