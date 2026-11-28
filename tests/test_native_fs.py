import os
import unittest

from native_helpers import BUILD, ROOT, TempRoot, build, run_guest


class FilesystemTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_ls_root(self):
        result = run_guest(["/usr/bin/ls", "/"])
        self.assertEqual(result.returncode, 0, result.stderr)
        names = result.stdout.decode().split()
        self.assertIn("bin", names)
        self.assertIn("usr", names)

    def test_cat_os_release(self):
        result = run_guest(["/usr/bin/cat", "/etc/os-release"])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b"Ubuntu", result.stdout)

    def test_file_ops(self):
        for argv in (["/usr/bin/rm", "-rf", "/tmp/t"], ["/usr/bin/mkdir", "/tmp/t"], ["/usr/bin/touch", "/tmp/t/a"],
                     ["/usr/bin/mv", "/tmp/t/a", "/tmp/t/b"]):
            result = run_guest(argv)
            self.assertEqual(result.returncode, 0, (argv, result.stderr))
        listing = run_guest(["/usr/bin/ls", "/tmp/t"])
        self.assertEqual(listing.stdout, b"b\n", listing.stderr)
        self.assertEqual(run_guest(["/usr/bin/rm", "-r", "/tmp/t"]).returncode, 0)
        self.assertFalse((ROOT / "tmp/t").exists())

    def test_symlink_escape(self):
        root = TempRoot()
        try:
            lsdir = root.path / "lsdir"
            lsdir.write_bytes((BUILD / "guest/lsdir").read_bytes())
            lsdir.chmod(0o755)
            (root.path / "etc").mkdir()
            (root.path / "etc/inside-guest").write_text("x")
            os.symlink("/../../../../etc", root.path / "evil")
            result = run_guest(["/lsdir", "/evil"], root=root.path)
        finally:
            root.cleanup()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, b"inside-guest\n")

    def test_readlink_proc_exe(self):
        # Like Linux, /proc/self/exe names the executed file with symlinks resolved.
        expected = "/" + os.path.relpath(os.path.realpath(ROOT / "usr/bin/readlink"), os.path.realpath(ROOT))
        result = run_guest(["/usr/bin/readlink", "/proc/self/exe"])
        self.assertEqual(result.stdout, expected.encode() + b"\n", result.stderr)

    def test_proc_directories_list(self):
        script = ("import os, threading, time\n"
                  "ev = threading.Event()\n"
                  "t = threading.Thread(target=ev.wait); t.start()\n"
                  "pids = [n for n in os.listdir('/proc') if n.isdigit()]\n"
                  "print('self listed', str(os.getpid()) in pids)\n"
                  "fd = os.open('/etc/os-release', os.O_RDONLY)\n"
                  "print('fd listed', str(fd) in os.listdir('/proc/self/fd'))\n"
                  "print('tasks', len(os.listdir('/proc/self/task')) >= 2)\n"
                  "print('is dir', os.path.isdir('/proc/self/task'))\n"
                  "print('nlink', os.stat('/proc/self/task').st_nlink == 2 + len(os.listdir('/proc/self/task')))\n"
                  "ev.set(); t.join()\n")
        result = run_guest(["/usr/bin/python3", "-c", script])
        self.assertEqual(result.stdout, b"self listed True\nfd listed True\ntasks True\nis dir True\nnlink True\n", result.stderr)

    def test_reopen_proc_fd_read_only(self):
        # Chromium makes read-only shared memory by reopening /proc/self/fd/N with O_RDONLY.
        script = ("import fcntl, os\n"
                  "fd = os.memfd_create('region')\n"
                  "os.ftruncate(fd, 4096)\n"
                  "os.write(fd, b'shared')\n"
                  "ro = os.open(f'/proc/self/fd/{fd}', os.O_RDONLY)\n"
                  "print(fcntl.fcntl(fd, fcntl.F_GETFL) & 3, fcntl.fcntl(ro, fcntl.F_GETFL) & 3)\n"
                  "print(os.pread(ro, 6, 0).decode())\n")
        result = run_guest(["/usr/bin/python3", "-c", script])
        self.assertEqual(result.stdout, b"2 0\nshared\n", result.stderr)

    def test_relative_paths_and_cwd(self):
        result = run_guest(["/usr/bin/ls", "aarch64-linux-gnu/libc.so.6"], cwd="/usr/lib")
        self.assertEqual(result.stdout, b"aarch64-linux-gnu/libc.so.6\n", result.stderr)


if __name__ == "__main__":
    unittest.main()
