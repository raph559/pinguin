import subprocess
import unittest

from native_helpers import BUILD, NATIVE, QEMU, SYSROOT, build, run_guest, TempRoot


class RunTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_runner_releases_host_resources_after_success_and_load_failure(self):
        subprocess.run(["make", "-s", "-C", str(NATIVE), "build/linux/runner-lifetime"], check=True)
        root = TempRoot()
        try:
            target = root.path / "hello"
            target.write_bytes((BUILD / "guest/hello_static").read_bytes())
            target.chmod(0o755)
            result = subprocess.run([QEMU, "-L", str(SYSROOT / "usr/aarch64-linux-gnu"),
                                     str(BUILD / "runner-lifetime"), str(root.path)], capture_output=True, timeout=90)
        finally:
            root.cleanup()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_signal_session_ends_one_run_and_its_children(self):
        from native_helpers import ROOT
        subprocess.run(["make", "-s", "-C", str(NATIVE), "build/linux/runner-session"], check=True)
        result = subprocess.run([QEMU, "-L", str(SYSROOT / "usr/aarch64-linux-gnu"), str(BUILD / "runner-session"),
                                 str(ROOT)], capture_output=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace")[-2000:])

    def test_hostcall(self):
        root = TempRoot()
        try:
            target = root.path / "hostcall"
            target.write_bytes((BUILD / "guest/hostcall").read_bytes())
            target.chmod(0o755)
            result = run_guest(["/hostcall"], root=root.path, host_env={"PINGUIN_TEST_HOSTCALLS": "1"})
            slow = run_guest(["/hostcall"], root=root.path,
                             host_env={"PINGUIN_TEST_HOSTCALLS": "1", "PINGUIN_TEST_SLOW_HOSTCALLS": "1"})
            untimed = run_guest(["/hostcall"], root=root.path,
                                host_env={"PINGUIN_TEST_HOSTCALLS": "1", "PINGUIN_TEST_UNTIMED_HOSTCALLS": "1",
                                          "PINGUIN_NATIVE_TRACE_HOSTCALLS": "1"})
        finally:
            root.cleanup()
        self.assertEqual(result.stdout, b"HOSTCALL ok\n", result.stderr)
        # hc_halve (float in, float out) is made from translated code; hc_mixed (narrow integers) and hc_missing (no
        # such call) still leave it, and give the same results.
        self.assertIn(b"fast host calls: 1\n", result.stderr)
        self.assertEqual(slow.stdout, b"HOSTCALL ok\n", slow.stderr)
        self.assertIn(b"fast host calls: 0\n", slow.stderr)
        self.assertEqual(untimed.stdout, b"HOSTCALL ok\n", untimed.stderr)
        self.assertIn(b"fast host calls: 0\n", untimed.stderr)
        self.assertIn(b"hostcall 0 (", untimed.stderr)
        self.assertNotIn(b"hostcall 1 (", untimed.stderr)  # hc_halve still bypasses the dispatcher

    def test_fault_with_bad_stack_kills_only_the_guest(self):
        root = TempRoot()
        try:
            target = root.path / "badstack"
            target.write_bytes((BUILD / "guest/badstack").read_bytes())
            target.chmod(0o755)
            result = run_guest(["/badstack"], root=root.path)
        finally:
            root.cleanup()
        self.assertEqual(result.returncode, 128 + 11, result.stderr)

    def test_static_hello(self):
        root = TempRoot()
        try:
            target = root.path / "hello"
            target.write_bytes((BUILD / "guest/hello_static").read_bytes())
            target.chmod(0o755)
            result = run_guest(["/hello"], root=root.path)
        finally:
            root.cleanup()
        self.assertEqual(result.stdout, b"hello\n", result.stderr)
        self.assertEqual(result.returncode, 7)

    def test_dynamic_true(self):
        result = run_guest(["/usr/bin/true"])
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_dynamic_echo(self):
        result = run_guest(["/usr/bin/echo", "a", "b"])
        self.assertEqual(result.stdout, b"a b\n", result.stderr)
        self.assertEqual(result.returncode, 0)

    def test_x86_binfmt_and_steam_compat_exec(self):
        import shutil
        from native_helpers import ROOT
        base = ROOT / "tmp/pinguin-exec-test"
        if base.exists():
            shutil.rmtree(base)
        try:
            (base / "FEX-Emu").mkdir(parents=True)
            (base / "SteamLinuxRuntime_4").mkdir(parents=True)
            (base / "My Game").mkdir(parents=True)
            (base / "fex/usr/bin").mkdir(parents=True)
            (base / "fexroot/lib64").mkdir(parents=True)
            (base / "fexroot/lib64/ld-linux-x86-64.so.2").write_bytes(b"")

            # Fake x86-64 (EM_X86_64=62) and i386 (EM_386=3) ELF headers.
            elf64 = bytearray(64)
            elf64[0:4] = b"\x7fELF"
            elf64[4], elf64[5], elf64[18] = 2, 1, 62
            elf32 = bytearray(64)
            elf32[0:4] = b"\x7fELF"
            elf32[4], elf32[5], elf32[18] = 1, 1, 3
            game64 = base / "My Game/game.x86_64"
            game32 = base / "My Game/game.x86"
            game64.write_bytes(bytes(elf64))
            game32.write_bytes(bytes(elf32))
            game64.chmod(0o755)
            game32.chmod(0o755)

            # Dummy Steam compat tool targets (never executed because redirects intercept them).
            for stub in (base / "FEX-Emu/fex-compat-tool", base / "SteamLinuxRuntime_4/_v2-entry-point"):
                stub.write_text("#!/bin/sh\necho SHOULD_NOT_RUN\nexit 99\n")
                stub.chmod(0o755)

            # Copy real steam/compat-exec and steam/x86-exec scripts into the test root.
            compat = base / "compat-exec"
            x86exec = base / "x86-exec"
            compat.write_bytes((NATIVE / "steam/compat-exec").read_bytes())
            x86exec.write_bytes((NATIVE / "steam/x86-exec").read_bytes())
            compat.chmod(0o755)
            x86exec.chmod(0o755)

            # Stub FEX binary that prints its received env and argv.
            fake_fex = base / "fex/usr/bin/FEX"
            fake_fex.write_text(
                "#!/bin/bash\n"
                "printf 'ROOTFS=%s\\nPRELOAD=%s\\nLIBS=%s\\nZINK=%s\\nKOPPER=%s\\nLAYERS=%s\\nARGS=' "
                "\"$FEX_ROOTFS\" \"${LD_PRELOAD:-NONE}\" \"$LD_LIBRARY_PATH\" \"$ZINK_DEBUG\" "
                "\"${LIBGL_KOPPER_DISABLE:-NONE}\" \"${VK_INSTANCE_LAYERS:-NONE}\"\n"
                "printf '[%s]' \"$@\"\n"
                "printf '\\n'\n"
            )
            fake_fex.chmod(0o755)
            compat_data = base / "compatdata/1118200"
            (compat_data / "fex-emu/Server").mkdir(parents=True)
            (compat_data / "fex-emu/Config.json").write_text('{"Config":{"RootFS":"/usr/share/guestos/fex-mesa/"}}\n')

            host_env = {
                "PINGUIN_NATIVE_X86_INTERP": "/tmp/pinguin-exec-test/x86-exec",
                "PINGUIN_NATIVE_EXEC_REDIRECT": (
                    "/FEX-Emu/fex-compat-tool=/tmp/pinguin-exec-test/compat-exec,"
                    "/_v2-entry-point=/tmp/pinguin-exec-test/compat-exec"
                ),
            }
            guest_env = [
                "PINGUIN_FEX_DIR=/tmp/pinguin-exec-test/fex",
                "PINGUIN_FEX_ROOTFS=/tmp/pinguin-exec-test/fexroot",
                "PINGUIN_MESA=0",
                "PINGUIN_LOW_INPUT_LAG=1",
                "STEAM_COMPAT_DATA_PATH=/tmp/pinguin-exec-test/compatdata/1118200",
                "LIBGL_KOPPER_DISABLE=true",
                "VK_INSTANCE_LAYERS=VK_LAYER_VALVE_rpo:VK_LAYER_VALVE_fdm_injection",
                "LD_PRELOAD=/home/deck/.local/share/Steam/ubuntu12_64/gameoverlayrenderer.so:/custom/ok.so",
                "LD_LIBRARY_PATH=/home/deck/.local/share/Steam/steamrtarm64:/home/deck/.local/share/Steam/steamrtarm64/panorama:/my/game/lib",
            ]

            # 1) Full Steam SLR4 + FEX-Emu launch chain -> spaces & args preserved, overlay & steamrtarm64 stripped.
            res = run_guest(
                ["/usr/bin/env", *guest_env,
                 "/tmp/pinguin-exec-test/FEX-Emu/fex-compat-tool", "waitforexitandrun", "--",
                 "/tmp/pinguin-exec-test/SteamLinuxRuntime_4/_v2-entry-point", "--verb=waitforexitandrun", "--",
                 "/tmp/pinguin-exec-test/My Game/game.x86_64", "--flag", "two words"],
                host_env=host_env,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            out = res.stdout.decode()
            self.assertIn("ROOTFS=/tmp/pinguin-exec-test/fexroot\n", out)
            self.assertIn("PRELOAD=/custom/ok.so\n", out)
            self.assertIn("LIBS=/tmp/pinguin-exec-test/fex/usr/lib:/opt/pinguin/vk:/my/game/lib\n", out)
            self.assertIn("ZINK=rp,flushsync\n", out)
            self.assertIn("KOPPER=NONE\n", out)
            self.assertIn("LAYERS=NONE\n", out)
            self.assertIn("ARGS=[/tmp/pinguin-exec-test/My Game/game.x86_64][--flag][two words]\n", out)
            self.assertFalse((compat_data / "fex-emu/Config.json").exists())
            self.assertTrue((compat_data / "fex-emu/Server").is_symlink())

            # 2) Direct "native" x86-64 and i386 execution via binfmt_misc (no compat wrapper).
            for target_bin in ("/tmp/pinguin-exec-test/My Game/game.x86_64", "/tmp/pinguin-exec-test/My Game/game.x86"):
                res2 = run_guest(["/usr/bin/env", *guest_env, target_bin, "arg1"], host_env=host_env)
                self.assertEqual(res2.returncode, 0, res2.stdout + res2.stderr)
                self.assertIn(f"ARGS=[{target_bin}][arg1]\n", res2.stdout.decode())

            # 3) Legacy glibc hwcap subdirectories (<rpath>/i686 for EM_386, <rpath>/x86_64 for EM_X86_64,
            #    DT_RPATH before caller LD_LIBRARY_PATH and DT_RUNPATH after caller LD_LIBRARY_PATH).
            import struct

            def make_x86_elf(is_32, tag, rpath_str):
                strtab = b"\x00" + rpath_str.encode() + b"\x00"
                if is_32:
                    vaddr = 0x08048000
                    phoff = 52
                    phnum = 2
                    dynoff = 256
                    stroff = 384
                    filesz = stroff + len(strtab)
                    eh = struct.pack("<16sHHIIIIIHHHHHH",
                                     b"\x7fELF\x01\x01\x01" + b"\x00" * 9,
                                     2, 3, 1, vaddr, phoff, 0, 0, 52, 32, phnum, 0, 0, 0)
                    ph_load = struct.pack("<IIIIIIII", 1, 0, vaddr, vaddr, filesz, filesz, 5, 0x1000)
                    dyn = struct.pack("<iI", 5, vaddr + stroff) + struct.pack("<iI", 10, len(strtab)) + \
                          struct.pack("<iI", tag, 1) + struct.pack("<iI", 0, 0)
                    ph_dyn = struct.pack("<IIIIIIII", 2, dynoff, vaddr + dynoff, vaddr + dynoff, len(dyn), len(dyn), 6, 4)
                    blob = bytearray(filesz)
                    blob[0:len(eh)] = eh
                    blob[phoff:phoff + 64] = ph_load + ph_dyn
                    blob[dynoff:dynoff + len(dyn)] = dyn
                    blob[stroff:stroff + len(strtab)] = strtab
                    return bytes(blob)
                else:
                    vaddr = 0x400000
                    phoff = 64
                    phnum = 2
                    dynoff = 256
                    stroff = 384
                    filesz = stroff + len(strtab)
                    eh = struct.pack("<16sHHIQQQIHHHHHH",
                                     b"\x7fELF\x02\x01\x01" + b"\x00" * 9,
                                     2, 62, 1, vaddr, phoff, 0, 0, 64, 56, phnum, 0, 0, 0)
                    ph_load = struct.pack("<IIQQQQQQ", 1, 5, 0, vaddr, vaddr, filesz, filesz, 0x1000)
                    dyn = struct.pack("<qQ", 5, vaddr + stroff) + struct.pack("<qQ", 10, len(strtab)) + \
                          struct.pack("<qQ", tag, 1) + struct.pack("<qQ", 0, 0)
                    ph_dyn = struct.pack("<IIQQQQQQ", 2, 6, dynoff, vaddr + dynoff, vaddr + dynoff, len(dyn), len(dyn), 8)
                    blob = bytearray(filesz)
                    blob[0:len(eh)] = eh
                    blob[phoff:phoff + 112] = ph_load + ph_dyn
                    blob[dynoff:dynoff + len(dyn)] = dyn
                    blob[stroff:stroff + len(strtab)] = strtab
                    return bytes(blob)

            (base / "Legacy32/bin").mkdir(parents=True)
            (base / "Legacy32/lib/i686").mkdir(parents=True)
            (base / "Legacy32/lib/i686/sse2").mkdir(parents=True)
            leg32 = base / "Legacy32/bin/app32"
            leg32.write_bytes(make_x86_elf(True, 15, "$ORIGIN/../lib"))  # DT_RPATH
            leg32.chmod(0o755)
            res3 = run_guest(["/usr/bin/env", *guest_env, "/tmp/pinguin-exec-test/Legacy32/bin/app32"], host_env=host_env)
            self.assertEqual(res3.returncode, 0, res3.stdout + res3.stderr)
            self.assertIn(
                "LIBS=/tmp/pinguin-exec-test/fex/usr/lib:/opt/pinguin/vk:"
                "/tmp/pinguin-exec-test/Legacy32/lib/i686/sse2:/tmp/pinguin-exec-test/Legacy32/lib/i686:/my/game/lib\n",
                res3.stdout.decode(),
            )

            (base / "Legacy64/bin").mkdir(parents=True)
            (base / "Legacy64/lib/x86_64").mkdir(parents=True)
            leg64 = base / "Legacy64/bin/app64"
            leg64.write_bytes(make_x86_elf(False, 29, "${ORIGIN}/../lib"))  # DT_RUNPATH -> after caller LD_LIBRARY_PATH
            leg64.chmod(0o755)
            res4 = run_guest(["/usr/bin/env", *guest_env, "/tmp/pinguin-exec-test/Legacy64/bin/app64"], host_env=host_env)
            self.assertEqual(res4.returncode, 0, res4.stdout + res4.stderr)
            self.assertIn(
                "LIBS=/tmp/pinguin-exec-test/fex/usr/lib:/opt/pinguin/vk:"
                "/my/game/lib:/tmp/pinguin-exec-test/Legacy64/lib/x86_64\n",
                res4.stdout.decode(),
            )
        finally:
            shutil.rmtree(base, ignore_errors=True)

    def test_priority_and_proc_comm(self):
        import shutil
        from native_helpers import ROOT
        base = ROOT / "tmp/pinguin-prio-test"
        if base.exists():
            shutil.rmtree(base)
        try:
            base.mkdir(parents=True)
            renice = base / "renice"
            compat = base / "compat-exec"
            helper = base / "steamwebhelper"
            renice.write_bytes((BUILD / "steam/renice").read_bytes())
            compat.write_bytes((NATIVE / "steam/compat-exec").read_bytes())
            shutil.copyfile(ROOT / "usr/bin/bash", helper)
            for p in (renice, compat, helper):
                p.chmod(0o755)
            script = (
                "set -e\n"
                "export PATH=/tmp/pinguin-prio-test:$PATH\n"
                "/tmp/pinguin-prio-test/steamwebhelper -c 'sleep 30; true' &\n"
                "pid=$!\n"
                "sleep 0.3\n"
                "echo COMM=$(cat /proc/$pid/comm)\n"
                "head -n 1 /proc/stat\n"
                "read -r -a s0 < /proc/$pid/stat; echo BEFORE=${s0[18]}\n"
                "during=$(/tmp/pinguin-prio-test/compat-exec /usr/bin/bash -c "
                "\"read -r -a s1 < /proc/$pid/stat; echo \\${s1[18]}\")\n"
                "echo DURING=$during\n"
                "read -r -a s2 < /proc/$pid/stat; echo AFTER=${s2[18]}\n"
                "kill $pid 2>/dev/null || true\n"
                "wait $pid 2>/dev/null || true\n"
            )
            res = run_guest(["/usr/bin/bash", "-c", script])
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            out = res.stdout.decode()
            self.assertIn("COMM=steamwebhelper\n", out)
            self.assertIn("cpu  0 0 0", out)
            self.assertIn("BEFORE=0\n", out)
            self.assertIn("DURING=19\n", out)
            self.assertIn("AFTER=0\n", out)
        finally:
            shutil.rmtree(base, ignore_errors=True)

    def test_unprivileged_user_ids(self):
        # The X server calls seteuid(0) to learn whether it runs setuid, and then ignores LIBGL_DRIVERS_PATH.
        script = ("import os\n"
                  "def call(f, *a):\n"
                  "    try:\n"
                  "        f(*a); return 'ok'\n"
                  "    except OSError as e:\n"
                  "        return e.errno\n"
                  "me = os.getuid()\n"
                  "print(call(os.seteuid, 0), call(os.setuid, 0), call(os.setresuid, -1, 0, -1), call(os.setgid, 0))\n"
                  "print(call(os.seteuid, me), call(os.setresuid, me, me, me), call(os.setreuid, -1, -1), "
                  "call(os.setresgid, -1, os.getgid(), -1))\n"
                  "print(os.getresuid() == (me, me, me))\n")
        res = run_guest(["/usr/bin/python3", "-c", script])
        self.assertEqual(res.stdout, b"1 1 1 1\nok ok ok ok\nTrue\n", res.stderr)

    def test_a_32_bit_x86_program_sees_only_maps_below_4_gib(self):
        # FEX started on an i386 program (core/loader.c): its /proc/self/maps holds only what lies below 4 GiB, as under
        # a 32-bit kernel; FEX's own mappings above once reached Tomb Raider, which kept them in a 4 GiB page bitset.
        # awk named FEX stands in for it: the loader knows FEX by its name and its first argument, here a file named
        # "1" (or "2") holding an ELF header, which awk reads as a program that prints every line.
        import shutil
        from native_helpers import ROOT
        base = ROOT / "tmp/pinguin-maps-test"
        shutil.rmtree(base, ignore_errors=True)
        try:
            base.mkdir(parents=True)
            shutil.copy(ROOT / "usr/bin/mawk", base / "FEX")
            for name, cls, machine in (("1", 1, 3), ("2", 2, 62)):
                elf = bytearray(64)
                elf[0:4] = b"\x7fELF"
                elf[4], elf[5], elf[18] = cls, 1, machine
                (base / name).write_bytes(bytes(elf))

            def maps(game):
                res = run_guest(["/tmp/pinguin-maps-test/FEX", game, "/proc/self/maps"], cwd="/tmp/pinguin-maps-test")
                self.assertEqual(res.returncode, 0, res.stderr)
                return [line for line in res.stdout.split(b"\n") if line[:12].strip(b"0123456789abcdef") == b""
                        and b"-" in line]

            above = lambda lines: [l for l in lines if int(l.split(b"-")[0], 16) >= 1 << 32]
            self.assertTrue(above(maps("2")))
            self.assertEqual(above(maps("1")), [])
        finally:
            shutil.rmtree(base, ignore_errors=True)

    def test_controller_readers_are_logged(self):
        # A program holding /dev/input/event0 turns the app's keyboard and mouse mapping off: the log names it, and
        # its close counts at once, not at the controller's next event.
        script = ("import os\n"
                  "fd = os.open('/dev/input/event0', os.O_RDONLY | os.O_NONBLOCK)\n"
                  "dup = os.dup(fd)\n"
                  "os.close(fd)\n"
                  "print('one left', flush=True)\n"
                  "os.close(dup)\n")
        res = run_guest(["/usr/bin/python3", "-c", script])
        err = res.stderr.decode(errors="replace")
        self.assertEqual(res.stdout, b"one left\n", err)
        self.assertRegex(err, r"gamepad: pid \d+ \(python3[^)]*\) opened /dev/input/event0; 1 reader\(s\)")
        self.assertRegex(err, r"gamepad: pid \d+ \(python3[^)]*\) closed /dev/input/event0; 0 reader\(s\) left")
        self.assertEqual(err.count("closed /dev/input/event0"), 1, err)

    def test_sched_getattr(self):
        # .NET reads each thread's scheduling attributes (sched_getattr, 275 on arm64).
        script = ("import ctypes, os, struct\n"
                  "libc = ctypes.CDLL(None, use_errno=True)\n"
                  "os.nice(3)\n"
                  "buf = ctypes.create_string_buffer(b'\\xff' * 64)\n"
                  "print(libc.syscall(275, 0, buf, 64, 0), struct.unpack('<IIQiI', buf.raw[:24]), buf.raw[24:64] == bytes(40))\n"
                  "print(libc.syscall(275, 0, buf, 40, 0), ctypes.get_errno())\n")
        res = run_guest(["/usr/bin/python3", "-c", script])
        self.assertEqual(res.stdout, b"0 (56, 0, 0, 3, 0) True\n-1 22\n", res.stderr)


class KillAllTests(unittest.TestCase):
    """pinguin_native_kill_all (SIGUSR1 to pinguin-linux) ends every guest process, including ones blocked in waits, so an app
    can stop a session and start another in the same process."""

    @classmethod
    def setUpClass(cls):
        build()

    def test_kill_all_ends_blocked_processes(self):
        import os, signal, subprocess, time
        from native_helpers import QEMU, ROOT, SYSROOT
        # A shell blocked reading its pipe while a child sleeps and another waits in a FIFO open.
        script = "sleep 600 & mkfifo /tmp/pinguin-kill-fifo 2>/dev/null; cat /tmp/pinguin-kill-fifo & read line; echo never"
        command = [QEMU, "-L", str(SYSROOT / "usr/aarch64-linux-gnu"), str(BUILD / "pinguin-linux"), "--root", str(ROOT),
                   "--", "/usr/bin/bash", "-c", script]
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            time.sleep(15)
            self.assertIsNone(process.poll(), "the session ended before the kill")
            started = time.monotonic()
            process.send_signal(signal.SIGUSR1)
            out, err = process.communicate(timeout=60)
        finally:
            if process.poll() is None:
                process.kill()
            (ROOT / "tmp/pinguin-kill-fifo").unlink(missing_ok=True)
        self.assertLess(time.monotonic() - started, 60)
        self.assertNotIn(b"never", out)
        self.assertEqual(process.returncode, 128 + 9, err.decode(errors="replace")[-2000:])


if __name__ == "__main__":
    unittest.main()
