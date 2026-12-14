import re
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
        # The rumble played at its levels and stopped by itself after its length.
        err = result.stderr.decode(errors="replace")
        self.assertIn("rumble strong 40000 weak 20000", err)
        self.assertGreater(err.find("rumble strong 0 weak 0"), err.find("rumble strong 40000 weak 20000"), err)
        self.assertRegex(err, r"gamepad: pid \d+ \(devices\) uploads force feedback: type 0x50, strong 40000 weak 20000, 200 ms")
        self.assertEqual(data[:4096], bytes(i & 255 for i in range(4096)))
        self.assertGreaterEqual(len(data), 4096 * 8, "most of the audio arrived")

    def test_a_writer_late_by_more_than_its_buffer_does_not_run_dry(self):
        # Tomb Raider's SDL audio thread asks for a buffer of 21.3 ms (1024 frames at 48 kHz); translated, its wakeups
        # came late by more than that, and its stream ran dry 1 to 6 times every 10 s: a click each time. The host
        # holds a cushion past the program's buffer (core/sound.c): tests/guest/alsajitter sleeps 30 ms before one
        # write in 8, for 3 s, and must never run dry.
        build()
        target = ROOT / "opt/pinguin/alsajitter"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "guest/alsajitter").read_bytes())
        target.chmod(0o755)
        result = run_guest(["/opt/pinguin/alsajitter"], timeout=60)
        output = result.stdout.decode() + result.stderr.decode()
        self.assertEqual(result.returncode, 0, output)
        said = re.search(r"alsajitter: (\d+) times dry in (\d+) writes", output)
        self.assertTrue(said, output)
        self.assertGreater(int(said[2]), 100, output)
        self.assertEqual(int(said[1]), 0, output)
        # Its close line says what the cushion was.
        self.assertRegex(output, r"sound: pid \d+ closed a 48000 Hz stream \(period 512, buffer 1024 frames\).* 0 times "
                                 r"dry.*cushion 20 ms", output)


if __name__ == "__main__":
    unittest.main()
