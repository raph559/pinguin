import math
import re
import tempfile
from array import array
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

    def test_two_streams_mix_without_clicks(self):
        # Tomb Raider plays FMOD's stream (S16 in periods of 1024 frames) and SDL's (float in periods of 512) at once.
        # The host's mixer (core/sound.c) took each stream's due frames into a 5 ms tick from its start, and made the
        # tick as long as the longest: the shorter stream left a frame of silence at its end, a click, and more was
        # handed out than played (build 332: 480,260 frames in 10 s, the app's ring filling until it dropped some).
        # tests/guest/alsamix plays a 480 Hz sine as S16 and a 750 Hz one as float for 3 s; the host's copy of what it
        # hands out (PINGUIN_TEST_SOUND_CAPTURE) must change from frame to frame no more than such a sum does.
        # "alsamix loud" plays each at 0.8 of full scale: the sum goes past it, and the limiter turns it down instead of
        # cutting it. "alsamix resampled" plays the float stream at 44.1 kHz (a 735 Hz sine), converted by the host.
        build()
        target = ROOT / "opt/pinguin/alsamix"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "guest/alsamix").read_bytes())
        target.chmod(0o755)
        for mode, level, rate, tone in (("quiet", 0.45, 48000, 750), ("loud", 0.8, 48000, 750),
                                        ("resampled", 0.45, 44100, 735)):
            with tempfile.TemporaryDirectory(prefix="pinguin-mix-") as tmp:
                capture = Path(tmp) / "mix.raw"
                result = run_guest(["/opt/pinguin/alsamix", mode], timeout=60,
                                   host_env={"PINGUIN_TEST_SOUND_CAPTURE": str(capture)})
                output = result.stdout.decode() + result.stderr.decode()
                self.assertEqual(result.returncode, 0, output)
                self.assertRegex(output, r"alsamix: \d+ writes of S16 and \d+ of float", output)
                # Both played without running dry: a gap the program left is no fault of the mixer's.
                for stream_rate, period in ((48000, 1024), (rate, 512)):
                    self.assertRegex(output, rf"closed a {stream_rate} Hz stream \(period {period}, .* 0 times dry",
                                     output)
                left = array("h", capture.read_bytes())[0::2]
            # Both play from 7 ms in to 3 s; look between 0.1 s and 2.9 s.
            self.assertGreater(len(left), 48000 * 295 // 100, output[-2000:])
            part = left[4800:48000 * 29 // 10]
            # The sum's own largest second difference (A (2 pi f / fs)^2 for each sine), with room for rounding.
            own = level * 32767 * sum((2 * math.pi * f / 48000) ** 2 for f in (480, tone))
            jumps = [i for i in range(1, len(part) - 1) if abs(part[i + 1] - 2 * part[i] + part[i - 1]) > own * 2 + 8]
            print(f"\n{mode}: {len(left)} frames, {len(jumps)} jumps over {own * 2 + 8:.0f}, first at {jumps[:5]}, "
                  f"peak {max(abs(v) for v in left)}")
            self.assertEqual(jumps, [], output[-2000:])
            said = re.findall(r"sound mix, until it went quiet: ([\d.]+) s handed out, peak of the sum ([\d.]+) of full "
                              r"scale, (\d+) samples past it, ([\d.]+) s turned down by the limiter", output)
            self.assertTrue(said, output[-2000:])
            peak, past = float(said[-1][1]), int(said[-1][2])
            if level > 0.5:
                self.assertGreater(peak, 1.2)
                self.assertGreater(past, 0)
                self.assertLessEqual(max(abs(v) for v in left), 32767 * 0.98 + 2)
            else:
                self.assertLess(peak, 0.95)
                self.assertEqual(past, 0)


if __name__ == "__main__":
    unittest.main()
