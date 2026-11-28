import time
import unittest

from native_helpers import bash, build


class BashTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def check(self, script, expected, returncode=0, timeout=300):
        result = bash(script, timeout=timeout)
        self.assertEqual(result.stdout, expected, result.stderr)
        self.assertEqual(result.returncode, returncode, result.stderr)
        return result

    def test_echo_arith(self):
        self.check("echo $((6*7))", b"42\n")

    def test_pipeline(self):
        self.check("ls / | grep -c usr", b"1\n")

    def test_command_substitution(self):
        self.check('x=$(echo hi); echo "<$x>"', b"<hi>\n")

    def test_subshell_exit(self):
        self.check("(exit 3); echo $?", b"3\n")

    def test_script_loop(self):
        self.check('for i in 1 2 3; do printf "%s," $i; done', b"1,2,3,")

    def test_python_from_bash(self):
        self.check('python3 -c "print(1+1)" | cat', b"2\n")

    def test_exit_status(self):
        self.check("false; echo $?; exit 4", b"1\n", returncode=4)

    def test_fifo_between_processes(self):
        self.check("rm -f /tmp/f; mkfifo /tmp/f; (cat /tmp/f) & echo hi > /tmp/f; wait; rm /tmp/f", b"hi\n")

    def test_fork_deadlock_reported(self):
        # The background group is a forked bash that never execs, so its parent stays frozen and cannot write.
        started = time.monotonic()
        script = 'rm -f /tmp/g; mkfifo /tmp/g; { read line < /tmp/g; echo "$line"; } & echo hi > /tmp/g; wait; rm -f /tmp/g'
        result = bash(script, timeout=60)
        self.assertLess(time.monotonic() - started, 30)
        self.assertIn(b"MD NATIVE fork deadlock", result.stderr)


if __name__ == "__main__":
    unittest.main()
