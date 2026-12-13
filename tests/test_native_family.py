"""Processes forked without exec running side by side (core/family.c, PINGUIN_NATIVE_FAMILY=1)."""
import unittest

from native_helpers import BUILD, ROOT, build, run_guest

FAMILY = {"PINGUIN_NATIVE_FAMILY": "1"}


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

    def test_three_children_and_a_grandchild_answer_in_turn(self):
        # Each keeps its private memory, all see a shared page, timed waits end, a signal reaches a waiting child and
        # every end is reaped with its status.
        for page in ("4096", "16384"):
            with self.subTest(page=page):
                result = run_guest([install("famtest")], timeout=300, host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page})
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn(b"famtest ok", result.stdout)

    def test_opening_a_reservation_keeps_its_neighbours_protection(self):
        # A host page of 16 KiB holding a read-only range, a reservation and writable data: the parent opens the
        # reservation after a fork; the read-only range stays readable for both, the reservation closed in the child.
        result = run_guest([install("famprot")], timeout=120, host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": "16384"})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(b"famprot ok", result.stdout)

    def test_later_forks_see_the_parents_memory_of_the_moment(self):
        # Each fork after the first reuses the views the last family left: writes, memory given back and memory mapped
        # again since must all reach the next child, and a child's writes stay its own.
        for page in ("4096", "16384"):
            with self.subTest(page=page):
                result = run_guest([install("famreuse")], timeout=300,
                                   host_env={**FAMILY, "PINGUIN_NATIVE_PAGE_SIZE": page})
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn(b"famreuse ok", result.stdout)
                self.assertRegex(result.stderr, rb" [1-9][0-9]* MiB of earlier views reused")

    def test_a_zygote_keeps_two_renderers_answering(self):
        # Garry's Mod's browser chain: the first renderer still answers once the second runs, and both end cleanly.
        code = (BUILD.parent.parent / "tests/fixtures/chain.py").read_text()
        install("chain-zygote")
        for page in ("4096", "16384"):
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
