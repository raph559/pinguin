import ctypes as C
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest
import zlib
from pathlib import Path

from native_helpers import BUILD, NATIVE, ROOT, build, rfb_library
from test_native_x11 import CALLBACK, HEIGHT, WIDTH, pinguin_linux

LIBS = ROOT / "usr/lib/aarch64-linux-gnu"
VKCUBE = Path.home() / ".cache/pinguin/vulkan-tools/usr/bin/vkcube"


def install():
    build()
    (ROOT / "opt/pinguin/vk").mkdir(parents=True, exist_ok=True)
    for source in (BUILD / "vk/libvulkan.so.1", BUILD / "vk/vkprobe", BUILD / "vk/gldepth", BUILD / "vk/sdlgpu", VKCUBE):
        shutil.copy2(source, ROOT / "opt/pinguin/vk" / source.name)


def host_vulkan(tmp):
    """The host environment that serves the guest libvulkan from Mesa's lavapipe."""
    driver = Path(tmp) / "lvp.json"
    driver.write_text(json.dumps({"file_format_version": "1.0.0",
                                  "ICD": {"library_path": str(LIBS / "libvulkan_lvp.so"), "api_version": "1.3.0"}}))
    return {"PINGUIN_TEST_VK": str(LIBS / "libvulkan.so.1"), "VK_DRIVER_FILES": str(driver)}


def colourful_pixels(data):
    """Pixels of strong colour, as the cube's texture has and the X screen and vkcube's background do not."""
    count = 0
    for i in range(0, len(data), 4 * 7):
        b, g, r = data[i], data[i + 1], data[i + 2]
        count += max(b, g, r) - min(b, g, r) > 60
    return count


class VulkanTests(unittest.TestCase):
    """The guest libvulkan served by the host's Vulkan (Mesa's lavapipe here, MoltenVK on iOS). This covers the
    generated stubs, signatures and window system, not MoltenVK or Darwin's calling convention."""

    @classmethod
    def setUpClass(cls):
        install()

    def run_lifetime_probe(self, script, *arguments, limit_memory=False):
        fixture = BUILD / "vk/vk-orphan"
        subprocess.run(["make", "-s", "-C", str(NATIVE), str(fixture.relative_to(NATIVE))], check=True)
        shutil.copy2(fixture, ROOT / "opt/pinguin/vk/vk-orphan")
        with tempfile.TemporaryDirectory(prefix="pinguin-vk-") as tmp:
            host = host_vulkan(tmp)
            if limit_memory:
                subprocess.run(["make", "-s", "-C", str(NATIVE), "build/linux/vk/vk-limit.so"], check=True)
                host["PINGUIN_TEST_VK"] = str(BUILD / "vk/vk-limit.so")
            session = pinguin_linux(
                [["/usr/bin/bash", "-c", script, "vk-orphan-test", *arguments]], env=["LD_LIBRARY_PATH=/opt/pinguin/vk"],
                host_libs=ROOT, host_env={**host, "LP_NUM_THREADS": "2"})
            try:
                output = session.communicate(timeout=180)[0].decode(errors="replace")
            finally:
                session.kill()
        self.assertEqual(session.returncode, 0, output[-5000:])
        return output

    def test_repeated_texture_cleanup_after_device_oom(self):
        output = self.run_lifetime_probe("set -e; /opt/pinguin/vk/vk-orphan oom; /opt/pinguin/vk/vk-orphan clean",
                                         limit_memory=True)
        self.assertEqual(output.count("vk-orphan: VK_ERROR_OUT_OF_DEVICE_MEMORY"), 3, output)
        self.assertEqual(output.count("ignored stale vkDestroyImage"), 3, output)
        self.assertIn("device OOM requesting 16384 KiB, tracked 1024 KiB across 1 ", output)
        self.assertIn("device OOM requesting 65536 KiB, tracked 0 KiB across 0 ", output)
        self.assertEqual(output.count("image requirements 16 KiB (1 total, RGBA/BGRA8 16, BC 0, ASTC 0)"), 3, output)
        self.assertIn("buffers 4 KiB (1 total), 0 unknown", output)
        self.assertEqual(output.count("buffers 0 KiB (0 total), 0 unknown"), 2, output)
        self.assertIn("oom finished", output)
        self.assertIn("reclaimed 7/7 objects, 1/1 devices, 1/1 instances", output)
        self.assertIn("clean finished", output)

    def test_guest_exit_reclaims_only_its_own_vulkan_objects(self):
        (ROOT / "tmp").mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="pinguin-vk-lifetime-", dir=ROOT / "tmp") as coordination:
            path = "/tmp/" + Path(coordination).name
            output = self.run_lifetime_probe("""
                set -e
                probe=/opt/pinguin/vk/vk-orphan
                "$probe" active "$1" "$2" &
                active=$!
                for ((i=0; i<200 && !ready; i++)); do
                    if test -f "$1"; then ready=1; else sleep .05; fi
                done
                test -f "$1"
                "$probe" orphan
                "$probe" orphan
                "$probe" pending
                "$probe" clean
                touch "$2"
                wait "$active"
                sleep 1
            """, path + "/ready", path + "/release")
        reclaimed = "reclaimed 7/7 objects, 1/1 devices, 1/1 instances"
        self.assertEqual(output.count(reclaimed), 3, output)
        self.assertIn("defers 7 objects, 1 devices, 1 instances", output)
        self.assertLess(output.index("active before peer exit"), output.index(reclaimed))
        self.assertLess(output.index(reclaimed), output.index("active finished"))

    def test_an_unsignalled_guest_queue_does_not_block_another_guest(self):
        output = self.run_lifetime_probe("""
            set -e
            probe=/opt/pinguin/vk/vk-orphan
            "$probe" waiting
            "$probe" orphan
            "$probe" clean
        """)
        self.assertIn("queued work with an unsignalled timeline semaphore", output)
        self.assertIn("defers 8 objects, 1 devices, 1 instances", output)
        self.assertIn("reclaimed 7/7 objects, 1/1 devices, 1/1 instances", output)
        self.assertIn("clean finished", output)

    def test_lists_and_uses_a_gpu(self):
        with tempfile.TemporaryDirectory(prefix="pinguin-vk-") as tmp:
            session = pinguin_linux(
                [["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "/opt/pinguin/vk/vkprobe"]],
                env=[], options=[], host_libs=ROOT, host_env=host_vulkan(tmp))
            try:
                output = session.communicate(timeout=300)[0].decode(errors="replace")
            finally:
                session.kill()
        self.assertIn("vkprobe: passed", output, output[-3000:])
        self.assertIn("filled 16384 of 16384 words", output)
        self.assertEqual(session.returncode, 0, output[-3000:])

    def test_a_fork_parent_draws_before_it_answers(self):
        # A launcher renders before it answers its child (Garry's Mod, build 305): from the forking thread, from a
        # thread started in the reply turn, and through a submit thread from before the fork, as a GL driver's are.
        fixture = BUILD / "vk/vk-turn"
        subprocess.run(["make", "-s", "-C", str(NATIVE), str(fixture.relative_to(NATIVE))], check=True)
        shutil.copy2(fixture, ROOT / "opt/pinguin/vk/vk-turn")
        for mode in ("main", "thread", "worker"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory(prefix="pinguin-vk-") as tmp:
                session = pinguin_linux(
                    [["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "/opt/pinguin/vk/vk-turn", mode]],
                    env=[], options=[], host_libs=ROOT, host_env={**host_vulkan(tmp), "LP_NUM_THREADS": "2"})
                try:
                    output = session.communicate(timeout=120)[0].decode(errors="replace")
                finally:
                    session.kill()
                self.assertIn(f"vk-turn {mode}: ok", output, output[-3000:])
                self.assertNotIn("waits for child before", output)
                self.assertNotIn("fork deadlock", output)

    def test_names_the_gpu_and_its_driver_on_one_line(self):
        # vkprobe --device: what an app's diagnostics show (PinguinEngine vulkanDeviceWithDone:).
        with tempfile.TemporaryDirectory(prefix="pinguin-vk-") as tmp:
            session = pinguin_linux(
                [["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "/opt/pinguin/vk/vkprobe", "--device"]],
                env=[], options=[], host_libs=ROOT, host_env=host_vulkan(tmp))
            try:
                output = session.communicate(timeout=300)[0].decode(errors="replace")
            finally:
                session.kill()
        line = next((l for l in output.splitlines() if l.startswith("vkprobe device\t")), None)
        self.assertIsNotNone(line, output[-3000:])
        fields = dict(f.split("=", 1) for f in line.split("\t")[1:])
        self.assertTrue(fields.get("deviceName"), line)
        self.assertRegex(fields.get("apiVersion", ""), r"^1\.\d+\.\d+$", line)
        self.assertRegex(fields.get("driverVersion", ""), r"^\d+\.\d+\.\d+$", line)
        self.assertNotIn("vkprobe: passed", output)  # the GPU work is left out
        self.assertEqual(session.returncode, 0, output[-3000:])

    def test_graphics_work_waits_while_paused(self):
        with tempfile.TemporaryDirectory(prefix="pinguin-vk-") as tmp:
            session = pinguin_linux(
                [["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "/opt/pinguin/vk/vkprobe"]],
                env=[], options=[], host_libs=ROOT, host_env={**host_vulkan(tmp), "PINGUIN_TEST_GPU_PAUSE": "8"})
            try:
                output = session.communicate(timeout=300)[0].decode(errors="replace")
            finally:
                session.kill()
        self.assertIn("vkprobe: passed", output, output[-3000:])
        # The submission that fills the buffer only went through once the pause ended.
        self.assertLess(output.index("graphics work resumes"), output.index("filled 16384"), output[-3000:])

    def test_global_pause_during_submission(self):
        for stop in (False, True):
            with self.subTest(stop=stop), tempfile.TemporaryDirectory(prefix="pinguin-vk-") as tmp:
                env = {**host_vulkan(tmp), "PINGUIN_TEST_GPU_PAUSE": "0", "PINGUIN_TEST_GLOBAL_GATE": "1"}
                if stop:
                    env["PINGUIN_TEST_PAUSE_KILL"] = "1"
                session = pinguin_linux(
                    [["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "/opt/pinguin/vk/vkprobe"]],
                    env=[], options=[], host_libs=ROOT, host_env=env)
                try:
                    output = session.communicate(timeout=90)[0].decode(errors="replace")
                finally:
                    session.kill()
                self.assertIn("global pause, 1 waiting submissions", output, output[-3000:])
                if stop:
                    self.assertNotIn("filled 16384", output)
                    self.assertNotEqual(session.returncode, 0)
                else:
                    self.assertIn("vkprobe: passed", output, output[-3000:])
                    self.assertLess(output.index("graphics work resumes"), output.index("filled 16384"))

    def test_a_pause_of_the_app_is_no_frozen_frame(self):
        # The app pauses the game while its menu is open: the frame waited for meanwhile was reported as a freeze of the
        # game's (Tomb Raider, 3.5 s). The stall line now says the app paused it, and lists no threads.
        with tempfile.TemporaryDirectory(prefix="pinguin-pause-") as tmp:
            go = Path(tmp) / "pause"
            said = self.draw(["/opt/pinguin/vk/vkcube", "--wsi", os.environ.get("PINGUIN_VK_WSI", "xcb"), "--width",
                              "300", "--height", "300"],
                             host_env={"PINGUIN_TEST_PAUSE": "1500", "PINGUIN_TEST_PAUSE_WHEN": str(go)},
                             drawn=go.touch, until="while the app paused the game")
        match = re.search(r"stall: tid \d+ waited (\d+) ms for a frame, (\d+) ms of it while the app paused the game", said)
        self.assertTrue(match, said[-3000:])
        self.assertGreaterEqual(int(match[2]), 1200, match[0])
        self.assertGreaterEqual(int(match[1]), int(match[2]), match[0])

    def test_vkcube_draws_in_a_window(self):
        said = self.draw(["/opt/pinguin/vk/vkcube", "--wsi", os.environ.get("PINGUIN_VK_WSI", "xcb"), "--width", "300",
                          "--height", "300"])
        self.assertIn("X11 readback ready for 300x300 swapchain image", said)

    def test_a_window_filling_the_screen_draws_without_an_app_to_show_it(self):
        # Its frames would go to the app straight from the GPU; with no app (pinguin-linux) the first one has already
        # waited for its semaphores when it falls back to the X server.
        said = self.draw(["/opt/pinguin/vk/vkcube", "--wsi", os.environ.get("PINGUIN_VK_WSI", "xcb"), "--width", str(WIDTH),
                          "--height", str(HEIGHT)])
        self.assertIn("shown by the app from the GPU", said)
        self.assertIn(f"X11 readback ready for {WIDTH}x{HEIGHT} swapchain image", said)

    def test_opengl_gears_draw_in_a_window(self):
        # OpenGL through Mesa's zink, which draws with the guest libvulkan. LIBGL_ALWAYS_SOFTWARE is only for the PC:
        # zink otherwise refuses a GPU that is a CPU, as lavapipe is.
        self.draw(["MESA_LOADER_DRIVER_OVERRIDE=zink", "GALLIUM_DRIVER=zink", "LIBGL_ALWAYS_SOFTWARE=1",
                   "/opt/pinguin/glxgears", "-geometry", "300x300"])

    def test_opengl_depth_test_works(self):
        said = self.gldepth([], [], b"gldepth: offscreen")
        self.assertEqual(said.count("depth test works"), 2, said)

    def test_opengl_draws_in_a_fork_reply_turn(self):
        # zink's threads come with the context, before the fork: the frames drawn before the answer need them.
        for arguments in (["turn"], ["turn", "thread"]):
            with self.subTest(arguments=arguments):
                said = self.gldepth([], arguments, b"gldepth: after the child")
                frames = [line for line in said.splitlines() if "in a reply turn" in line]
                self.assertEqual(len(frames), 3, said)
                self.assertTrue(all("depth test works" in line for line in frames), said)
                self.assertRegex(said, r"after the child: \d+ depth bits, depth test works")

    def test_a_refused_opengl_version_does_not_end_the_program(self):
        # As behind FEX's OpenGL bridge, where no handler of the program's hears the refusal (vk/guest_vulkan.c).
        said = self.gldepth(["PINGUIN_VK_CARRY_ON=1"], ["ask-too-much"], b"gldepth: OpenGL 9.9")
        self.assertIn("was refused, still running", said)

    def test_frames_of_a_window_filling_the_screen_go_to_the_app(self):
        # pinguin-linux's presenter (PINGUIN_TEST_PRESENTER) stands for the app's: the first frame is shown on vkcube's thread,
        # the others by the swapchain's shower while vkcube draws the next; then the swapchain goes away cleanly.
        for eager in (False, True):
            with self.subTest(eager_readback=eager):
                said = self.direct_presentation(eager)
                self.assertIn("shown by the app from the GPU", said)
                self.assertIn("the presenter got 150 frames", said)
                self.assertIn("vkcube) exits with status 0x0", said)
                if eager:
                    self.assertRegex(said, rf"X11 readback ready for {WIDTH}x{HEIGHT} swapchain image \([1-9]\d* bytes, eager\)")
                else:
                    self.assertNotIn("X11 readback ready", said)

    def test_the_app_is_told_whether_a_program_follows_the_screen(self):
        # Made smaller by the app (its render scale), Tomb Raider's swapchain followed the X screen down to 1368x950 while
        # the game rendered on at 2360x1640 (passes of 2.9 Mpx, iPad build 345): no frame was cheaper. After each resize
        # the app is told once whether the program follows (pinguin_native_set_follow_watcher) and the size it renders
        # at: as soon as three frames show it following, else 2 s after; so is it once a program's first frames are
        # known. gldepth draws at the window's new size ("follow"), or on at its first size in the window ("keeps": the
        # top-left of a wider window, past the edges of a narrower one, which then shows only part of the picture), or
        # into a framebuffer of its own at its first size, blitted to the whole window ("offscreen", as Tomb Raider
        # does), or at 1280x720 from the start (a game whose settings ask for a size bigger than the screen).
        first = f"{WIDTH}x{HEIGHT}"
        said = self.screen_made(["keeps", "offscreen", "1280x720"], "watch")
        self.assertEqual(re.findall(r"pinguin-linux: the program (.*)", said),
                         ["keeps a size of its own, rendering at 1280x720"], said[-3000:])
        # A new program is told to keep a size of its own once frames held it 5 s: Tomb Raider's logos and videos came
        # at 1920x1080 before the game rendered at the screen's size (iPhone builds 370 and 371), and the app told the
        # user to pick that size in its settings. "settles N" renders N s at 1280x720 off screen, then at the window's
        # size in it. Settled within 5 s, it is told to follow the screen alone; later, it is told to keep its size,
        # then to follow the screen once three frames show it.
        said = self.screen_made(["keeps", "offscreen", "1280x720", "settles", "3"], "watch")
        self.assertIn("gldepth: now drawing at the window's", said, said[-3000:])
        self.assertEqual(re.findall(r"pinguin-linux: the program (.*)", said),
                         [f"follows the screen, rendering at {first}"], said[-3000:])
        said = self.screen_made(["keeps", "offscreen", "1280x720", "settles", "8"], "watch", 2)
        self.assertEqual(re.findall(r"pinguin-linux: the program (.*)", said),
                         ["keeps a size of its own, rendering at 1280x720",
                          f"follows the screen, rendering at {first}"], said[-3000:])
        self.assertIn(f"vulkan: the program now renders at {first} with the X screen at {first}: it follows the screen",
                      said, said[-3000:])
        # What a program that ended rendered counts no more: made again once gldepth is gone, the screen is told as
        # followed at its size, no program showing frames. (The first resize comes before the 2 s that gldepth's own
        # watch waits, keeping a size of its own, and replaces it.)
        said = self.screen_made(["keeps", "offscreen", "1280x720"], f"{WIDTH + 128}x{HEIGHT},{WIDTH - 128}x{HEIGHT}", 2)
        self.assertEqual(re.findall(r"pinguin-linux: the program (.*)", said),
                         ["keeps a size of its own, rendering at 1280x720",
                          f"follows the screen, rendering at {WIDTH - 128}x{HEIGHT}"], said[-3000:])
        for wide in (WIDTH + 128, WIDTH - 128):
            size = f"{wide}x{HEIGHT}"
            for arguments, answer in ((["keeps", "follow"], f"follows the screen, rendering at {size}"),
                                      (["keeps"], f"keeps a size of its own, rendering at {first}"),
                                      (["keeps", "offscreen"], f"keeps a size of its own, rendering at {first}")):
                with self.subTest(size=size, arguments=arguments):
                    said = self.screen_made(arguments, size)
                    self.assertIn(f"pinguin-linux: the X screen made {size}\n", said, said[-3000:])
                    self.assertIn(f"gldepth: the screen is now {size}", said, said[-3000:])
                    self.assertEqual(re.findall(r"pinguin-linux: the program (.*)", said),
                                     [f"follows the screen, rendering at {first}", answer], said[-3000:])
                    if wide < WIDTH and arguments == ["keeps"]:
                        self.assertIn(f"vulkan: frames of {size} drawn from (0, 0) to ({WIDTH}, {HEIGHT}) for 3 frames: "
                                      "they hold only part of the program's picture", said, said[-3000:])
                    else:
                        self.assertNotIn("they hold only part", said, said[-3000:])

    def test_a_program_drawing_at_its_old_size_is_shown_at_that_size(self):
        # The app made the X screen wider under Tomb Raider (its Full screen setting): the window grew with it and zink
        # made a 2616x1206 swapchain, but the game drew on at 2248x1206, in the left, with a dark strip on the right.
        # Frames whose program draws only in their top-left are shown at that size, which the app scales and centres; a
        # program that draws at its window's new size is shown whole. gldepth draws one way or the other while the app
        # widens the screen (guest programs cannot pick another size: RandR offers them the screen's alone).
        wide = WIDTH + 128
        for follow in (False, True):
            with self.subTest(follow=follow):
                said = self.screen_made(["keeps", "follow"] if follow else ["keeps"], f"{wide}x{HEIGHT}")
                self.assertIn("gldepth: drew on after the screen grew", said, said[-3000:])
                after = said[said.index("gldepth: the screen is now"):]
                sizes = re.findall(r"the presenter got \d+ frames of (\d+x\d+)", after)
                self.assertTrue(sizes, said[-3000:])
                if follow:
                    self.assertNotIn("drawn in their top-left", said, said[-3000:])
                    self.assertEqual(sizes[-1], f"{wide}x{HEIGHT}", said[-3000:])
                else:
                    self.assertIn(f"vulkan: frames of {wide}x{HEIGHT} drawn in their top-left {WIDTH}x{HEIGHT}", said,
                                  said[-3000:])
                    self.assertEqual(sizes[-1], f"{WIDTH}x{HEIGHT}", said[-3000:])

    def screen_made(self, arguments, size, answers=None):
        """What gldepth (with `arguments`) and the frontend say when it makes the X screen `size` as an app does
        (PINGUIN_TEST_FOLLOW: pinguin_native_x11_resize once 60 frames were shown), up to the follow watch's answers (for
        gldepth's first frames, then the resize) and gldepth's last line; with `size` "watch", up to the first answer.
        `size` may list sizes made in turn, 6 s apart ("WxH,WxH"); `answers` says how many answers to wait for when a
        resize replaces a watch not answered yet."""
        with tempfile.TemporaryDirectory(prefix="pinguin-vk-") as tmp:
            for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0", "tmp/gldepth-drawing"):
                (ROOT / stale).unlink(missing_ok=True)
            session = pinguin_linux(
                [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp",
                  "built-ins", "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten",
                  "tcp"],
                 ["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "MESA_LOADER_DRIVER_OVERRIDE=zink",
                  "GALLIUM_DRIVER=zink", "LIBGL_ALWAYS_SOFTWARE=1", "/opt/pinguin/vk/gldepth", *arguments]],
                env=["DISPLAY=:0"], options=["--wait-unix", "/tmp/.X11-unix/X0"], host_libs=ROOT,
                host_env={**host_vulkan(tmp), "PINGUIN_TEST_PRESENTER": "1", "PINGUIN_TEST_FOLLOW": size})
            output = []
            reader = threading.Thread(target=lambda: output.extend(iter(session.stdout.readline, b"")), daemon=True)
            reader.start()
            try:
                deadline = time.monotonic() + 300
                expected, end = ((1, ()) if size == "watch" else
                                 (2 + size.count(","), (b"gldepth: drew on", b"gldepth: the screen never")))
                answers = answers or expected
                while not (sum(b"pinguin-linux: the program " in line for line in output) >= answers and
                           (not end or any(e in line for line in output for e in end))):
                    self.assertTrue(time.monotonic() < deadline and session.poll() is None,
                                    b"".join(output).decode(errors="replace")[-3000:])
                    time.sleep(1)
                time.sleep(3)  # nothing more is told
            finally:
                session.terminate()
                session.wait(timeout=30)
                reader.join(timeout=5)
        return b"".join(output).decode(errors="replace")

    def depth_frames(self, arguments, want=True, until=b"pinguin-linux: frame 100 "):
        """What gldepth (with `arguments`, drawing in a window as large as the screen) and the frontend say over its first
        100 frames shown, with the frontend's presenter asking for each frame's depth as frame generation does
        (PINGUIN_TEST_DEPTH: pinguin_native_want_depth, then pinguin_native_present_depth with each frame) and the guest
        WSI reading back each depth copy it makes; with want=False, as without frame generation, until `until`."""
        depth = ["PINGUIN_TEST_DEPTH=1"] if want else []
        with tempfile.TemporaryDirectory(prefix="pinguin-vk-") as tmp:
            for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0", "tmp/gldepth-drawing"):
                (ROOT / stale).unlink(missing_ok=True)
            session = pinguin_linux(
                [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp",
                  "built-ins", "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten",
                  "tcp"],
                 ["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "MESA_LOADER_DRIVER_OVERRIDE=zink",
                  "GALLIUM_DRIVER=zink", "LIBGL_ALWAYS_SOFTWARE=1", *depth, "/opt/pinguin/vk/gldepth", *arguments]],
                env=["DISPLAY=:0"], options=["--wait-unix", "/tmp/.X11-unix/X0"], host_libs=ROOT,
                host_env={**host_vulkan(tmp), "PINGUIN_TEST_PRESENTER": "1",
                          **({"PINGUIN_TEST_DEPTH": "1"} if want else {})})
            output = []
            reader = threading.Thread(target=lambda: output.extend(iter(session.stdout.readline, b"")), daemon=True)
            reader.start()
            try:
                deadline = time.monotonic() + 300
                while not any(until in line for line in output):
                    self.assertTrue(time.monotonic() < deadline and session.poll() is None,
                                    b"".join(output).decode(errors="replace")[-3000:])
                    time.sleep(1)
            finally:
                session.terminate()
                session.wait(timeout=30)
                reader.join(timeout=5)
        return b"".join(output).decode(errors="replace")

    def test_frame_generation_gets_each_frames_depth(self):
        # The app's frame generation asks for each frame's depth: the guest WSI copies the depth image the frame drew
        # most into, after the frame, in the present's own submission (the shower shows a frame while the program draws
        # the next into the same depth), and the presenter gets the copy with the frame. gldepth "keeps" clears its
        # depth to 1 and covers the screen with a square at z 0 each frame: the copy holds 0.5 everywhere, and would
        # hold 1 had it been made after the next frame's clear. No frame comes without its depth once one came with it:
        # the frame's draws are counted on the depth image as its command buffers are submitted, in the order the frame
        # is then presented, not as they are recorded (zink and DXVK record the next frame on one thread while another
        # submits and presents the one before; frame 100 of "turned" once came without its depth, its draws counted
        # with the frame before).
        all_with_depth = "pinguin-linux: by frame 100, 0 frames came without depth after one came with it"
        said = self.depth_frames(["keeps"])
        self.assertIn(all_with_depth, said, said[-3000:])
        self.assertIn("pinguin-linux: frame 1 came with its depth\n", said, said[-3000:])
        self.assertIn("pinguin-linux: frame 100 came with its depth\n", said, said[-3000:])
        self.assertRegex(said, rf"vulkan: frame depth {WIDTH}x{HEIGHT}: top 0\.500, bottom 0\.500")
        self.assertNotRegex(said, r"vulkan: frame depth \d+x\d+: top 1\.000")
        # Drawn into a framebuffer of its own, then blitted to the window, as Tomb Raider does: "keeps offscreen depth"
        # gives it a depth buffer and draws the top half alone. Through zink a GL framebuffer of the program's own is
        # stored the other way up from its window (zink flips the window's viewport; the blit turns it back): the copy
        # has its near half at the bottom, and comes said to be upside down.
        said = self.depth_frames(["keeps", "offscreen", "depth"])
        self.assertIn("pinguin-linux: frame 100 came with its depth, upside down", said, said[-3000:])
        self.assertIn(all_with_depth, said, said[-3000:])
        self.assertRegex(said, rf"vulkan: frame depth {WIDTH}x{HEIGHT}: top 1\.000, bottom 0\.500")
        # A D3D game drawn through GL (wined3d, Valve's ToGL) keeps its own framebuffers the other way, its first row
        # at the top, so that D3D's shaders sample them right: "turned" draws its picture turned over and blits it back.
        # The host goes by GL's convention and says that depth is upside down while it is not: the app's frame
        # generation does not take its word for it, and reads which way up from the depth and the frame themselves
        # (depthVote, tools/framegen's --depth-said-flipped).
        said = self.depth_frames(["keeps", "offscreen", "depth", "turned"])
        self.assertIn("pinguin-linux: frame 100 came with its depth, upside down", said, said[-3000:])
        self.assertIn(all_with_depth, said, said[-3000:])
        self.assertRegex(said, rf"vulkan: frame depth {WIDTH}x{HEIGHT}: top 0\.500, bottom 1\.000")
        # The program's own frames are the same whether frame generation takes their depth or not. "stencil" draws as a
        # deferred renderer does (Tomb Raider): a D32F_S8 framebuffer, the top half marked in the stencil, a new pass,
        # red where the stencil is set; it reads back its own framebuffer at frame 100. Taking the depth (TRANSFER_SRC,
        # the depth stored, the copy and its barriers after each frame) must change none of it. lavapipe keeps
        # attachments whatever their store op, unlike a tiled GPU: this checks the program's passes and ops, not the
        # GPU's memory.
        red = re.compile(r"gldepth: frame 100 red: top (\d+) of (\d+), bottom (\d+) of (\d+)")
        with_depth = self.depth_frames(["keeps", "offscreen", "depth", "stencil"], until=b"gldepth: frame 100 red")
        without = self.depth_frames(["keeps", "offscreen", "depth", "stencil"], want=False, until=b"gldepth: frame 100 red")
        self.assertIn("came with its depth", with_depth, with_depth[-3000:])
        for said in (with_depth, without):
            found = red.search(said)
            self.assertTrue(found, said[-3000:])
            top, top_all, bottom, _ = map(int, found.groups())
            self.assertEqual((top, bottom), (top_all, 0), said[-3000:])
        self.assertEqual(red.search(with_depth).groups(), red.search(without).groups())
        # Without a depth buffer of its own, its frames come without.
        said = self.depth_frames(["keeps", "offscreen"])
        self.assertIn("pinguin-linux: frame 100 came without depth", said, said[-3000:])
        self.assertNotIn("vulkan: frame depth", said)

    def test_a_frame_dump_writes_each_pass(self):
        # pinguin_native_dump_frames (PINGUIN_TEST_DUMP_FRAME, PINGUIN_TEST_DUMP_FRAMES): zink's passes of two gldepth
        # frames, each attachment sampled and copied whole as a PNG whose stored data holds the picture's every row,
        # frame.txt naming the passes of both frames in order, samples.txt the samples.
        with tempfile.TemporaryDirectory(prefix="pinguin-dump-") as dump:
            said = self.gldepth(["PINGUIN_VK_STATS=1"], ["rest"], b"gldepth: after its last frame",
                                {"PINGUIN_TEST_PRESENTER": "1", "PINGUIN_TEST_DUMP_FRAME": dump,
                                 "PINGUIN_TEST_DUMP_FRAMES": "2"})
            self.assertRegex(said, r"frame dump: \d+ passes in 2 frames, [1-9]\d* of [1-9]\d* attachments written, "
                                   r"[1-9]\d* sampled", said[-3000:])
            lines = (Path(dump) / "frame.txt").read_text().splitlines()
            self.assertGreater(len(lines), 1)
            columns = lines[0].split()
            rows = [dict(zip(columns, line.split())) for line in lines[1:]]
            self.assertEqual({row["frame"] for row in rows}, {"0", "1"})
            name = next(row["file"] for row in rows if row["file"] != "-")
            # A depth attachment also gives its values as they are, between 0 and 1; a colour one, how its samples look.
            for line, row in zip(lines[1:], rows):
                self.assertEqual(len(row), len(columns), line)
                self.assertEqual(row["draws"], "0", line)  # gldepth rest only clears
                if row["slot"].startswith("depth"):
                    low, high = float(row["depth-min"]), float(row["depth-max"])
                    self.assertTrue(0 <= low <= high <= 1, line)
                else:
                    self.assertRegex(row["top"] + row["bottom"], r"^[0-9a-f]{12}$", line)
                    self.assertTrue(0 <= int(row["top-black"]) <= 48, line)
            # One line of samples for each row of frame.txt: frame, pass, slot and 96 values; where the colour attachment
            # was copied whole too, they are its pixels at the grid's points, 12 by 8 cell centres.
            points = (Path(dump) / "samples.txt").read_text().splitlines()[1:]
            self.assertEqual(len(points), len(rows))
            self.assertTrue(all(len(line.split()) == 3 + 96 for line in points))
            compared = 0
            for row, line in zip(rows, points):
                if row["file"] == "-" or not row["slot"].startswith("colour"):
                    continue
                png = (Path(dump) / row["file"]).read_bytes()
                w, h = struct.unpack(">II", png[16:24])
                at = png.index(b"IDAT")
                pixels = zlib.decompress(png[at + 4:at + 4 + struct.unpack(">I", png[at - 4:at])[0]])
                values = line.split()[3:]
                for p, value in enumerate(values):
                    x, y = (2 * (p % 12) + 1) * w // 24, (2 * (p // 12) + 1) * h // 16
                    start = y * (w * 4 + 1) + 1 + x * 4
                    self.assertEqual(pixels[start:start + 3].hex(), value, (row["file"], p))
                compared += 1
            self.assertGreater(compared, 0)
            data = (Path(dump) / name).read_bytes()
            self.assertEqual(data[:8], b"\x89PNG\r\n\x1a\n")
            width, height = struct.unpack(">II", data[16:24])
            idat = data.index(b"IDAT")
            size = struct.unpack(">I", data[idat - 4:idat])[0]
            raw = zlib.decompress(data[idat + 4:idat + 4 + size])
            row = width * 4 + 1
            self.assertEqual(len(raw), row * height)
            # Opaque: a viewer lays a picture with the game's alpha over white, which washed the last pass out.
            self.assertTrue(all(raw[y * row + 1:(y + 1) * row][3::4] == b"\xff" * width for y in range(height)))

    def test_a_frame_dump_samples_depth_and_stencil(self):
        # gldepth "keeps offscreen depth stencil" draws into a framebuffer of its own with a D32F_S8 depth and stencil
        # renderbuffer, as Tomb Raider does, and marks the picture's top half 1 in the stencil. The dump samples both
        # aspects apart ("depth0", "stencil0": one half 1, the other 0), writes each whole copy's texels raw beside its
        # PNG when the PNG cannot hold them as they are (depth, stencil), and leaves no attachment out. On iPad build
        # 377 Tomb Raider's dump sampled none of 203 passes' attachments, without saying why; the last line now says.
        with tempfile.TemporaryDirectory(prefix="pinguin-dump-") as dump:
            said = self.gldepth(["PINGUIN_VK_STATS=1"], ["keeps", "offscreen", "depth", "stencil"], b"frame dump:",
                                {"PINGUIN_TEST_PRESENTER": "1", "PINGUIN_TEST_DUMP_FRAME": dump,
                                 "PINGUIN_TEST_DUMP_FRAMES": "1"})
            m = re.search(r"frame dump: \d+ passes in 1 frames, [1-9]\d* of [1-9]\d* attachments written, [1-9]\d* "
                          r"sampled; not sampled: image not known (\d+), no device (\d+), no size (\d+), multisampled "
                          r"(\d+), transient (\d+), format (\d+)", said)
            self.assertIsNotNone(m, said[-3000:])
            self.assertEqual(m.groups(), ("0",) * 6, m.group(0))
            lines = (Path(dump) / "frame.txt").read_text().splitlines()
            columns = lines[0].split()
            rows = [dict(zip(columns, line.split())) for line in lines[1:]]
            stencils = [row for row in rows if row["slot"] == "stencil0"]
            self.assertTrue(stencils, "\n".join(lines))
            self.assertTrue(any(row["slot"] == "depth0" for row in rows), "\n".join(lines))
            halves = {(row["top"], row["bottom"]) for row in stencils}
            self.assertTrue(halves & {("010101", "000000"), ("000000", "010101")}, "\n".join(lines))
            for row in rows:
                if row["file"] == "-" or row["slot"].startswith("colour"):
                    continue
                raw = Path(dump) / (row["file"] + ".raw")
                bytes_per_texel = 1 if row["slot"].startswith("stencil") else 4
                self.assertEqual(raw.stat().st_size, int(row["width"]) * int(row["height"]) * bytes_per_texel, row)

    def test_a_frame_dump_counts_each_pass_s_draws(self):
        # frame.txt's draws, unrolled, skipped and viewport: what each pass drew with, to tell a pass that drew nothing
        # from one whose draws left no mark. gldepth "splits 3" clears its framebuffer, draws a square, then three
        # squares that sample its depth: zink ends the pass before the first of them, for the barrier that makes the
        # depth readable, and gets the squares after the first sampling one as one draw. The pass it starts again
        # takes the depth read-only (tools/mesa/patches/0024), so the second sampling draw needs no barrier and stays
        # in it: a pass of one draw, then one of two. "splits 3 alternate" writes the depth before each sampling
        # square: each sampling square draws in a pass of its own, after the barrier, and each square that writes
        # after one that sampled in a pass of its own too, after the pass that sampled ends. All in a 256 by 256
        # viewport with depths 0 to 1. Unrolled and skipped come from KosmicKrisp alone ("-" here). Frames are
        # counted as the app's presenter takes them (PINGUIN_TEST_PRESENTER), from a window that fills the screen
        # ("screen").
        bundled = (ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists()
        mesa = ["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri",
                "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk"] if bundled else []
        for order, draws in (("merged", [1, 2]), ("alternate", [1] * 6)):
            with tempfile.TemporaryDirectory(prefix="pinguin-dump-") as dump:
                said = self.gldepth(["PINGUIN_VK_STATS=1", "PINGUIN_VK_DRIVER=kosmickrisp", *mesa],
                                    ["splits", "3", order, "screen"], b"gldepth: splits:",
                                    {"PINGUIN_TEST_PRESENTER": "1", "PINGUIN_TEST_DUMP_FRAME": dump,
                                     "PINGUIN_TEST_DUMP_FRAMES": "1"})
                self.assertRegex(said, r"frame dump: \d+ passes in 1 frames", said[-3000:])
                lines = (Path(dump) / "frame.txt").read_text().splitlines()
                columns = lines[0].split()
                rows = [dict(zip(columns, line.split())) for line in lines[1:]]
                self.assertTrue(all(len(row) == len(columns) for row in rows), "\n".join(lines))
                passes = {}
                for row in rows:
                    if row["width"] == "256" and row["height"] == "256":
                        passes[int(row["pass"])] = (int(row["draws"]), row["unrolled"], row["skipped"], row["viewport"])
                self.assertEqual(list(passes.values()), [(n, "-", "-", "0,0,256,256@0-1") for n in draws],
                                 order + "\n" + "\n".join(lines))

    @unittest.skipUnless((ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists(), "no bundled Mesa")
    def test_a_dynamic_vertex_buffer_keeps_every_write(self):
        # gldepth "dynamic" keeps a vertex buffer as Direct3D 9 games do (Source through ToGL): new storage when its
        # ring is full, unsynchronized maps, and now and then a write in place; 30 frames of 256 cells, each read back.
        # On a GPU that shares the system's memory (lavapipe's, Apple's), Mesa (tools/mesa/patches/0017) gives a busy
        # buffer new storage for a write in place.
        said = self.gldepth(["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri",
                             "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk"], ["dynamic"], b"gldepth: dynamic")
        print("\n".join(line for line in said.splitlines() if "dynamic" in line or "ZINK" in line))
        self.assertIn("gldepth: dynamic: 0 of 7680 cells wrong in 30 frames, error 0x0", said)

    @unittest.skipUnless((ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists(), "no bundled Mesa")
    def test_core_vertex_offsets_are_not_client_pointers(self):
        said = self.gldepth(["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri",
                             "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk"],
                            ["unbound"], b"gldepth: unbound")
        self.assertIn("unbound and rebound, five draws correct", said)

    @unittest.skipUnless((ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists(), "no bundled Mesa")
    def test_sample_glyphs_between_partial_atlas_updates(self):
        said = self.gldepth(["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri",
                             "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk",
                             "ZINK_DEBUG=rp", "LIBGL_KOPPER_DRI2=1", "PINGUIN_VK_STATS=1"],
                            ["atlas"], b"gldepth: atlas", {"PINGUIN_TEST_VK_CALLS": "1"})
        self.assertIn("atlas red and alpha correct in 64 draws", said)
        totals = re.findall(r"R8 totals: (\d+) full, (\d+) partial, (\d+) red-to-alpha views", said)
        self.assertTrue(totals, said)
        full, partial, alpha = (sum(map(int, column)) for column in zip(*totals))
        self.assertGreaterEqual(full, 1)
        self.assertGreaterEqual(partial, 63)
        self.assertGreaterEqual(alpha, 1)

    @unittest.skipUnless((ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists(), "no bundled Mesa")
    def test_texture_uploads_recycle_staging_before_the_first_draw(self):
        # 64 images of 4 MiB each stay alive. Allow another two upload budgets for
        # staging, allocation granularity and other device objects on lavapipe.
        for mode in ("rgba", "compressed"):
            with self.subTest(mode=mode):
                said = self.gldepth(["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri",
                                     "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk",
                                     "ZINK_DEBUG=rp", "LIBGL_KOPPER_DRI2=1"],
                                    ["uploads", mode], b"gldepth: upload readback",
                                    {"PINGUIN_TEST_VK_MEMORY": "1", "LP_NUM_THREADS": "2"})
                self.assertIn("gldepth: upload readback passed", said)
                before, queued, _ = said.partition("gldepth: uploads queued")
                self.assertTrue(queued)
                samples = re.findall(r"live device memory (\d+) KiB", before)
                self.assertTrue(samples)
                peak = max(map(int, samples))
                self.assertGreaterEqual(peak, 256 * 1024)
                self.assertLess(peak, (256 + 2 * 64) * 1024)

    @unittest.skipUnless((ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists(), "no bundled Mesa")
    def test_dxt_textures_stay_compressed_on_a_gpu_without_bc(self):
        # Apple's A16 GPU samples ASTC but not BC. Mesa unpacked every DXT texture to RGBA8 there (8 times DXT1's size,
        # 4 times DXT5's) and Tomb Raider ran out of memory on the iPad with 2.2 GB on the GPU. Patch 0022 keeps them
        # as ASTC 4x4 instead. PINGUIN_TEST_VK_NO_BC hides BC from lavapipe as KosmicKrisp does on that GPU, and
        # PINGUIN_TEST_VK_ASTC_BLOCKS gives lavapipe ASTC images that hold the blocks (it cannot sample them): Mesa
        # decodes its first uploads back from them and says how close they are. The switch off goes through
        # PINGUIN_NATIVE_FEX_ENV, as a device's engine settings set it.
        mesa = ["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri", "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk"]
        a16 = {"PINGUIN_TEST_VK_NO_BC": "1", "PINGUIN_TEST_VK_ASTC_BLOCKS": "1"}
        runs = {"astc": a16, "unpacked": {**a16, "PINGUIN_NATIVE_FEX_ENV": "MESA_PINGUIN_DXT_AS_ASTC=0"}, "bc": {}}
        peaks, said = {}, {}
        for name, host in runs.items():
            said[name] = self.gldepth(mesa, ["dxt", "memory"], b"gldepth: dxt done",
                                      {**host, "PINGUIN_TEST_VK_MEMORY": "1", "LP_NUM_THREADS": "2"})
            samples = re.findall(r"live device memory (\d+) KiB", said[name])
            self.assertTrue(samples, said[name])
            peaks[name] = max(map(int, samples)) >> 10
        checks = re.findall(r"an upload of \d+x\d+ (\S+) decoded back from the texture \(\d+x\d+\): within (\d+) in "
                            r"colour and (\d+) in alpha, (\d+) and (\d+) in the \d+ blocks", said["astc"])
        print(f"\npeak device memory, MiB: {peaks}\n" + "\n".join(" ".join(c) for c in checks))
        # Unpacked (the switch off) and native BC: drawn texel for texel as the blocks say.
        self.assertIn("gldepth: dxt done: correct", said["unpacked"])
        self.assertIn("gldepth: dxt done: correct", said["bc"])
        self.assertIn("the GPU takes no S3TC: DXT textures are kept unpacked to RGBA8", said["unpacked"])
        self.assertNotIn("takes no S3TC", said["bc"])
        # As ASTC 4x4: every kind decoded back within rounding, the DXT5 blocks whose colour and alpha both vary
        # within their 4 alpha levels.
        self.assertIn("the GPU takes no S3TC: DXT textures are kept as ASTC 4x4", said["astc"])
        self.assertEqual({c[0] for c in checks},
                         {"MESA_FORMAT_RGB_DXT1", "MESA_FORMAT_RGBA_DXT1", "MESA_FORMAT_RGBA_DXT3",
                          "MESA_FORMAT_RGBA_DXT5", "MESA_FORMAT_SRGBA_DXT5"}, said["astc"])
        for name, colour, alpha, lost_colour, lost_alpha in checks:
            self.assertLessEqual(int(colour), 4, name)
            self.assertLessEqual(int(alpha), 4, name)
            if name != "MESA_FORMAT_RGB_DXT1":  # blocks using black that no pattern fits: on a line, approximated
                self.assertLessEqual(int(lost_colour), 8, name)
            self.assertLessEqual(int(lost_alpha), 64, name)
        totals = re.findall(r"DXT textures without S3TC: ([\d.]+) MiB of DXT1, ([\d.]+) of DXT3, ([\d.]+) of DXT5 "
                            r"kept as ([\d.]+) MiB of ASTC 4x4 .*DXT5 ([\d.]+)%", said["astc"])
        self.assertTrue(totals, said["astc"])
        dxt5, astc, lost = float(totals[-1][2]), float(totals[-1][3]), float(totals[-1][4])
        self.assertGreaterEqual(dxt5, 16)
        self.assertGreaterEqual(astc, 16)
        self.assertGreater(lost, 0)
        # 16 MiB of DXT5: 64 MiB unpacked, 16 as ASTC 4x4 or as DXT5 itself.
        self.assertLess(peaks["astc"], peaks["unpacked"] - 40)
        self.assertLess(peaks["astc"], peaks["bc"] + 8)

    @unittest.skipUnless((ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists(), "no bundled Mesa")
    def test_dxt_textures_from_a_pixel_buffer_are_drawn_as_given(self):
        # Tomb Raider on the iPhone, which samples BC, showed some surfaces plain black, as a DXT1 texture of zeros is.
        # gldepth "dxt pbo" uploads DXT1, DXT3 and DXT5 textures and their levels down to 1x1 from pixel buffers
        # (glCompressedTexImage2D, and glCompressedTexSubImage2D into empty levels), draws each level texel for texel
        # and compares it with its own decoding. With BC, as KosmicKrisp has on the iPhone, Mesa draws the blocks into
        # a view of the texture with a texel a block (st_try_pbo_compressed_texsubimage); without, as on the iPad
        # (here unpacked), it reads the buffer on the CPU. Patch 0028 says what the uploads held, by format and source:
        # how many, the levels under 4x4, those all zero; and reads the first 3 of each back from the texture.
        mesa = ["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri", "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk"]
        runs = {"bc": {}, "unpacked": {"PINGUIN_TEST_VK_NO_BC": "1",
                                       "PINGUIN_NATIVE_FEX_ENV": "MESA_PINGUIN_DXT_AS_ASTC=0"}}
        kind = re.compile(r"(\w+) from (a pixel buffer|memory) (\d+) "
                          r"\([\d.]+ MiB, (\d+) under 4x4, (\d+) of (\d+) zero\)")
        back = re.compile(r"compressed uploads: (\d+)x\d+ of level \d+ \(\d+x\d+\) of (\w+) "
                          r"from (a pixel buffer|memory) read back from the texture: "
                          r"(\d+) of (\d+) blocks differ, (\d+) zero")
        dxt = ("RGB_DXT1", "RGBA_DXT1", "RGBA_DXT3", "RGBA_DXT5", "SRGBA_DXT5")
        for name, host in runs.items():
            with self.subTest(run=name):
                said = self.gldepth(mesa, ["dxt", "pbo"], b"gldepth: dxt done", {**host, "LP_NUM_THREADS": "2"})
                self.assertIn("gldepth: dxt done: correct", said, said[-3000:])
                totals = [line for line in said.splitlines() if "Pinguin: compressed uploads: " in line and
                          "read back" not in line]
                self.assertTrue(totals, said[-3000:])
                print(f"\n{name}: {totals[-1]}")
                seen = {(k[0], k[1]): tuple(map(int, k[2:])) for k in kind.findall(totals[-1])}
                read = back.findall(said)
                # Each level from a pixel buffer, 2x2 and 1x1 under 4x4; the storage made empty before
                # glCompressedTexSubImage2D is no upload. The pixel buffers read for the uploads read back only.
                for format in dxt:
                    checked = 3 if name == "bc" else 0
                    self.assertEqual(seen.get((format, "a pixel buffer")), (7, 2, 0, checked), totals[-1])
                # The texture of zeros, from memory: counted, and read back as zeros.
                self.assertEqual(seen.get(("RGB_DXT1", "memory")), (1, 0, 1, 1), totals[-1])
                if name == "bc":
                    # The first 3 levels of each, 64x64 to 16x16, and the texture of zeros: as given.
                    self.assertEqual(sorted((r[1], int(r[0])) for r in read if r[2] == "a pixel buffer"),
                                     sorted((f, s) for f in dxt for s in (64, 32, 16)), "\n".join(map(str, read)))
                    for r in read:
                        self.assertEqual(r[3], "0", r)
                    self.assertIn(("8", "RGB_DXT1", "memory", "0", "4", "4"), read)
                else:  # kept unpacked: the texture holds other blocks, nothing is read back
                    self.assertFalse(read, read)

    @unittest.skipUnless((ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists(), "no bundled Mesa")
    def test_depth_stores_are_left_out_only_where_nothing_reads_them(self):
        # pinguin_vk_store_report (PINGUIN_TEST_VK_CALLS): what each stored depth was used for next, and the depth
        # store prediction, which leaves out the store of a pass whose depth was overwritten unread 16 times running.
        # With the extensions the phone gives zink (PINGUIN_VK_DRIVER=kosmickrisp: images in GENERAL, no feedback loop
        # layout; PINGUIN_VK_NO_DESCRIPTOR_BUFFER: sets filled with templates), zink makes a depth readable to shaders
        # with a memory barrier that names no image: Tomb Raider's sampled depths (shadow maps) were counted as
        # overwritten on iPhone build 371. A depth is read where the descriptor sets bound for a draw name it. gldepth
        # "stores" samples a shadow map and a scene's depth in the next pass each frame, and leaves a third depth
        # unread until the next frame clears it: the two are read and never left out, the third is, and no prediction
        # is wrong. lavapipe keeps an attachment whatever its store op: the pixels read back check the passes and the
        # sampling, the report what a tiled GPU is told.
        mesa = ["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri", "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk"]
        # The same with every store kept (PINGUIN_VK_KEEP_DEPTH_STORES): the picture must not differ.
        for keep in (False, True):
            with self.subTest(keep=keep):
                said = self.gldepth(["PINGUIN_VK_DRIVER=kosmickrisp", "PINGUIN_VK_NO_DESCRIPTOR_BUFFER=1", *mesa],
                                    ["stores"], b"gldepth: stores:",
                                    {"PINGUIN_TEST_VK_CALLS": "1",
                                     **({"PINGUIN_VK_KEEP_DEPTH_STORES": "1"} if keep else {})})
                print("\n" + "\n".join(line for line in said.splitlines()
                                        if "by next use" in line or "gldepth: stores:" in line))
                self.assertRegex(said, r"gldepth: stores: 300 frames, .*error 0x0\n", said[-3000:])
                self.assertNotIn("(wrong)", said)
                reports = re.findall(r"stores, Mpx/s, by next use: .*?; depth loaded [\d.]+, read ([\d.]+), "
                                     r"overwritten ([\d.]+); prediction ([^,]+), predicted away ([\d.]+), (\d+) wrong",
                                     said)
                self.assertGreaterEqual(len(reports), 2, said[-3000:])
                self.assertEqual({r[2] for r in reports}, {"off" if keep else "on"}, reports)
                self.assertGreater(sum(float(r[0]) for r in reports), 0, reports)  # the shadow map, the scene's depth
                away = sum(float(r[3]) for r in reports)  # the depth no one reads
                if keep:
                    self.assertEqual(away, 0, reports)
                else:
                    self.assertGreater(away, 0, reports)
                self.assertEqual(sum(int(r[4]) for r in reports), 0, reports)

    def test_occlusion_queries_count_exactly_as_source_reads_them(self):
        # Source's HDR exposure: a query per brightness bucket each frame, reused once its result is read, polled
        # without waiting; counts that change every frame (some 0, two buckets only asking whether anything passed).
        # A stale, zero or wrong count is what made Garry's Mod's exposure jump. With Pinguin's Mesa in the root, its
        # query patches (0018 polls without flushing, 0019 reads single-span queries from the pool) are on this path.
        bundled = (ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists()
        mesa = ["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri",
                "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk"] if bundled else []
        said = self.gldepth(mesa, ["exposure"], b"gldepth: exposure: ")
        self.assertRegex(said, r"gldepth: exposure: \d+ results, 0 wrong", said[-3000:])

    def test_the_report_says_what_split_a_pass(self):
        # pinguin_vk_call_report (PINGUIN_TEST_VK_CALLS): a pass that starts again on what the pass before stored is
        # counted under what came between; gldepth "queries" reads a query's result in the middle of each frame.
        # With Pinguin's Mesa in the root (tools/mesa/build-mesa.sh --release, as the app ships it), a poll of a query
        # whose batch is still being recorded does not flush (patch 0018) and single-span queries are read directly
        # from the pool without vkCmdCopyQueryPoolResults (patch 0019): no pass starts again and no query copies run.
        bundled = (ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists()
        mesa = ["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri",
                "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk"] if bundled else []
        said = self.gldepth(["PINGUIN_VK_STATS=1", *mesa], ["queries"], b"gldepth: 120 frames",
                            {"PINGUIN_TEST_VK_CALLS": "1"})
        self.assertIn("118 read back", said)
        drawing = [line for line in said.splitlines() if "dynamic passes" in line]
        self.assertTrue(drawing, said[-3000:])
        print("\n".join(drawing[-2:]))
        again = [line for line in drawing if "passes started again" in line and
                 "after a new command buffer 0," not in line]
        if bundled:
            self.assertFalse(again, "\n".join(drawing))  # the line says nothing when no pass started again
            self.assertTrue(any("draws 0," not in line for line in drawing), "\n".join(drawing))
            for line in drawing:
                m = re.search(r"copies (\d+)(?: \(buffer (\d+), buffer to image (\d+), image (\d+), image to buffer (\d+)\))?", line)
                self.assertIsNotNone(m, line)
                total = int(m.group(1))
                other = sum(int(m.group(i)) for i in range(2, 6)) if m.group(2) is not None else 0
                self.assertEqual(total, other, line)  # no vkCmdCopyQueryPoolResults
        else:
            self.assertTrue(again, "\n".join(drawing))  # upstream zink flushes at each poll

    def test_the_report_says_which_barrier_split_a_pass(self):
        # pinguin_vk_split_report (PINGUIN_TEST_VK_CALLS): gldepth "splits" draws soft particles, a square that samples
        # the depth of the framebuffer it draws into, written in the same pass. zink makes that depth visible to the
        # fragment shader with a barrier on the pass's command buffer, so it ends the pass and starts it again: once a
        # frame, filed under "for shaders" and "after a write", the depth tests' writes before the fragment shader's
        # reads. With the extensions the phone gives zink (PINGUIN_VK_DRIVER=kosmickrisp: no attachment feedback loop
        # layout), and images kept in GENERAL (VK_KHR_unified_image_layouts), that barrier is a memory barrier.
        # "splits 3" samples it with three squares: the pass zink starts again takes the depth read-only
        # (tools/mesa/patches/0024), so the second sampling draw needs no barrier and splits nothing. Without it, zink
        # marked the depth written again in that pass, and the second square split it once more, after a pass that
        # wrote no depth (vkCmdSetDepthWriteEnable off): "depth made readable after a pass that wrote none".
        bundled = (ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists()
        mesa = ["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri",
                "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk"] if bundled else []
        for samplers in ("1", "3"):
            said = self.gldepth(["PINGUIN_VK_STATS=1", "PINGUIN_VK_DRIVER=kosmickrisp", *mesa], ["splits", samplers],
                                b"gldepth: splits:", {"PINGUIN_TEST_VK_CALLS": "1"})
            self.assertRegex(said, r"gldepth: splits: 120 frames, the depth read back as 1(2\d|3[0-6]) 255 0, error 0x0")
            lines = [line for line in said.splitlines() if "vulkan" in line]
            splits = [line for line in lines if "passes started again after barriers only" in line]
            self.assertTrue(splits, "\n".join(lines[-6:]))
            print("\n".join(splits))
            restarted = unwritten = 0
            for i, line in enumerate(lines):
                m = re.search(r"barriers only (\d+)", line)
                if not m or "vulkan per second" not in line:
                    continue
                # Each 2 s, the split line counts the starts again of the line before it, within one a second: the
                # two are read a moment apart while frames go on, and so are the split line's own counts.
                after = lines[i + 1] if i + 1 < len(lines) and "after barriers only" in lines[i + 1] else ""
                if not after:
                    self.assertLessEqual(int(m.group(1)), 1, line)
                    continue
                total = re.search(r"per second: (\d+); .*for shaders (\d+), .*; of them after a write (\d+); depth made "
                                  r"readable after a pass that wrote depth (\d+), stencil alone \d+, both \d+, none (\d+) "
                                  r"\(not known (\d+)\)", after)
                self.assertIsNotNone(total, after)
                all_, shaders, after_write, depth, none, unknown = (int(total.group(k)) for k in range(1, 7))
                self.assertLessEqual(abs(depth - all_), 1, after)  # the square before it wrote depth
                self.assertLessEqual(abs(all_ - int(m.group(1))), 1, line + "\n" + after)
                self.assertLessEqual(abs(shaders - all_), 1, after)
                self.assertLessEqual(abs(after_write - all_), 1, after)
                self.assertEqual(unknown, 0, after)
                restarted += all_ * 2
                unwritten += none * 2
                top = re.search(r"most often \(stage/access before>after\): (memory|own image) 0x([0-9a-f]+)/0x([0-9a-f]+)"
                                r">0x([0-9a-f]+)/0x([0-9a-f]+)", after)
                self.assertIsNotNone(top, after)
                src_access, dst_stage, dst_access = (int(top.group(k), 16) for k in (3, 4, 5))
                self.assertTrue(src_access & 0x400, after)  # VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                self.assertTrue(dst_stage & 0x80 and dst_access & 0x20, after)  # fragment shader, shader read
            self.assertGreaterEqual(restarted, 100)
            self.assertLessEqual(restarted, 140)  # once a frame, with 1 or 3 squares
            self.assertLessEqual(unwritten, 4)

    def test_the_depth_is_made_readable_once_per_write(self):
        # tools/mesa/patches/0024, counted from the host's split report (pinguin_vk_split_report) under
        # PINGUIN_VK_DRIVER=kosmickrisp, per frame of gldepth "splits K ORDER", whose sampling squares are each a
        # draw of their own. After a barrier made the depth readable to fragment shaders, zink starts the pass again
        # with the depth read-only, and the draws that sample it need no barrier until something writes it:
        # - "apart": a square that writes depth, then 3 that sample it: one split a frame, for shaders, after a write.
        # - "alternate": 3 times a square that writes depth, then one that samples it. Each sampling square needs the
        #   barrier, after a pass that wrote (3 for shaders). Depth writes are dynamic state: a square that writes
        #   after one that sampled draws in a new pass, after a dependency from the shader's reads to the depth tests
        #   (2 for attachments). The last square reads the depth the last one wrote (0.4).
        # - "cleared": a depth clear, then a sampling square: the clear is done in its own pass, then the barrier,
        #   then the square, once a frame. zink may record that clear on its reordered command buffer, so the split
        #   is filed under "none" (first barrier elsewhere) rather than "for shaders".
        # - "stencil": a square that writes depth, then 3 times a square that writes stencil alone (depth writes off)
        #   and one that samples the depth: one split a frame, for the first sampling square, after the pass that
        #   cleared depth and stencil and wrote depth (both). Stencil written alone leaves the depth the shaders read
        #   as it was (tools/mesa/patches/0027): the stencil squares draw in the pass that sampled the depth, and the
        #   other sampling squares read a depth they already see. Before, each stencil square ended the pass and each
        #   sampling square after one needed the barrier again: 5 splits a frame, 2 of them after a pass that wrote
        #   stencil alone and 2 for stencil writes after a read. Tomb Raider on iPhone build 369 had 323-362 a second
        #   in play, all of them for stencil written alone.
        # No split makes the depth readable after a pass that wrote none (a clear as it loads, or
        # vkCmdClearAttachments, counts as a write). The line says what the pass before such a split wrote (depth,
        # stencil alone, both) and, for a split from a sampling square to one that writes, what the pass started again
        # wrote. lavapipe runs in order and reads the right depth even without a barrier that the phone's GPU needs
        # (seen with a zink that skipped them), so the counts are what tell.
        bundled = (ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists()
        if not bundled:
            self.skipTest("no bundled Mesa")
        mesa = ["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri", "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk"]
        none = {"read_depth": 0, "read_stencil": 0, "read_both": 0, "written_depth": 0, "written_stencil": 0,
                "written_both": 0}
        cases = [("apart", "3", 128, {"all": 1, "shaders": 1, "attachments": 0, "after_write": 1,
                                      **none, "read_depth": 1}),
                 ("alternate", "3", 102, {"all": 5, "shaders": 3, "attachments": 2, "after_write": 5,
                                          **none, "read_depth": 3, "written_depth": 2}),
                 ("cleared", "1", 255, {"all": 1}),
                 ("stencil", "3", 128, {"all": 1, "shaders": 1, "attachments": 0, "after_write": 1,
                                        **none, "read_both": 1})]
        for order, squares, depth, expected in cases:
            said = self.gldepth(["PINGUIN_VK_STATS=1", "PINGUIN_VK_DRIVER=kosmickrisp", *mesa],
                                ["splits", squares, order], b"gldepth: splits:", {"PINGUIN_TEST_VK_CALLS": "1"})
            self.assertRegex(said, r"gldepth: splits: 120 frames, the depth read back as (\d+) 25[45] [0-4], error 0x0; "
                                   rf"{order}, the depth last written {depth}\b", said[-3000:])
            read = int(re.search(r"the depth read back as (\d+)", said).group(1))
            self.assertLessEqual(abs(read - depth), 8, said[-3000:])
            totals = dict.fromkeys(("all", "shaders", "attachments", "after_write", "read_depth", "read_stencil",
                                    "read_both", "none", "unknown", "written_depth", "written_stencil", "written_both",
                                    "written_none", "written_unknown"), 0)
            for line in said.splitlines():
                if "passes started again after barriers only" not in line:
                    continue
                m = re.search(r"per second: (\d+); .*for shaders (\d+), for attachments (\d+), .*of them after a write "
                              r"(\d+); depth made readable after a pass that wrote depth (\d+), stencil alone (\d+), both "
                              r"(\d+), none (\d+) \(not known (\d+)\); depth written after a read, the pass then writing "
                              r"depth (\d+), stencil alone (\d+), both (\d+), none (\d+) \(not known (\d+)\)", line)
                self.assertIsNotNone(m, line)
                for k, key in enumerate(totals):
                    totals[key] += int(m.group(k + 1)) * 2  # each line covers 2 s
            splits = [line for line in said.splitlines() if "passes started again after barriers only" in line]
            for key, per_frame in expected.items():
                # 120 frames; each 2 s line rounds its counts to one a second, within a frame in all.
                self.assertLessEqual(abs(totals[key] / 120 - per_frame), 0.15,
                                     f"{order} {key}: {totals}\n" + "\n".join(splits))
            self.assertLessEqual(totals["none"], 4, f"{order}: {totals}\n" + "\n".join(splits))
            self.assertEqual(totals["unknown"], 0, f"{order}: {totals}\n" + "\n".join(splits))
            self.assertLessEqual(totals["written_none"], 4, f"{order}: {totals}\n" + "\n".join(splits))
            self.assertEqual(totals["written_unknown"], 0, f"{order}: {totals}\n" + "\n".join(splits))

    def test_lights_through_stencil_marks_light_the_terrain(self):
        # gldepth "lights": each light marks in the stencil where its volume lies in front of the scene (stencil alone,
        # depth writes off), then lights the terrain it marked from the depth it samples, additively, as Tomb Raider's
        # deferred lights do; the read pixels must hold what each light adds. On the iPhone (build 369) parts of the
        # ground stayed black in game frames, as terrain no light reached. Under PINGUIN_VK_DRIVER=kosmickrisp zink takes
        # the paths of tools/mesa/patches/0024 and 0027 (the pass kept for stencil writes, no barrier again for a depth
        # its shaders see), without it zink's own; "cleared" clears each mark with a masked stencil clear instead;
        # "shadowed" draws into another framebuffer's depth before each light, as a shadowed light's shadow map, and
        # "sampledshadow" has the light sample that shadow map too, bound after its stencil mark;
        # "fragdepth" gives the lights a shader that outputs depth, with the depth test off; "twodepths" lights a second
        # scene at half size, its own depth and stencil, after each light of the first, as Tomb Raider keeps a full and
        # a half size depth; "invalidated" invalidates depth and stencil after the lights. lavapipe runs in order and
        # keeps what a pass stores DONT_CARE: what it shows wrong is a wrong command (a lost stencil write, a stale
        # load), not a barrier or a store the phone's GPU needs. The host counts the passes that load what the pass
        # before stored DONT_CARE ("loaded after a DONT_CARE store"), which a tiled GPU (Apple's) does not keep: none
        # may. Under the KosmicKrisp path each scene's depth is made readable once a frame, for its first light: the
        # others read a depth their shaders already see. Tomb Raider on iPhone build 371 still split about once per
        # light (0027 made the depth unseen at a depth write into any framebuffer, and at a draw whose shader output
        # depth); on iPad build 377 the depth was made readable again after the other one had been sampled (0027 kept
        # one depth seen; tools/mesa/patches/0030 keeps several).
        bundled = (ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists()
        if not bundled:
            self.skipTest("no bundled Mesa")
        mesa = ["LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri", "LD_LIBRARY_PATH=/opt/pinguin/mesa/lib:/opt/pinguin/vk"]
        for driver in (["PINGUIN_VK_DRIVER=kosmickrisp"], []):
            for variant in ([], ["cleared"], ["shadowed"], ["sampledshadow"], ["fragdepth"], ["twodepths"],
                            ["invalidated"]):
                with self.subTest(driver=driver, variant=variant):
                    said = self.gldepth(["PINGUIN_VK_STATS=1", "PINGUIN_ZINK_TELL_SECONDS=1", *driver, *mesa],
                                        ["lights", *variant], b"gldepth: lights", {"PINGUIN_TEST_VK_CALLS": "1"})
                    print("\n".join(line for line in said.splitlines() if "zink draws sampling" in line))
                    m = re.search(r"gldepth: lights[a-z ]*: 120 frames, red read ([\d ]+), wanted ([\d ]+), error 0x(\w+)",
                                  said)
                    self.assertIsNotNone(m, said[-3000:])
                    read = [int(v) for v in m.group(1).split()]
                    wanted = [int(v) for v in m.group(2).split()]
                    self.assertEqual(m.group(3), "0", said[-3000:])
                    for got, want in zip(read, wanted):
                        self.assertLessEqual(abs(got - want), 4, m.group(0))
                    splits = [line for line in said.splitlines() if "passes started again after barriers only" in line]
                    print("\n".join(splits))
                    lost = re.findall(r"loaded after a DONT_CARE store: colour ([\d.]+), depth ([\d.]+), "
                                      r"stencil ([\d.]+)", said)
                    self.assertTrue(lost, said[-3000:])
                    print(f"{driver} {variant}: loaded after a DONT_CARE store, colour/depth/stencil Mpx/s: {lost}")
                    self.assertEqual([v for v in lost if v != ("0", "0", "0")], [], f"{variant}: {lost}")
                    if not driver:
                        continue
                    # Each 2 s line counts a second's passes started again; 120 frames in all.
                    total = sum(int(re.search(r"per second: (\d+);", line).group(1)) * 2 for line in splits)
                    depths = 2 if variant == ["twodepths"] else 1  # one split a frame for each scene's depth
                    self.assertLessEqual(total / 120, depths + 0.15,
                                         f"{variant}: {total} in 120 frames\n" + "\n".join(splits))

    def test_sdl_gpu_frames_go_to_the_app(self):
        # SDL3's GPU API on Vulkan, as FNA3D draws (Terraria): a window as large as the screen has its frames shown by
        # the app from the GPU. The session's bus address (the app's base environment) keeps libdbus from launching a
        # bus, whose babysitter process would never exec and so keep SDL frozen in its fork.
        sdl = Path.home() / ".cache/pinguin/libSDL3.so.0"  # an ARM64 SDL 3 with the GPU API
        if not sdl.exists():
            self.skipTest("no ARM64 libSDL3.so.0 in the cache")
        (ROOT / "tmp/sdlgpu").mkdir(parents=True, exist_ok=True)
        shutil.copy(sdl, ROOT / "tmp/sdlgpu/libSDL3.so.0")
        with tempfile.TemporaryDirectory(prefix="pinguin-vk-") as tmp:
            for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
                (ROOT / stale).unlink(missing_ok=True)
            session = pinguin_linux(
                [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp",
                  "built-ins", "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten",
                  "tcp"],
                 ["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "PINGUIN_VK_STATS=1",
                  "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus", "/opt/pinguin/vk/sdlgpu",
                  "/tmp/sdlgpu/libSDL3.so.0", f"{WIDTH}x{HEIGHT}"]],
                env=["DISPLAY=:0"], options=["--wait-unix", "/tmp/.X11-unix/X0"], host_libs=ROOT,
                host_env={**host_vulkan(tmp), "PINGUIN_TEST_PRESENTER": "1"})
            output = []
            reader = threading.Thread(target=lambda: output.extend(iter(session.stdout.readline, b"")), daemon=True)
            reader.start()
            try:
                deadline = time.monotonic() + 240
                while not any(b"sdlgpu:" in line for line in output):
                    self.assertTrue(time.monotonic() < deadline and session.poll() is None,
                                    b"".join(output).decode(errors="replace")[-3000:])
                    time.sleep(1)
            finally:
                session.terminate()
                session.wait(timeout=30)
                reader.join(timeout=5)
        said = b"".join(output).decode(errors="replace")
        self.assertIn("sdlgpu: 60 frames presented", said, said[-3000:])
        self.assertIn("shown by the app from the GPU", said, said[-3000:])
        self.assertIn("the app showed it", said, said[-3000:])
        self.assertNotIn("fork deadlock", said)

    def test_the_last_frame_shown_from_the_gpu_is_in_the_x_window_too(self):
        # The app shows the X screen again when no frame came for a while; the window behind other windows must not be
        # empty then (a black screen while Steam's interface sat still).
        said = self.gldepth(["PINGUIN_VK_STATS=1"], ["rest", "twice"], b"gldepth: after its last frame",
                            {"PINGUIN_TEST_PRESENTER": "1"})
        self.assertIn("shown by the app from the GPU", said)
        self.assertIn("the last one shown is in the X window too", said)
        self.assertIn("the X window shows 00ffff", said)
        self.assertIn("the X window shows ff00ff", said)
        self.assertGreaterEqual(said.count("released idle X11 readback"), 2, said)
        self.assertEqual(said.count("X11 readback ready"), said.count("released idle X11 readback"), said)

    def direct_presentation(self, eager):
        settings = ["PINGUIN_VK_EAGER_READBACK=1"] if eager else []
        with tempfile.TemporaryDirectory(prefix="pinguin-vk-") as tmp:
            for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
                (ROOT / stale).unlink(missing_ok=True)
            session = pinguin_linux(
                [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp",
                  "built-ins", "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten",
                  "tcp"],
                 ["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "PINGUIN_VK_STATS=1", *settings, "/opt/pinguin/vk/vkcube",
                  "--wsi", "xcb", "--width", str(WIDTH), "--height", str(HEIGHT), "--c", "160"]],
                env=["DISPLAY=:0"], options=["--wait-unix", "/tmp/.X11-unix/X0"], host_libs=ROOT,
                host_env={**host_vulkan(tmp), "PINGUIN_TEST_PRESENTER": "1", "PINGUIN_NATIVE_LOG_EXITS": "all"})
            output = []
            reader = threading.Thread(target=lambda: output.extend(iter(session.stdout.readline, b"")), daemon=True)
            reader.start()
            try:
                deadline = time.monotonic() + 240
                while not any(b"vkcube) exits with status" in line for line in output):
                    self.assertTrue(time.monotonic() < deadline and session.poll() is None,
                                    b"".join(output).decode(errors="replace")[-3000:])
                    time.sleep(1)
            finally:
                session.terminate()
                session.wait(timeout=30)
                reader.join(timeout=5)
        return b"".join(output).decode(errors="replace")

    def gldepth(self, settings, arguments, last, host_settings=None):
        """What gldepth says on an X screen, up to the line holding `last`."""
        with tempfile.TemporaryDirectory(prefix="pinguin-vk-") as tmp:
            for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
                (ROOT / stale).unlink(missing_ok=True)
            session = pinguin_linux(
                [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp",
                  "built-ins", "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten",
                  "tcp"],
                 ["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "MESA_LOADER_DRIVER_OVERRIDE=zink",
                  "GALLIUM_DRIVER=zink", "LIBGL_ALWAYS_SOFTWARE=1", *settings, "/opt/pinguin/vk/gldepth",
                  *arguments]],
                env=["DISPLAY=:0"], options=["--wait-unix", "/tmp/.X11-unix/X0"], host_libs=ROOT,
                host_env={**host_vulkan(tmp), **(host_settings or {})})
            output = []
            reader = threading.Thread(target=lambda: output.extend(iter(session.stdout.readline, b"")), daemon=True)
            reader.start()
            try:
                deadline = time.monotonic() + 240
                while not any(last in line for line in output):
                    self.assertTrue(time.monotonic() < deadline and session.poll() is None,
                                    b"".join(output).decode(errors="replace")[-3000:])
                    time.sleep(1)
            finally:
                session.terminate()
                session.wait(timeout=30)
                reader.join(timeout=5)
                session.stdout.close()
        return b"".join(line for line in output
                        if b"gldepth:" in line or b"vulkan:" in line or b"Pinguin: " in line).decode()

    def draw(self, command, host_env=None, drawn=None, until=None):
        """Runs `command` (environment settings, then a program) on an X screen until it has drawn in colour, then calls
        `drawn` and waits until the output holds `until`, when given."""
        rfb = C.CDLL(str(rfb_library()))
        rfb.pinguin_rfb_new.argtypes, rfb.pinguin_rfb_new.restype = [C.c_int], C.c_void_p
        rfb.pinguin_rfb_run.argtypes = [C.c_void_p, CALLBACK, C.c_void_p, C.c_char_p, C.c_size_t]
        for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
            (ROOT / stale).unlink(missing_ok=True)
        latest, output = [None], []
        with tempfile.TemporaryDirectory(prefix="pinguin-vk-") as tmp:
            exported = Path(tmp) / "screen"
            session = pinguin_linux(
                [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp",
                  "built-ins", "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten",
                  "tcp", "-AlwaysShared", "-nocursor"],
                 ["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "PINGUIN_VK_STATS=1", *command]],
                env=["DISPLAY=:0"],
                options=["--wait-unix", "/tmp/.X11-unix/X0", "--export-unix", f"/tmp/screen={exported}"],
                host_libs=ROOT, host_env={**host_vulkan(tmp), **(host_env or {})})
            reader = threading.Thread(target=lambda: output.extend(session.stdout), daemon=True)
            reader.start()
            try:
                deadline = time.monotonic() + 120
                while not exported.is_socket():
                    self.assertTrue(time.monotonic() < deadline and session.poll() is None,
                                    "Xtigervnc did not start: " + b"".join(output).decode(errors="replace"))
                    time.sleep(0.5)
                sock = socket.socket(socket.AF_UNIX)
                sock.connect(str(exported))
                client = rfb.pinguin_rfb_new(sock.fileno())

                def frame(_, w, h, pixels):
                    latest[0] = C.string_at(pixels, w * h * 4)

                callback = CALLBACK(frame)
                threading.Thread(
                    target=lambda: rfb.pinguin_rfb_run(client, callback, None, C.create_string_buffer(256), 256),
                    daemon=True).start()
                deadline = time.monotonic() + 180
                while not (latest[0] and colourful_pixels(latest[0]) > 200):
                    self.assertTrue(time.monotonic() < deadline and session.poll() is None,
                                    "nothing drawn: " + b"".join(output).decode(errors="replace")[-3000:])
                    time.sleep(1)
                if drawn:
                    drawn()
                while until and until.encode() not in b"".join(output):
                    self.assertTrue(time.monotonic() < deadline and session.poll() is None,
                                    "no " + until + ": " + b"".join(output).decode(errors="replace")[-3000:])
                    time.sleep(1)
                if os.environ.get("PINGUIN_VK_FRAME"):
                    Path(os.environ["PINGUIN_VK_FRAME"]).write_bytes(latest[0])
            finally:
                session.terminate()
                session.wait(timeout=30)
                reader.join(timeout=5)
                if os.environ.get("PINGUIN_VK_OUTPUT"):
                    Path(os.environ["PINGUIN_VK_OUTPUT"]).write_bytes(b"".join(output))
        return b"".join(output).decode(errors="replace")


if __name__ == "__main__":
    unittest.main()
