import os
import shutil
import tempfile
import unittest
from pathlib import Path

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

    def test_realpath_walks_proc_links(self):
        # glibc's realpath reads every component as a link: /proc/self must name the process, and a /proc directory
        # that is not a link must fail with EINVAL, not ENOENT (a Unity player resolves /proc/self/exe so).
        script = """
import ctypes, errno, os, stat
libc = ctypes.CDLL(None, use_errno=True)
libc.realpath.restype = ctypes.c_char_p
libc.realpath.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
def real(path):
    r = libc.realpath(path.encode(), ctypes.create_string_buffer(4096))
    return r.decode() if r else -ctypes.get_errno()
def link(path):
    try:
        return os.readlink(path)
    except OSError as error:
        return -error.errno
pid = os.getpid()
exe = os.path.realpath(os.readlink('/proc/self/exe'))
fd = os.open('/etc/passwd', os.O_RDONLY)
got = [link('/proc/self'), link('/proc/thread-self'), link('/proc'), link(f'/proc/{pid}'), link(f'/proc/{pid}/fd'),
       link('/proc/cpuinfo'), link('/proc/999999'), link('/proc/self/nothing'),
       real('/proc/self/exe'), real(f'/proc/{pid}/exe'), real('/proc/thread-self/exe'), real(f'/proc/self/fd/{fd}'),
       real('/proc/self/nothing'), stat.S_ISLNK(os.lstat('/proc/self').st_mode), stat.S_ISDIR(os.stat('/proc/self').st_mode)]
EINVAL, ENOENT = -errno.EINVAL, -errno.ENOENT
want = [str(pid), str(pid), EINVAL, EINVAL, EINVAL, EINVAL, ENOENT, ENOENT, exe, exe, exe, '/etc/passwd', ENOENT, True, True]
assert got == want, (got, want)
print('ok')
"""
        result = run_guest(["/usr/bin/python3", "-c", script])
        self.assertEqual(result.stdout, b"ok\n", result.stderr)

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

    def test_an_open_proc_directory_stats_as_its_path_does(self):
        # Chromium's sandbox counts its threads with fstat on an open /proc/self/task ("Check failed: 3UL <=
        # task_stat.st_nlink (3 vs. 1)", Tomb Raider's launcher): the descriptor said 1 link where the path said 2 plus
        # one per thread.
        script = ("import os, threading\n"
                  "ev = threading.Event()\n"
                  "t = threading.Thread(target=ev.wait); t.start()\n"
                  "threads = len(os.listdir('/proc/self/task'))\n"
                  "for path in ('/proc/self/task', '/proc/self', '/proc/self/fd'):\n"
                  "    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)\n"
                  "    a, b = os.fstat(fd), os.stat(path)\n"
                  "    os.close(fd)\n"
                  "    print(path, oct(a.st_mode), a.st_nlink, a.st_mode == b.st_mode and a.st_nlink == b.st_nlink)\n"
                  "print('threads', threads, os.stat('/proc/self/task').st_nlink == 2 + threads)\n"
                  "ev.set(); t.join()\n")
        result = run_guest(["/usr/bin/python3", "-c", script])
        lines = result.stdout.decode().splitlines()
        self.assertEqual(len(lines), 4, result.stdout + result.stderr)
        self.assertTrue(all(line.endswith("True") for line in lines), result.stdout)
        self.assertTrue(lines[0].startswith("/proc/self/task 0o40555 4 "), result.stdout)

    def test_sys_cpu_lists_every_core(self):
        # FEX counts /sys/devices/system/cpu/cpuN to tell x86 programs how many cores there are.
        cores = min(os.cpu_count(), 64)
        script = ("import os\n"
                  "d = '/sys/devices/system/cpu'\n"
                  "print(open(d + '/online').read().strip())\n"
                  "print(sorted(n for n in os.listdir(d) if n.startswith('cpu')) == "
                  "sorted(f'cpu{i}' for i in range(os.cpu_count())))\n"
                  "last = f'{d}/cpu{os.cpu_count() - 1}'\n"
                  "print(os.path.isdir(last), os.path.exists(f'{d}/cpu{os.cpu_count()}'), os.path.exists(d + '/cpu00'))\n"
                  "print(open(last + '/topology/core_id').read().strip(), "
                  "open(last + '/topology/thread_siblings_list').read().strip())\n"
                  "print(os.cpu_count())\n")
        result = run_guest(["/usr/bin/python3", "-c", script])
        online = "0" if cores == 1 else f"0-{cores - 1}"
        expected = f"{online}\nTrue\nTrue False False\n{cores - 1} {cores - 1}\n{cores}\n".encode()
        self.assertEqual(result.stdout, expected, result.stderr)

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

    def test_openat2_in_root(self):
        # FEX opens every file of its x86 root this way: absolute links and ".." stay inside the given directory.
        base = ROOT / "tmp/openat2"
        shutil.rmtree(base, ignore_errors=True)
        (base / "root/etc").mkdir(parents=True)
        (base / "root/lib").mkdir()
        (base / "root/etc/name").write_text("inside")
        (base / "root/name").write_text("clamped")
        (base / "name").write_text("outside")
        os.symlink("/etc/name", base / "root/lib/absolute")
        os.symlink("../../name", base / "root/lib/up")
        script = """
import ctypes, os, struct
libc = ctypes.CDLL(None, use_errno=True)
def openat2(d, path, resolve):
    how = ctypes.create_string_buffer(struct.pack('QQQ', 0, 0, resolve))
    fd = libc.syscall(437, d, path.encode(), how, 24)
    return 'errno %d' % ctypes.get_errno() if fd < 0 else os.read(fd, 64).decode()
d = os.open('/tmp/openat2/root', os.O_PATH | os.O_DIRECTORY)
for path in ('etc/name', '/etc/name', 'lib/absolute', 'lib/up', '../../name', 'lib/missing'):
    print(path, openat2(d, path, 0x10))
print('plain', openat2(d, 'lib/up', 0))
print('beneath', openat2(d, 'etc/name', 0x08))
"""
        try:
            result = run_guest(["/usr/bin/python3", "-c", script], timeout=300)
        finally:
            shutil.rmtree(base, ignore_errors=True)
        self.assertEqual(result.stdout.decode().splitlines(),
                         ["etc/name inside", "/etc/name inside", "lib/absolute inside", "lib/up clamped",
                          "../../name clamped", "lib/missing errno 2", "plain outside", "beneath errno 38"],
                         result.stderr)

    def test_exec_proc_self_exe(self):
        # FEX starts every new x86 program by executing itself again as /proc/self/exe.
        result = run_guest(["/usr/bin/bash", "-c", 'exec /proc/self/exe -c "echo again"'])
        self.assertEqual(result.stdout, b"again\n", result.stderr)

    def test_exec_with_missing_interpreter_rolls_back_mappings(self):
        # A PIE maps its main image before the loader tries to open PT_INTERP.
        interpreter = b"/lib/ld-linux-aarch64.so.1\0"
        binary = (ROOT / "usr/bin/bash").read_bytes()
        self.assertIn(interpreter, binary)
        script = """
import errno, mmap, os, sys
memory = mmap.mmap(-1, 4096)
memory[:4] = b'kept'
image = os.readlink('/proc/self/exe')
for _ in range(8):
    try:
        os.execv(sys.argv[1], [sys.argv[1]])
    except OSError as error:
        assert error.errno == errno.ENOENT, error
    assert memory[:4] == b'kept'
    assert os.readlink('/proc/self/exe') == image
print('exec rolled back')
"""
        with tempfile.TemporaryDirectory(prefix="pinguin-bad-exec-", dir=ROOT / "tmp") as directory:
            target = Path(directory) / "missing-interpreter"
            target.write_bytes(binary.replace(interpreter, interpreter.replace(b"ld-linux", b"xx-linux"), 1))
            target.chmod(0o755)
            guest_path = "/" + target.relative_to(ROOT).as_posix()
            result = run_guest(["/usr/bin/python3", "-c", script, guest_path], host_env={"PINGUIN_NATIVE_STATS": "1"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, b"exec rolled back\n", result.stderr)
        self.assertIn(b"mapped_mib=0 ", result.stderr)

    def test_execute_permission_comes_from_the_mode(self):
        # iOS refuses to say a file in the app's data may be executed: the layer answers from the mode, as Linux does.
        script = ("cd /tmp; rm -rf xok; mkdir xok; cd xok; touch plain run; chmod 755 run; [ -x run ] && echo run; "
                  "[ -x plain ] || echo not-plain; [ -x . ] && echo directory; [ -r plain ] && echo read; cd /; rm -rf /tmp/xok")
        result = run_guest(["/usr/bin/bash", "-c", script])
        self.assertEqual(result.stdout, b"run\nnot-plain\ndirectory\nread\n", result.stderr)

    def test_status_follows_changes(self):
        # Lookups are answered from memory once made: each change, by this process or another, must show at once.
        script = ("cd /tmp; rm -rf sc; mkdir sc; cd sc; [ -e a ] || echo no-a; echo hello > a; [ -e a ] && echo a; "
                  "stat -c %s a; echo more >> a; stat -c %s a; truncate -s 2 a; stat -c %s a; mv a b; "
                  "[ -e a ] || echo moved; [ -e b ] && echo b; [ -d d ] || echo no-d; mkdir d; [ -d d ] && echo d; "
                  "touch d/f; ln -s d l; [ -e l/f ] && echo through-link; stat -c %a b; chmod 600 b; stat -c %a b; "
                  "rm b; [ -e b ] || echo removed; cd /; rm -rf /tmp/sc")
        result = run_guest(["/usr/bin/bash", "-c", script])
        self.assertEqual(result.stdout, b"no-a\na\n6\n11\n2\nmoved\nb\nno-d\nd\nthrough-link\n644\n600\nremoved\n",
                         result.stderr)

    def test_relative_paths_and_cwd(self):
        result = run_guest(["/usr/bin/ls", "aarch64-linux-gnu/libc.so.6"], cwd="/usr/lib")
        self.assertEqual(result.stdout, b"aarch64-linux-gnu/libc.so.6\n", result.stderr)

    def test_dot_dot_from_a_cwd_reached_through_a_link(self):
        # ".." leading a relative path leaves the cwd's resolved directory, as Linux does, also when the cwd was given
        # through a link (core/vfs.c join_lexically; core/native.c resolves the starting cwd). A ".." after a link in
        # the path itself still leaves the link's target.
        top = ROOT / "tmp/dotdot"
        shutil.rmtree(top, ignore_errors=True)
        (top / "real/sub").mkdir(parents=True)
        (top / "other/inner").mkdir(parents=True)
        (top / "real/marker").write_text("real\n")
        (top / "other/marker").write_text("other\n")
        (top / "link").symlink_to("real/sub")
        (top / "real/sub/jump").symlink_to("../../other/inner")
        try:
            script = ("cat ../marker; cat ../../../dotdot/real/marker; cat jump/../marker; "
                      "test -e ../../nowhere/x || echo missing; /usr/bin/pwd -P; "
                      # absolute paths with ".." after their own components: a directory, a link, a link in a link
                      "cat /tmp/dotdot/real/sub/../marker; cat /tmp/dotdot/link/../marker; "
                      "cat /tmp/dotdot/real/sub/jump/../marker; cat /tmp/dotdot/real/sub/../sub/../marker; "
                      "test -e /tmp/dotdot/real/nowhere/../marker || echo missing")
            result = run_guest(["/usr/bin/bash", "-c", script], cwd="/tmp/dotdot/link")
            self.assertEqual(result.stdout, b"real\nreal\nother\nmissing\n/tmp/dotdot/real/sub\n"
                                            b"real\nreal\nother\nreal\nmissing\n", result.stderr)
        finally:
            shutil.rmtree(top, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()
