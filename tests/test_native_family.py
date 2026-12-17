"""Processes forked without exec running side by side (core/family.c, PINGUIN_NATIVE_FAMILY=1)."""
import os
import re
import subprocess
import unittest

from native_helpers import BUILD, QEMU, ROOT, TempRoot, build, host_command, run_guest

FAMILY = {"PINGUIN_NATIVE_FAMILY": "1"}


def page_sizes():
    """Both page sizes when run on its own; in tests/matrix.py, which runs the suite once per mode, the mode's."""
    return {"pc": ("4096",), "phone": ("16384",)}.get(os.environ.get("PINGUIN_MATRIX_MODE"), ("4096", "16384"))


def install(name):
    target = ROOT / "opt/pinguin" / name
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes((BUILD / "selftest" / name).read_bytes())
    target.chmod(0o755)
    return "/opt/pinguin/" + name


class FamilyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_a_member_unmapping_memory_another_keeps_gives_nothing_back(self):
        # Under the floor (core/filemem.c), memory the guest gives back may come back in RAM for a new mapping. A
        # family member that unmaps a buffer its parent keeps, or gives one back in place, gives nothing back: counting
        # the pages of the live image there let its next mapping, and the memory given back, stay in RAM past the
        # limit. Phone mode, in a root of its own.
        temp = TempRoot()
        try:
            target = temp.path / "memrecycle"
            target.write_bytes((BUILD / "guest/memrecycle").read_bytes())
            target.chmod(0o755)
            env = {**FAMILY, "PINGUIN_NATIVE_FILE_MEMORY": "", "PINGUIN_NATIVE_MEMORY_LIMIT_MB": "768",
                   "PINGUIN_NATIVE_FILE_MEMORY_BELOW_MB": "256", "PINGUIN_NATIVE_PAGE_SIZE": "16384",
                   "PINGUIN_NATIVE_EMULATE_LOW4G": "1"}
            result = run_guest(["/memrecycle", "256", "family"], root=temp.path, host_env=env, timeout=300)
        finally:
            temp.cleanup()
        self.assertEqual(result.stdout, b"memrecycle: ok\n", result.stdout + result.stderr[-3000:])
        self.assertIn(b"go to a file while that lasts", result.stderr)

    def test_three_children_and_a_grandchild_answer_in_turn(self):
        # Each keeps its private memory, all see a shared page, timed waits end, a signal reaches a waiting child and
        # every end is reaped with its status.
        for page in page_sizes():
            with self.subTest(page=page):
                result = run_guest([install("famtest")], timeout=300, host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page})
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn(b"famtest ok", result.stdout)

    def test_opening_a_reservation_keeps_its_neighbours_protection(self):
        # A host page of 16 KiB holding a read-only range, a reservation and writable data: the parent opens the
        # reservation after a fork and writes there; the read-only range stays readable for both, and the child never
        # sees the parent's bytes.
        for page in page_sizes():
            with self.subTest(page=page):
                result = run_guest([install("famprot")], timeout=120,
                                   host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page})
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn(b"famprot ok", result.stdout)

    def test_later_forks_see_the_parents_memory_of_the_moment(self):
        # Each fork after the first reuses the views the last family left: writes, memory given back and memory mapped
        # again since must all reach the next child, and a child's writes stay its own.
        for page in page_sizes():
            with self.subTest(page=page):
                result = run_guest([install("famreuse")], timeout=300,
                                   host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page})
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn(b"famreuse ok", result.stdout)
                self.assertRegex(result.stderr, rb" [1-9][0-9]* MiB of earlier views reused")

    def test_a_circular_wait_on_a_pipe_ends_and_is_reaped(self):
        # A real circular wait, side by side: the child reads a pipe only its parent writes, the parent waits for the
        # child. Linux would wait for good; the engine's check for waits no thread can end breaks one of them with
        # EDEADLK, whichever it finds first. Either way both end: the child reaped by the parent, no thread left behind.
        code = (
            "import errno, os, time\n"
            "r, w = os.pipe()\n"
            "t0 = time.monotonic()\n"
            "pid = os.fork()\n"
            "if pid == 0:\n"
            "    os.close(w)\n"
            "    try:\n"
            "        os._exit(99 if os.read(r, 1) == b'' else 98)\n"
            "    except OSError as exc:\n"
            "        os._exit(42 if exc.errno == errno.EDEADLK else 100 + exc.errno)\n"
            "os.close(r)\n"
            "try:\n"
            "    _, st = os.waitpid(pid, 0)\n"
            "    side = 'child'\n"
            "except OSError as exc:\n"
            "    if exc.errno != errno.EDEADLK:\n"
            "        raise\n"
            "    side = 'parent'\n"
            "    os.close(w)\n"
            "    _, st = os.waitpid(pid, 0)\n"
            "print(side, os.waitstatus_to_exitcode(st), time.monotonic() - t0 < 10)\n"
        )
        for page in page_sizes():
            with self.subTest(page=page):
                result = run_guest(["/usr/bin/python3", "-c", code], timeout=60,
                                   host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page})
                self.assertEqual(result.returncode, 0, result.stderr)
                # The child broken: it ends with 42. The parent broken: it closes its end, the child reads the end of
                # the pipe.
                self.assertIn(result.stdout.strip(), (b"child 42 True", b"parent 99 True"), result.stderr)
                self.assertIn(b"waits and no guest thread can run", result.stderr)
                self.assertNotIn(b"threads holding the memory", result.stderr)
                self.assertNotIn(b"without holding its memory", result.stderr)

    def test_the_probe_checks_copies_moves_release_and_cost(self):
        # pinguin-linux --family-probe: the host primitives a family needs, on pages of the probe's own.
        for page in page_sizes():
            with self.subTest(page=page):
                engine = [*host_command(), str(BUILD / "pinguin-linux")]
                result = subprocess.run([*engine, "--family-probe"], capture_output=True, timeout=300,
                                        env={**os.environ, "PINGUIN_NATIVE_PAGE_SIZE": page})
                self.assertEqual(result.returncode, 0, result.stderr)
                for line in (b"anonymous copies: ok", b"copies of shared file memory: ok",
                             b"copies of private file memory: ok", b"moves: ok", b"release: ok", b"cost: 120 regions",
                             b"compressed or swapped pages: not observed", b"family probe: passed"):
                    self.assertIn(line, result.stderr)
        # The release check counts the whole process: memory another thread writes meanwhile (the app starting)
        # must not fail it. An iPhone's probe once failed on 1056 KiB so left over, which kept the family off.
        noisy = subprocess.run([*engine, "--family-probe"], capture_output=True, timeout=300,
                               env={**os.environ, "PINGUIN_NATIVE_PAGE_SIZE": page_sizes()[-1],
                                    "PINGUIN_NATIVE_FAMILY_PROBE_NOISE": "3072"})
        self.assertEqual(noisy.returncode, 0, noisy.stderr)
        self.assertIn(b"release: ok", noisy.stderr)
        self.assertIn(b"(second try: the first left", noisy.stderr)
        self.assertIn(b"family probe: passed", noisy.stderr)

    def test_the_probe_exchanges_fex_code_memory_where_it_is_written(self):
        # At the start of a program, with FEX's code memory set aside by the layer, as one view (the PC) and as two
        # (iOS: run from a view never writable, written through another).
        for name, dual in (("one view", {}), ("two views", {"PINGUIN_NATIVE_JIT_DUAL": "1"})):
            with self.subTest(layout=name):
                pool = {"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272", **dual}
                result = run_guest(["/usr/bin/true"], timeout=300,
                                   host_env={"PINGUIN_NATIVE_PAGE_SIZE": page_sizes()[-1],
                                             "PINGUIN_NATIVE_FAMILY_PROBE": "1", **pool})
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(b"FEX code memory: ok", result.stderr)
                self.assertIn(b"family probe: passed", result.stderr)
                if dual:
                    self.assertNotIn(b"(+0 bytes from where it runs)", result.stderr)

    def test_the_host_reads_a_members_counters_wherever_its_memory_is(self):
        # The host reads FEX's compiler counters of every process of a session (pinguin_native_session_activity, the
        # compiler report), from threads of its own. A family member's counters may be in its view aside while
        # another member's memory is in place: read there, they gave the other's bytes, or faulted where the other has
        # nothing (an iPhone, build 330: Tomb Raider's zygote forked a renderer that ended at once). famstats' child
        # holds 4242 in counters its parent holds 1111 at and its own children 9999 at.
        for page in page_sizes():
            with self.subTest(page=page):
                result = run_guest([install("famstats")], timeout=300,
                                   host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page,
                                             "PINGUIN_TEST_SESSION_ACTIVITY": "1"})
                said = result.stdout + result.stderr
                if QEMU and b"QEMU internal SIGSEGV" in said:
                    # qemu-user's own code faults here (at 0x20), in 2 to 4 runs of 6 on the PC, never on the matrix's
                    # AArch64 runners: none in 27 runs, both modes. A limit of qemu, not of the layer.
                    self.skipTest("qemu-user faulted in its own code (QEMU internal SIGSEGV)")
                self.assertEqual(result.returncode, 0, said[-3000:])
                self.assertIn(b"famstats ok", result.stdout, said[-3000:])
                line = re.search(rb"session activity read (\d+) times; FEX blocks((?: \d+ x \d+)*)", result.stderr)
                self.assertTrue(line, said[-3000:])
                values = {int(v): int(n) for v, n in re.findall(rb"(\d+) x (\d+)", line[2])}
                self.assertGreater(int(line[1]), 100, line[0])
                self.assertIn(4242, values, line[0])
                self.assertLessEqual(set(values), {0, 4242}, line[0])

    def test_late_renderers_get_their_share_of_code_memory(self):
        # As in Garry's Mod on an iPhone (a pool of 272 MiB): the game holds 64 MiB, two idle forks come, then a renderer
        # that needs 64 MiB, the game grows to 128, and two renderers come that need 12 MiB each. The first renderer
        # kept 64 MiB and more, and FEX replaced the late renderers' buffers of 4 to 12 MiB every 0.3 to 1 s. Each fork
        # now starts at 4 MiB and holds its share, by how many forks there are, again at every buffer it takes; its
        # lines say so.
        pool = {"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"}
        for page in page_sizes():
            with self.subTest(page=page):
                result = run_guest([install("famrender")], timeout=300,
                                   host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page, **pool})
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr[-3000:])
                self.assertIn(b"famrender ok", result.stdout, result.stdout)
                self.assertRegex(result.stderr, rb"a fork: up to \d+ MiB, \d+ forks sharing \d+ MiB")

    def test_code_memory_a_child_still_runs_is_given_to_no_other_process(self):
        # The parent gives back FEX code memory its fork child still runs from its own copy, then starts a program
        # (fork and exec) that takes code memory and runs its own code there while the parent and the child take
        # turns. Given the child's memory, it ran the family's code (Garry's Mod's renderers on an iPad).
        for name, dual in (("one view", {}), ("two views", {"PINGUIN_NATIVE_JIT_DUAL": "1"})):
            for page in page_sizes():
                with self.subTest(layout=name, page=page):
                    pool = {"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272", **dual}
                    result = run_guest([install("famcode")], timeout=300,
                                       host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page, **pool})
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn(b"famcode ok", result.stdout)
                    self.assertIn(b"which pid", result.stderr)  # the child kept it
                    self.assertIn(b"ran its own code every time", result.stdout)

    def test_a_forked_child_gives_way_in_a_short_pool_of_code_memory(self):
        # A program and a child it forked without exec share FEX's code memory, as Garry's Mod and its Awesomium
        # renderers do (a pool of 128 MiB here). The child's first buffer is 4 MiB and leaves the program's room to grow
        # in place; alone, the child gets a buffer past 32 MiB while the program can still double, not once the program
        # needs the room, and one of its share then. On an iPhone the renderer took 128 MiB and the game, unable to
        # double its buffer, ran at 1.5 frames a second.
        pool = {"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "128"}
        for page in page_sizes():
            with self.subTest(page=page):
                result = run_guest([install("fampool")], timeout=300,
                                   host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page, **pool})
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn(b"fampool ok", result.stdout)
                self.assertIn(b"forked without exec, held to 4 MiB", result.stderr)

    def test_the_probe_runs_only_when_asked_and_its_failure_keeps_reply_turns(self):
        # Nothing unless asked; asked, it reports at the start of the first program. Required (as Darwin always does)
        # and failed, no family forms: the forks run in reply turns as before, and the program still works.
        install("famreuse")
        page = page_sizes()[-1]
        quiet = run_guest(["/opt/pinguin/famreuse"], timeout=300, host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page})
        self.assertEqual(quiet.returncode, 0, quiet.stderr)
        self.assertNotIn(b"family probe", quiet.stderr)
        required = run_guest(["/opt/pinguin/famreuse"], timeout=300,
                             host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page,
                                       "PINGUIN_NATIVE_FAMILY_PROBE": "require"})
        self.assertEqual(required.returncode, 0, required.stderr)
        self.assertIn(b"family probe: passed", required.stderr)
        self.assertIn(b"alone again after", required.stderr)
        failed = run_guest(["/opt/pinguin/famreuse"], timeout=300,
                           host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page, "PINGUIN_NATIVE_FAMILY_PROBE": "fail"})
        self.assertEqual(failed.returncode, 0, failed.stderr)
        self.assertIn(b"famreuse ok", failed.stdout)
        self.assertIn(b"family probe: failed (PINGUIN_NATIVE_FAMILY_PROBE=fail)", failed.stderr)
        self.assertNotIn(b"alone again after", failed.stderr)

    def test_a_zygote_keeps_two_renderers_answering(self):
        # Garry's Mod's browser chain: the first renderer still answers once the second runs, and both end cleanly.
        code = (BUILD.parent.parent / "tests/fixtures/chain.py").read_text()
        install("chain-zygote")
        for page in page_sizes():
            for stop in ("0", "1"):
                with self.subTest(page=page, stop=stop):
                    result = run_guest(["/usr/bin/python3", "-c", code], timeout=300,
                                       env=["CHAIN_RENDERERS=2", "CHAIN_WINDOW=1", "CHAIN_STOP=" + stop,
                                            "CHAIN_ZYGOTE=/opt/pinguin/chain-zygote"],
                                       host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page})
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn(b"chain ok", result.stdout)


if __name__ == "__main__":
    unittest.main()
