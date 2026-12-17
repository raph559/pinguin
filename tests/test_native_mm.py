import os
import unittest

from native_helpers import BUILD, ROOT, TempRoot, build, run_guest


class MemoryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_python_sum(self):
        result = run_guest(["/usr/bin/python3", "-c", "print(sum(range(10**6)))"], timeout=600)
        self.assertEqual(result.stdout, b"499999500000\n", result.stderr)

    def test_writes_beside_a_tracked_page_are_reported_as_writes_to_it(self):
        target = ROOT / "opt/pinguin/subpage"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "selftest/subpage").read_bytes())
        target.chmod(0o755)
        # The reported write is the fallback for a store that cannot be made in place (core/storeemu.c), which
        # since build 118 does plain stores beside tracked pages without a fault: it is turned off here.
        result = run_guest(["/opt/pinguin/subpage"], timeout=600,
                           host_env={"PINGUIN_NATIVE_PAGE_SIZE": "16384", "PINGUIN_NATIVE_SUBPAGE_FAULTS": "1",
                                     "PINGUIN_NATIVE_NO_STORE_IN_PLACE": "1"})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.count(b": yes"), 3, result.stdout)

    def test_a_run_of_stores_beside_a_tracked_page_goes_to_its_owner(self):
        # Stores beside tracked pages are done in place, each through a host fault; a long run of them (Mono writing
        # a compiled method a byte at a time) is reported to the tracked pages instead, which release them.
        target = ROOT / "opt/pinguin/subpage"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "selftest/subpage").read_bytes())
        target.chmod(0o755)
        result = run_guest(["/opt/pinguin/subpage", "burst"], timeout=600,
                           host_env={"PINGUIN_NATIVE_PAGE_SIZE": "16384", "PINGUIN_NATIVE_SUBPAGE_FAULTS": "1"})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.count(b": yes"), 2, result.stdout)

    def test_pages_given_back_beside_live_ones_leave_them_whole(self):
        # Tomb Raider uploaded DXT1 textures all zero on the iPhone (build 372), where a 16 KiB host page holds four
        # 4 KiB guest pages. selftest/pagekeep gives back pages inside host pages others still use (munmap,
        # MADV_DONTNEED, a fixed mapping, mremap, mprotect), in memory kept anonymous and kept in a file, and checks
        # every page left, again once the layer punched out what was given back. It then asks the layer
        # (PINGUIN_SYS_ZEROS) about a page it gave back with MADV_DONTNEED: the layer names that give-back.
        target = ROOT / "opt/pinguin/pagekeep"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "selftest/pagekeep").read_bytes())
        target.chmod(0o755)
        for memory in ("0", "always"):
            with self.subTest(file_memory=memory):
                result = run_guest(["/opt/pinguin/pagekeep"], timeout=600,
                                   host_env={"PINGUIN_NATIVE_PAGE_SIZE": "16384", "PINGUIN_NATIVE_FILE_MEMORY": memory})
                said = (result.stdout + result.stderr).decode(errors="replace")
                print("\n" + "\n".join(line for line in said.splitlines()
                                        if "pagekeep" in line or "read zeros" in line))
                self.assertEqual(result.returncode, 0, said[-3000:])
                self.assertEqual(result.stdout.count(b": yes"), 5, said[-3000:])
                self.assertIn("pagekeep: done: correct", said, said[-3000:])
                self.assertRegex(said, r"read zeros at 0x[0-9a-f]+ .*4096 bytes, for a 64x64 level 0 upload, in a "
                                       r"private anonymous mapping .*given back there: .*madvise of .*, since it was "
                                       r"mapped [\d.]+ s ago", said[-3000:])

    def test_a_shared_read_mapping_at_a_small_page_offset(self):
        # Java maps the end of a .jar shared and read-only at a 4 KiB offset; iOS has 16 KiB pages.
        code = ("import mmap; data = bytes(i % 251 for i in range(100000)); open('/tmp/pinguin-map', 'wb').write(data); "
                "f = open('/tmp/pinguin-map', 'rb'); "
                "m = mmap.mmap(f.fileno(), 20000, flags=mmap.MAP_SHARED, prot=mmap.PROT_READ, offset=4096); "
                "print(m[:20000] == data[4096:24096])")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=600, host_env={"PINGUIN_NATIVE_PAGE_SIZE": "16384"})
        self.assertEqual(result.stdout, b"True\n", result.stderr)

    def test_a_shared_write_mapping_at_a_small_page_offset(self):
        # .NET's W^X double mapping: a memfd of 2 TiB, code mapped from it executable, and written through a second,
        # writable mapping of the same pages at a 4 KiB offset; also a fixed PROT_NONE shared mapping at an incongruent
        # 4 KiB offset must fail with EINVAL instead of silently detaching into a private copy.
        code = ("import ctypes, errno, mmap, os\n"
                "libc = ctypes.CDLL(None, use_errno=True)\n"
                "libc.mmap.restype = ctypes.c_void_p\n"
                "libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]\n"
                "libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]\n"
                "libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]\n"
                "fd = os.memfd_create('doublemapper'); os.ftruncate(fd, 2 << 40)\n"
                "rx = mmap.mmap(fd, 65536, flags=mmap.MAP_SHARED, prot=mmap.PROT_READ | mmap.PROT_EXEC)\n"
                "seen = []\n"
                "for off, size in ((12288, 8192), (4096, 4096), (61440, 4096), (20480, 28672)):\n"
                "    rw = mmap.mmap(fd, size, flags=mmap.MAP_SHARED, prot=mmap.PROT_READ | mmap.PROT_WRITE, offset=off)\n"
                "    data = bytes((off // 4096 + i) % 251 for i in range(size))\n"
                "    rw[:] = data\n"
                "    seen.append(rx[off:off + size] == data and os.pread(fd, size, off) == data)\n"
                "    rw.close()\n"
                "arena = libc.mmap(None, 131072, 0, 0x22, -1, 0)\n"
                "bad = libc.mmap(arena, 65536, 0, 0x11, fd, 73728)\n"
                "seen.append(bad == (1 << 64) - 1 and ctypes.get_errno() == errno.EINVAL)\n"
                "rx2 = libc.mmap(None, 65536, 0, 0x01, fd, 73728)\n"
                "seen.append(rx2 != (1 << 64) - 1 and libc.mprotect(rx2, 65536, 5) == 0)\n"
                "rw2 = mmap.mmap(fd, 4096, flags=mmap.MAP_SHARED, prot=mmap.PROT_READ | mmap.PROT_WRITE, offset=77824)\n"
                "rw2[:8] = b'CORECLR!'\n"
                "seen.append(ctypes.string_at(rx2 + 4096, 8) == b'CORECLR!')\n"
                "rw2.close(); libc.munmap(rx2, 65536); libc.munmap(arena, 131072)\n"
                "print(all(seen), seen)")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=600, host_env={"PINGUIN_NATIVE_PAGE_SIZE": "16384"})
        self.assertEqual(result.stdout, b"True [True, True, True, True, True, True, True]\n", result.stderr)

    def test_large_alloc(self):
        result = run_guest(["/usr/bin/python3", "-c", "b=bytearray(256*1024*1024); print(len(b))"], timeout=600)
        self.assertEqual(result.stdout, b"268435456\n", result.stderr)

    @unittest.skipIf(os.environ.get("PINGUIN_NATIVE_PAGE_SIZE"), "a simulated page size keeps the host's placement")
    def test_large_reservation_is_aligned_to_its_size(self):
        # Chromium's allocator needs its pools aligned to their size and otherwise reserves twice the size to trim.
        code = ("import ctypes; l = ctypes.CDLL(None); l.mmap.restype = ctypes.c_void_p; "
                "l.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]; "
                "print([l.mmap(None, n << 30, 0, 0x22, -1, 0) % (n << 30) for n in (4, 8, 32)])")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=600)
        self.assertEqual(result.stdout, b"[0, 0, 0]\n", result.stderr)

    def test_guest_ram_reports_use_the_host_budget(self):
        code = (
            "import ctypes\n"
            "libc = ctypes.CDLL(None)\n"
            "stats = (ctypes.c_uint64 * 16)()\n"
            "assert libc.sysinfo(ctypes.byref(stats)) == 0\n"
            "with open('/proc/meminfo') as file:\n"
            "    mem = {key: int(value.split()[0]) * 1024 for key, value in (line.split(':') for line in file)}\n"
            "assert stats[4] // 1024 * 1024 == mem['MemTotal'] > mem['MemAvailable']\n"
            "assert stats[5] == mem['MemFree'] == mem['MemAvailable']\n"
            "print(mem['MemAvailable'] >> 20)\n"
        )
        for limit in ("512", "768"):
            result = run_guest(["/usr/bin/python3", "-c", code], host_env={"PINGUIN_NATIVE_MEMORY_MB": limit})
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.strip(), limit.encode(), result.stderr)

    @unittest.skipIf(os.environ.get("PINGUIN_NATIVE_PAGE_SIZE"), "a simulated page size keeps the host's placement")
    def test_large_reservation_preserves_the_hint_alignment_offset(self):
        code = (
            "import ctypes\n"
            "mmap = ctypes.CDLL(None).mmap\n"
            "mmap.restype = ctypes.c_void_p\n"
            "mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]\n"
            "align = 16 << 30\n"
            "page = 4096\n"
            "address = mmap(14 * align - page, align + page, 0, 0x22, -1, 0)\n"
            "assert address != ctypes.c_void_p(-1).value\n"
            "assert (address + page) % align == 0, hex(address)\n"
        )
        result = run_guest(["/usr/bin/python3", "-c", code])
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_fork_without_the_memory_to_copy_the_parent_is_refused(self):
        # The copy needs as much memory as the parent has writable; over its limit iOS kills the whole app.
        target = ROOT / "opt/pinguin/bigfork"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "guest/bigfork").read_bytes())
        target.chmod(0o755)
        # Memory never written (1 GiB of it) is not copied, so that fork is not refused.
        for arguments, expected in ((["64", "touch"], b"forked"), (["1024", "touch"], b"no-memory"),
                                    (["1024"], b"forked")):
            result = run_guest(["/opt/pinguin/bigfork", *arguments], host_env={"PINGUIN_NATIVE_MEMORY_MB": "512"})
            self.assertEqual(result.stdout.strip(), expected, result.stderr)

    def test_a_fork_restores_ranges_that_do_not_fill_whole_host_pages(self):
        # An x86 program's ranges are 4 KiB granular, the iPhone's pages 16 KiB. Asking which pages hold something
        # with such a range overflowed the answer's buffer and took LiveContainer down; it also left the last part of
        # a range unsaved, so the child's writes stayed.
        code = ("import ctypes, mmap, os\n"
                "libc = ctypes.CDLL(None)\n"
                "size = 128 << 20\n"
                "m = mmap.mmap(-1, size, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)\n"
                "base = ctypes.addressof(ctypes.c_char.from_buffer(m))\n"
                "for i in range(0, size, 4096): m[i] = 1\n"
                # Read-only pieces leave a 4 KiB writable range between them, and a large one starting inside a page.
                "for at in (0, 8192): libc.mprotect(ctypes.c_void_p(base + at), 4096, mmap.PROT_READ)\n"
                "if os.fork() == 0:\n"
                "    for at in (4096, 12288, size - 1): m[at] = 7\n"
                "    os._exit(0)\n"
                "os.wait()\n"
                "print(m[4096], m[12288], m[size - 1])")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=600, host_env={"PINGUIN_NATIVE_PAGE_SIZE": "16384"})
        self.assertEqual(result.stdout, b"1 1 0\n", result.stderr)

    def test_a_fork_child_can_open_memory_the_parent_has_closed(self):
        # glibc grows a heap with mprotect, in a fork child too. Pinguin noted the change and left the shared page
        # closed for the parent's sake: a program started from Java faulted there for ever. The child must have it,
        # and the parent must find its memory as it left it: still empty, or with what it had put there.
        code = ("import ctypes, mmap, os\n"
                "libc = ctypes.CDLL(None)\n"
                "libc.mmap.restype = ctypes.c_void_p\n"
                "libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]\n"
                "base = libc.mmap(None, ctypes.c_size_t(1 << 20), 0, mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS, -1, 0)\n"
                "rw = mmap.PROT_READ | mmap.PROT_WRITE\n"
                "libc.mprotect(base, 4096, rw)\n"
                # Something the parent put away and closed again.
                "kept = base + 512 * 1024\n"
                "libc.mprotect(kept, 4096, rw)\n"
                "ctypes.memset(kept, 5, 1)\n"
                "libc.mprotect(kept, 4096, 0)\n"
                "pid = os.fork()\n"
                "if pid == 0:\n"
                "    libc.mprotect(base + 4096, 65536, rw)\n"
                "    libc.mprotect(kept, 4096, rw)\n"
                "    for at in (base + 4096, base + 40000, kept): ctypes.memset(at, 7, 1)\n"
                "    os._exit(0)\n"
                "print(os.waitpid(pid, 0)[1])\n"
                "libc.mprotect(base + 4096, 65536, rw)\n"
                "libc.mprotect(kept, 4096, rw)\n"
                "print([ctypes.string_at(at, 1)[0] for at in (base + 4096, base + 40000, kept)])")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=600, host_env={"PINGUIN_NATIVE_PAGE_SIZE": "16384"})
        self.assertEqual(result.stdout, b"0\n[0, 0, 5]\n", result.stderr)

    def test_fex_return_stack_walls_hold_on_large_pages(self):
        # FEX's shadow return stack is 4 MiB with 4 KiB of no access at each end; running into one makes it reset
        # the stack. Sharing a 16 KiB host page with the stack, a wall did not hold: FEX ran on past the end and
        # Minecraft got the fault.
        code = ("import ctypes, mmap, os\n"
                "libc = ctypes.CDLL(None)\n"
                "libc.mmap.restype = ctypes.c_void_p\n"
                "libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]\n"
                "libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]\n"
                "size, wall = 4 << 20, 4096\n"
                "base = libc.mmap(None, ctypes.c_size_t(size + 2 * wall), 0, mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS,\n"
                "                 -1, 0)\n"
                "libc.mprotect(base + wall, size, mmap.PROT_READ | mmap.PROT_WRITE)\n"
                # The kernel answers EFAULT for memory it may not write; touching it would crash the PC's emulator.
                "zero = os.open('/dev/zero', os.O_RDONLY)\n"
                "libc.read.argtypes = [ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t]\n"
                "def writable(at):\n"
                "    return libc.read(zero, at, 1) == 1\n"
                "ends = [base + wall - 1, base + wall, base + wall + size - 1, base + wall + size]\n"
                "print([writable(at) for at in ends], libc.munmap(base, size + 2 * wall))")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=600,
                           host_env={"PINGUIN_NATIVE_PAGE_SIZE": "16384", "PINGUIN_NATIVE_SUBPAGE_FAULTS": "1"})
        self.assertEqual(result.stdout, b"[False, True, True, False] 0\n", result.stderr)

    def test_a_jit_area_stays_writable_after_a_child_frees_it(self):
        # FEX's fork child frees the code areas of threads it does not have; Pinguin kept the parent's memory but
        # dropped the watch that had made a page read-only, and Minecraft died writing there.
        target = ROOT / "opt/pinguin/jitfork"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "selftest/jitfork").read_bytes())
        target.chmod(0o755)
        result = run_guest(["/opt/pinguin/jitfork"], timeout=600, host_env={"PINGUIN_NATIVE_PAGE_SIZE": "16384"})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(b"all writes and calls worked", result.stdout)

    def test_a_free_preferred_address_is_used(self):
        # Mono, which cannot have memory below 4 GiB on iOS, needs its code within 1 GiB of itself and asks near there.
        code = ("import ctypes; l = ctypes.CDLL(None); l.mmap.restype = ctypes.c_void_p; "
                "l.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]; "
                "base = l.mmap(None, 65536, 3, 0x22, -1, 0); want = (base + (1 << 30)) & ~0xffff; "
                "print(l.mmap(want, 65536, 3, 0x22, -1, 0) == want)")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=600)
        self.assertEqual(result.stdout, b"True\n", result.stderr)

    def test_a_place_held_by_another_process_is_taken(self):
        # Every guest process shares the host's address space. FEX sizes it by asking for its top page and takes
        # EEXIST to mean the page is there: a FEX started by another found its parent's stack and got ENOMEM.
        target = ROOT / "opt/pinguin/heldaddr"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "guest/heldaddr").read_bytes())
        target.chmod(0o755)
        result = run_guest(["/opt/pinguin/heldaddr"])
        self.assertEqual(result.stdout.strip(), b"taken no-memory", result.stderr)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_many_protection_changes_keep_the_map_complete(self):
        # Chromium's allocator flips protections page by page. The table held 8192 entries, never merged neighbours,
        # dropped entries silently when full and updated only 64 of them per call: Steam's web helper then wrote to
        # memory the table had lost, and crashed.
        code = ("import ctypes\n"
                "l = ctypes.CDLL(None, use_errno=True); l.mmap.restype = ctypes.c_void_p\n"
                "l.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]\n"
                "l.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]\n"
                "N, P = 24000, 4096\n"
                "buf = l.mmap(None, N * P, 3, 0x22, -1, 0)\n"
                "print('flips', all(l.mprotect(buf + i * P, P, 1) == 0 for i in range(0, N, 2)))\n"
                "print('restore', l.mprotect(buf, N * P, 3))\n"
                "lines = [x.split() for x in open('/proc/self/maps')]\n"
                "inside = [(int(a.split('-')[0], 16), int(a.split('-')[1], 16), perm) for a, perm, *_ in lines]\n"
                "inside = [m for m in inside if m[0] < buf + N * P and m[1] > buf]\n"
                "print('all writable', all(m[2].startswith('rw') for m in inside), len(inside) < 8)\n"
                "covered = sum(min(m[1], buf + N * P) - max(m[0], buf) for m in inside)\n"
                "print('covered', covered == N * P)\n"
                "ctypes.memset(buf, 1, N * P)\n"
                "print('written')\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=900)
        self.assertEqual(result.stdout, b"flips True\nrestore 0\nall writable True True\ncovered True\nwritten\n",
                         result.stderr[-2000:])

    def test_statvfs_reports_the_disk_and_unlinking_a_directory(self):
        # Steam plans installs with this: a made-up free space let it plan ones that would fill the phone.
        code = ("import errno, os\n"
                "s = os.statvfs('/')\n"
                "print(s.f_bavail * s.f_frsize)\n"
                "os.makedirs('/tmp/pinguin-dir', exist_ok=True)\n"
                "try:\n"
                "    os.unlink('/tmp/pinguin-dir')\n"
                "except OSError as e:\n"
                "    print(errno.errorcode[e.errno])\n"
                "os.rmdir('/tmp/pinguin-dir')\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=300)
        lines = result.stdout.decode().split("\n")
        host = os.statvfs(ROOT)
        self.assertAlmostEqual(int(lines[0]), host.f_bavail * host.f_frsize, delta=2 << 30, msg=result.stderr[-2000:])
        self.assertEqual(lines[1], "EISDIR", result.stderr[-2000:])

    def test_madvise_dontneed_gives_private_memory_back(self):
        # Released memory reads as zero, even if made inaccessible first; shared memory keeps its contents; a part
        # of a larger host page is zeroed alone.
        code = ("import ctypes, mmap\n"
                "l = ctypes.CDLL(None)\n"
                "l.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]\n"
                "def at(m):\n"
                "    return ctypes.addressof(ctypes.c_char.from_buffer(m))\n"
                "N = 1 << 20\n"
                "m = mmap.mmap(-1, N, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)\n"
                "m[:] = b'x' * N\n"
                "m.madvise(mmap.MADV_DONTNEED)\n"
                "print('zero', m[:] == bytes(N))\n"
                "m[:] = b'y' * N\n"
                "m.madvise(mmap.MADV_DONTNEED, 4096 * 3, 4096)\n"
                "print('one page', m[4096 * 3:4096 * 4] == bytes(4096), m[:4096 * 3] == b'y' * 12288,"
                " m[4096 * 4:] == b'y' * (N - 16384))\n"
                "a = at(m)\n"
                "l.mprotect(a, N, 0)\n"
                "m.madvise(mmap.MADV_DONTNEED)\n"
                "l.mprotect(a, N, 3)\n"
                "print('inaccessible first', m[:] == bytes(N))\n"
                "s = mmap.mmap(-1, N, flags=mmap.MAP_SHARED | mmap.MAP_ANONYMOUS)\n"
                "s[:] = b'z' * N\n"
                "s.madvise(mmap.MADV_DONTNEED)\n"
                "print('shared kept', s[:] == b'z' * N)\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=300)
        self.assertEqual(result.stdout, b"zero True\none page True True True\ninaccessible first True\n"
                                        b"shared kept True\n", result.stderr[-2000:])

    def test_fast_growth_sends_new_memory_to_the_file_early(self):
        # Stay above the floor throughout. Only touching the pages should send the next mapping to the file.
        # Giving the memory back should reverse the decision, even within the same sampling window.
        target = ROOT / "opt/pinguin/memgrowth"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "guest/memgrowth").read_bytes())
        target.chmod(0o755)
        env = {"PINGUIN_NATIVE_FILE_MEMORY": "", "PINGUIN_NATIVE_MEMORY_LIMIT_MB": "640",
               "PINGUIN_NATIVE_FILE_MEMORY_BELOW_MB": "128"}
        for args, expected in ((["touch"], True), ([], False)):
            result = run_guest(["/opt/pinguin/memgrowth", *args], host_env=env)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(b"guest memory: file from 128 MB left", result.stderr)
            self.assertIn(b"limit 640 MB,", result.stderr)
            for message in (b"MB/s: new large anonymous mappings go to a file", b"are kept in a file in",
                            b"MB/s: new large anonymous mappings stay in RAM again"):
                self.assertEqual(message in result.stderr, expected, (args, result.stderr[-2000:]))

    def test_large_heap_before_a_burst_does_not_charge_the_whole_limit(self):
        target = ROOT / "opt/pinguin/memgrowth"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "guest/memgrowth").read_bytes())
        target.chmod(0o755)
        env = {"PINGUIN_NATIVE_FILE_MEMORY": "", "PINGUIN_NATIVE_MEMORY_LIMIT_MB": "3658",
               "PINGUIN_NATIVE_FILE_MEMORY_BELOW_MB": "2048"}
        result = run_guest(["/opt/pinguin/memgrowth", "touch", "bulk"], host_env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b"backing 131072 KiB early", result.stderr)

    def test_memory_a_program_recycles_stays_in_ram_below_the_floor(self):
        # Below the floor every new large mapping used to go to the file, a buffer freed and mapped again each frame
        # too (the iPad's 4096 MB limit): each first touch of a file page is then a read through the file system.
        # What the guest gives back of its anonymous memory may come back as anonymous memory; only growth goes to
        # the file (core/filemem.c). Phone mode, in a root of its own.
        temp = TempRoot()
        try:
            target = temp.path / "memrecycle"
            target.write_bytes((BUILD / "guest/memrecycle").read_bytes())
            target.chmod(0o755)
            env = {"PINGUIN_NATIVE_FILE_MEMORY": "", "PINGUIN_NATIVE_MEMORY_LIMIT_MB": "768",
                   "PINGUIN_NATIVE_FILE_MEMORY_BELOW_MB": "256", "PINGUIN_NATIVE_PAGE_SIZE": "16384",
                   "PINGUIN_NATIVE_EMULATE_LOW4G": "1"}
            result = run_guest(["/memrecycle", "256"], root=temp.path, host_env=env, timeout=300)
            # Under the floor from the start, nothing has fallen: what the file gives back comes back in RAM, while a
            # quarter of the floor (256 MB) stays left. Pieces under 128 KiB given back stay in the file.
            back = run_guest(["/memrecycle", "1024", "back"], root=temp.path,
                             host_env={**env, "PINGUIN_NATIVE_MEMORY_LIMIT_MB": "512",
                                       "PINGUIN_NATIVE_FILE_MEMORY_BELOW_MB": "1024"}, timeout=300)
            small = run_guest(["/memrecycle", "1", "small"], root=temp.path,
                              host_env={**env, "PINGUIN_NATIVE_FILE_MEMORY": "always"}, timeout=300)
        finally:
            temp.cleanup()
        self.assertEqual(result.stdout, b"memrecycle: ok\n", result.stdout + result.stderr[-3000:])
        self.assertIn(b"go to a file while that lasts", result.stderr)
        self.assertIn(b"takes back memory the guest gave back", result.stderr)
        self.assertEqual(back.stdout, b"memrecycle: ok\n", back.stdout + back.stderr[-3000:])
        self.assertEqual(small.stdout, b"memrecycle: ok\n", small.stdout + small.stderr[-3000:])

    def test_large_anonymous_memory_lives_in_a_file(self):
        # Large private anonymous mappings are mapped from a file iOS does not count (core/filemem.c). They must still
        # behave as private memory: released pages read as zero, mremap keeps the contents, a fork child's writes do
        # not reach the parent, and a fixed mapping over one starts empty.
        code = ("import ctypes, mmap, os\n"
                "l = ctypes.CDLL(None)\n"
                "l.mmap.restype = l.mremap.restype = ctypes.c_void_p\n"
                "l.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]\n"
                "l.mremap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t, ctypes.c_int]\n"
                "l.madvise.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]\n"
                "N = 8 << 20\n"
                "a = l.mmap(None, N, 3, 0x22, -1, 0)\n"
                "for i in range(0, N, 65536):\n"
                "    ctypes.memset(a + i, (i >> 16) % 251 + 1, 65536)\n"
                "def same(base, size, skip=0):\n"
                "    b = ctypes.string_at(base + skip, size)\n"
                "    return all(b[i] == ((skip + i) >> 16) % 251 + 1 for i in range(0, size, 4096))\n"
                "print('written', same(a, N))\n"
                "l.madvise(a + (1 << 20), 1 << 20, 4)\n"
                "print('released', ctypes.string_at(a + (1 << 20), 1 << 20) == bytes(1 << 20), same(a, 1 << 20),"
                " same(a, 1 << 20, 2 << 20))\n"
                "b = l.mremap(a, N, 2 * N, 1)\n"
                "print('moved', same(b, 1 << 20), ctypes.string_at(b + N, N) == bytes(N))\n"
                "pid = os.fork()\n"
                "if pid == 0:\n"
                "    ctypes.memset(b, 0, 1 << 20)\n"
                "    os._exit(0)\n"
                "os.waitpid(pid, 0)\n"
                "print('fork', same(b, 1 << 20))\n"
                "c = l.mmap(b + (2 << 20), 1 << 20, 3, 0x32, -1, 0)\n"
                "print('fixed', c == b + (2 << 20), ctypes.string_at(c, 1 << 20) == bytes(1 << 20), same(b, 1 << 20, 3 << 20))\n")
        # Every mapping in the file at both page sizes; in it once little is left under a limit; never without a limit.
        cases = (({"PINGUIN_NATIVE_FILE_MEMORY": "always"}, b"are kept in a file in"),
                 ({"PINGUIN_NATIVE_FILE_MEMORY": "always", "PINGUIN_NATIVE_PAGE_SIZE": "16384"}, b"are kept in a file in"),
                 ({"PINGUIN_NATIVE_FILE_MEMORY": "", "PINGUIN_NATIVE_MEMORY_MB": "1024",
                   "PINGUIN_NATIVE_PAGE_SIZE": "16384"}, b"go to a file while that lasts"),
                 ({"PINGUIN_NATIVE_FILE_MEMORY": ""}, None))
        for env, log in cases:
            result = run_guest(["/usr/bin/python3", "-c", code], timeout=600, host_env=env)
            self.assertEqual(result.stdout, b"written True\nreleased True True True\nmoved True True\nfork True\n"
                                            b"fixed True True True\n", result.stderr[-2000:])
            if log:
                self.assertIn(log, result.stderr)
            else:
                self.assertNotIn(b"are kept in a file in", result.stderr)

    def test_file_memory_spans_and_retires_multiple_backing_files(self):
        # Mappings past 256 MiB span more than one unlinked backing file (core/filemem.c FILE_CAP): madvise, mremap,
        # fork and MAP_FIXED across a file boundary must keep the same private anonymous semantics, and unmapping a
        # whole mapping retires its emptied files cleanly.
        code = ("import ctypes, os\n"
                "l = ctypes.CDLL(None)\n"
                "l.mmap.restype = l.mremap.restype = ctypes.c_void_p\n"
                "l.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]\n"
                "l.mremap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t, ctypes.c_int]\n"
                "l.madvise.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]\n"
                "l.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]\n"
                "N, S = 300 << 20, 256 << 20\n"
                "spots = (0, S - 65536, S, N - 65536)\n"
                "a = l.mmap(None, N, 3, 0x22, -1, 0)\n"
                "for k, off in enumerate(spots, 1):\n"
                "    ctypes.memset(a + off, k * 17, 16384)\n"
                "def check(base, skip=()):\n"
                "    return all(ctypes.string_at(base + off, 16384) == bytes([0 if off in skip else k * 17]) * 16384\n"
                "               for k, off in enumerate(spots, 1))\n"
                "print('written', check(a))\n"
                # Release across the 256 MiB file boundary: clears S - 65536 and S, keeps ends.
                "l.madvise(a + S - 65536, 131072, 4)\n"
                "print('madvise', check(a, skip=(S - 65536, S)))\n"
                "for k, off in enumerate(spots, 1):\n"
                "    ctypes.memset(a + off, k * 17, 16384)\n"
                # Fixed mapping across the 256 MiB boundary starts empty while keeping ends.
                "f = l.mmap(a + S - 65536, 131072, 3, 0x32, -1, 0)\n"
                "print('fixed', f == a + S - 65536, check(a, skip=(S - 65536, S)))\n"
                "for k, off in enumerate(spots, 1):\n"
                "    ctypes.memset(a + off, k * 17, 16384)\n"
                # mremap across multiple files keeps written pages in both slices and zeroes the grown tail.
                "b = l.mremap(a, N, N + (64 << 20), 1)\n"
                "print('mremap', check(b), ctypes.string_at(b + N, 16384) == bytes(16384))\n"
                # fork child writing in both files does not affect the parent.
                "pid = os.fork()\n"
                "if pid == 0:\n"
                "    for off in spots:\n"
                "        ctypes.memset(b + off, 99, 16384)\n"
                "    os._exit(0)\n"
                "os.waitpid(pid, 0)\n"
                "print('fork', check(b))\n"
                "print('unmap', l.munmap(b, N + (64 << 20)))\n"
                # Repeated map/unmap cycles spanning multiple files retire emptied files cleanly.
                "ok = True\n"
                "for r in range(3):\n"
                "    p = l.mmap(None, N, 3, 0x22, -1, 0)\n"
                "    ctypes.memset(p, r + 1, 4096)\n"
                "    ctypes.memset(p + S, r + 2, 4096)\n"
                "    ok &= ctypes.string_at(p, 1)[0] == r + 1 and ctypes.string_at(p + S, 1)[0] == r + 2\n"
                "    ok &= l.munmap(p, N) == 0\n"
                "print('cycles', ok)\n")
        for env in ({"PINGUIN_NATIVE_FILE_MEMORY": "always"},
                    {"PINGUIN_NATIVE_FILE_MEMORY": "always", "PINGUIN_NATIVE_PAGE_SIZE": "16384"}):
            result = run_guest(["/usr/bin/python3", "-c", code], timeout=600, host_env=env)
            self.assertEqual(result.stdout, b"written True\nmadvise True\nfixed True True\nmremap True True\n"
                                            b"fork True\nunmap 0\ncycles True\n", result.stderr[-2000:])
            self.assertIn(b"are kept in a file in", result.stderr)

    def test_a_fixed_mapping_inside_written_host_pages_reads_as_zero(self):
        # A fixed anonymous mapping whose ends fall inside 16 KiB host pages that keep other bytes: only those edge
        # pages are zeroed by the layer (the interior is fresh), and the bytes around it stay.
        code = ("import ctypes\n"
                "l = ctypes.CDLL(None)\n"
                "l.mmap.restype = ctypes.c_void_p\n"
                "l.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]\n"
                "N = 1 << 20\n"
                "base = l.mmap(None, N, 3, 0x22, -1, 0)\n"
                "ctypes.memset(base, 0x61, N)\n"
                "lo, hi = 4096 * 5, 4096 * 201\n"
                "r = l.mmap(base + lo, hi - lo, 3, 0x32, -1, 0)\n"
                "b = ctypes.string_at(base, N)\n"
                "print(r == base + lo, b[:lo] == b'a' * lo, b[lo:hi] == bytes(hi - lo), b[hi:] == b'a' * (N - hi))\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=300, host_env={"PINGUIN_NATIVE_PAGE_SIZE": "16384"})
        self.assertEqual(result.stdout, b"True True True True\n", result.stderr[-2000:])

    def test_mremap_keeps_written_pages_and_zero_elsewhere(self):
        # mremap copies only the host pages written (core/sys_mm.c move_contents): the guest's pages there, a 4 KiB one
        # inside a larger host page among them, keep their contents; every other page reads as zero.
        code = ("import mmap\n"
                "N = 8 << 20\n"
                "m = mmap.mmap(-1, N, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)\n"
                "marks = {4096 * 5: b'a', 4096 * 700: b'b', N - 4096: b'c'}\n"
                "for at, c in marks.items():\n"
                "    m[at:at + 4096] = c * 4096\n"
                "_ = m[4096 * 900:4096 * 901]\n"
                "m.resize(2 * N)\n"
                "ok = all(m[at:at + 4096] == c * 4096 for at, c in marks.items())\n"
                "rest = bytearray(m[:])\n"
                "for at in marks:\n"
                "    rest[at:at + 4096] = bytes(4096)\n"
                "print('kept', ok, 'zero', rest == bytes(2 * N))\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=300)
        self.assertEqual(result.stdout, b"kept True zero True\n", result.stderr[-2000:])

    def test_the_page_after_the_program_break_is_free(self):
        # FEX-Emu claims it at startup; iOS had put another mapping there, and FEX stopped with
        # "Couldn't allocate page after SBRK".
        code = ("import ctypes\n"
                "l = ctypes.CDLL(None); l.sbrk.restype = l.mmap.restype = ctypes.c_void_p\n"
                "l.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]\n"
                "end = l.sbrk(0)\n"
                "print(l.mmap(end, 4096, 0, 0x100022, -1, 0) == end)\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=300)
        self.assertEqual(result.stdout, b"True\n", result.stderr[-2000:])

    def test_the_program_break_grows_until_a_mapping(self):
        # glibc keeps its main heap in one piece with it. Without it the heap was 1 MiB mmap islands, and Steam's
        # read past the end of its window icon faulted at an island's end.
        # A position-independent program: the root's python3 has a fixed address, and its break has no room.
        target = ROOT / "opt/pinguin/brkgrow"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "guest/brkgrow").read_bytes())
        target.chmod(0o755)
        result = run_guest(["/opt/pinguin/brkgrow"])
        self.assertEqual(result.stdout, b"grew shrank claimed stopped below\n", result.stderr[-2000:])
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])

    def test_proc_version_matches_uname(self):
        code = ("import os\n"
                "u = os.uname()\n"
                "text = open('/proc/version').read()\n"
                "print(text.startswith('Linux version ' + u.release + ' '), u.version in text, 'version' in os.listdir('/proc'))\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=300)
        self.assertEqual(result.stdout, b"True True True\n", result.stderr[-2000:])

    def test_personality(self):
        # FEX-Emu queries it before starting a program and gave up when it was missing.
        code = ("import ctypes\n"
                "l = ctypes.CDLL(None)\n"
                "l.personality.argtypes = [ctypes.c_ulong]\n"
                "print(l.personality(0xffffffff), l.personality(0x0040000), l.personality(0xffffffff))\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=300)
        self.assertEqual(result.stdout, b"0 0 262144\n", result.stderr[-2000:])

    def test_extended_attributes_and_landlock(self):
        code = ("import ctypes, errno, os\n"
                "open('/tmp/pinguin-xattr', 'w').close()\n"
                "if os.path.islink('/tmp/pinguin-xattr-link'):\n"
                "    os.remove('/tmp/pinguin-xattr-link')\n"
                "os.symlink('pinguin-xattr', '/tmp/pinguin-xattr-link')\n"
                "def err(f, *a, **k):\n"
                "    try:\n"
                "        f(*a, **k)\n"
                "    except OSError as e:\n"
                "        return errno.errorcode[e.errno]\n"
                "print('missing', err(os.getxattr, '/tmp/pinguin-xattr', 'user.no'))\n"
                "print('nofile', err(os.getxattr, '/tmp/pinguin-no-such-file', 'user.no'))\n"
                "os.setxattr('/tmp/pinguin-xattr', 'user.pinguin', b'value')\n"
                "print('get', os.getxattr('/tmp/pinguin-xattr-link', 'user.pinguin'), 'list', os.listxattr('/tmp/pinguin-xattr'))\n"
                "print('link itself', os.listxattr('/tmp/pinguin-xattr-link', follow_symlinks=False))\n"
                "fd = os.open('/tmp/pinguin-xattr', os.O_RDONLY)\n"
                "print('fd', os.getxattr(fd, 'user.pinguin'))\n"
                "os.removexattr(fd, 'user.pinguin')\n"
                "print('removed', os.listxattr('/tmp/pinguin-xattr'))\n"
                "l = ctypes.CDLL(None, use_errno=True)\n"
                "r = l.syscall(444, None, 0, 1)\n"
                "print('landlock', r, ctypes.get_errno() == errno.EOPNOTSUPP)\n"
                "os.remove('/tmp/pinguin-xattr'); os.remove('/tmp/pinguin-xattr-link')\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=300)
        self.assertEqual(result.stdout.decode().split("\n"),
                         ["missing ENODATA", "nofile ENOENT", "get b'value' list ['user.pinguin']", "link itself []",
                          "fd b'value'", "removed []", "landlock -1 True", ""], result.stderr[-2000:])
        self.assertNotIn(b"unimplemented", result.stderr)

    def test_fork_restores_a_page_holding_translated_code(self):
        # After a fork the parent's memory is copied back; a page holding translated code is write-protected, so the
        # copy faults. Holding the fork lock meanwhile deadlocked the fault handler and froze Steam.
        code = ("import ctypes, mmap, os\n"
                # Private: Python's default anonymous mapping is shared, which a fork does not copy back.
                "m = mmap.mmap(-1, 65536, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS,\n"
                "              prot=mmap.PROT_READ | mmap.PROT_WRITE | mmap.PROT_EXEC)\n"
                "m[:4] = (0xd65f03c0).to_bytes(4, 'little')\n"
                "addr = ctypes.addressof(ctypes.c_char.from_buffer(m))\n"
                "f = ctypes.CFUNCTYPE(None)(addr)\n"
                "f()\n"
                "pid = os.fork()\n"
                "if pid == 0:\n"
                "    os._exit(0)\n"
                "os.waitpid(pid, 0)\n"
                "f()\n"
                "print('done')\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=120)
        self.assertEqual(result.stdout, b"done\n", result.stderr[-2000:])

    def test_a_fault_ends_a_process_with_a_spinning_thread(self):
        root = TempRoot()
        try:
            target = root.path / "threadcrash"
            target.write_bytes((BUILD / "guest/threadcrash").read_bytes())
            target.chmod(0o755)
            result = run_guest(["/threadcrash"], root=root.path, timeout=60)
        finally:
            root.cleanup()
        self.assertEqual(result.returncode, 139, result.stderr[-2000:])

    def test_writes_into_a_code_page_from_several_threads(self):
        # The thread that loses the race to unprotect a page holding code retries instead of getting SIGSEGV.
        root = TempRoot()
        try:
            target = root.path / "writerace"
            target.write_bytes((BUILD / "guest/writerace").read_bytes())
            target.chmod(0o755)
            result = run_guest(["/writerace"], root=root.path, timeout=300)
        finally:
            root.cleanup()
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])

    def test_self_modifying(self):
        root = TempRoot()
        try:
            smc = root.path / "smc"
            smc.write_bytes((BUILD / "guest/smc").read_bytes())
            smc.chmod(0o755)
            result = run_guest(["/smc"], root=root.path)
        finally:
            root.cleanup()
        self.assertEqual(result.returncode, 3, result.stderr)

    def test_code_rewritten_while_it_runs(self):
        # Write-protected (the default), and left writable with blocks that check themselves (PINGUIN_NATIVE_SELFCHECK=1
        # leaves a page writable after its first opening).
        for check in (None, "1"):
            root = TempRoot()
            try:
                target = root.path / "smcloop"
                target.write_bytes((BUILD / "guest/smcloop").read_bytes())
                target.chmod(0o755)
                host_env = {"PINGUIN_NATIVE_STATS": "1"}
                if check:
                    host_env["PINGUIN_NATIVE_SELFCHECK"] = check
                result = run_guest(["/smcloop"], root=root.path, host_env=host_env)
            finally:
                root.cleanup()
            self.assertEqual(result.returncode, 0, (check, result.stderr[-2000:]))
            if check:
                self.assertRegex(result.stderr, rb"pages_checked=[1-9]", result.stderr[-2000:])
                self.assertRegex(result.stderr, rb"stale_exits=[1-9]", result.stderr[-2000:])

    def test_low_4g_aperture(self):
        # Hosts with no user VA below 4 GiB (iOS; simulated with PINGUIN_NATIVE_EMULATE_LOW4G=1) back < 4 GiB MAP_FIXED
        # and MAP_32BIT requests inside a 4 GiB-aligned aperture queried via syscall 0x4d46(5, &base).
        target = ROOT / "opt/pinguin/low4g"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "guest/low4g").read_bytes())
        target.chmod(0o755)
        result = run_guest(
            ["/opt/pinguin/low4g", "shared-16k"],
            timeout=120,
            host_env={"PINGUIN_NATIVE_EMULATE_LOW4G": "1", "PINGUIN_NATIVE_PAGE_SIZE": "16384"},
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.strip(), b"PASS low4g", result.stderr)
        # The aperture comes from the one reserved as the engine started, before other mappings could break up the
        # address space (core/sys_mm.c, pinguin_mm_keep_spare_low).
        self.assertIn(b"the one kept since the engine started", result.stderr)

    def test_library_access_to_a_low_guest_pointer_goes_through_the_aperture(self):
        # Low guest memory lives in the aperture (simulated here as on iOS): code mapped from a file, as a library's,
        # given the low address itself faults on it, and the layer does its access again through the aperture
        # (core/signal.c, retry_through_aperture), as for a host library given an x86 program's pointer by a FEX thunk.
        target = ROOT / "opt/pinguin/lowlib"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "guest/lowlib").read_bytes())
        target.chmod(0o755)
        result = run_guest(["/opt/pinguin/lowlib"], timeout=120,
                           host_env={"PINGUIN_NATIVE_EMULATE_LOW4G": "1", "PINGUIN_NATIVE_PAGE_SIZE": "16384"})
        self.assertEqual(result.stdout.strip(), b"PASS lowlib", result.stderr[-3000:])
        self.assertIn(b"done again in the low 4 GiB aperture", result.stderr)

    def test_mempolicy_returns_enosys_silently(self):
        # ARM64 mbind (235), get_mempolicy (236), set_mempolicy (237) answer -ENOSYS like a non-NUMA kernel.
        code = (
            "import ctypes, errno\n"
            "libc = ctypes.CDLL(None, use_errno=True)\n"
            "libc.syscall.restype = ctypes.c_long\n"
            "out = []\n"
            "for nr in (235, 236, 237):\n"
            "    ctypes.set_errno(0)\n"
            "    r = libc.syscall(nr, 0, 0, 0, 0, 0, 0)\n"
            "    out.append((r, ctypes.get_errno() == errno.ENOSYS))\n"
            "print(out)\n"
        )
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), b"[(-1, True), (-1, True), (-1, True)]", result.stderr)
        self.assertNotIn(b"unimplemented syscall", result.stderr)

    def test_jitpool_in_place_grow_and_top_down_dispatchers(self):
        # FEX starts with a 16 MiB host code buffer and grows it in place via 0x4d46(6, rx, new_size); small
        # allocations (<= 1 MiB, dispatchers) allocate from the top so they never block in-place growth. A second
        # buffer goes into the middle of the free run after the first (place in core/jitpool.c), so the first can
        # still grow up to it.
        code = (
            "import ctypes, errno\n"
            "libc = ctypes.CDLL(None, use_errno=True)\n"
            "libc.syscall.restype = ctypes.c_long\n"
            "libc.syscall.argtypes = [ctypes.c_long, ctypes.c_long, ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint64]\n"
            "delta = ctypes.c_int64(0)\n"
            "mode = libc.syscall(0x4d46, 0, ctypes.addressof(delta), 0, 0, 0, 0)\n"
            "assert mode == 3, mode\n"
            "disp = libc.syscall(0x4d46, 1, 65536, 0, 0, 0, 0)\n"
            "buf = libc.syscall(0x4d46, 1, 16 << 20, 0, 0, 0, 0)\n"
            "assert disp > buf, (hex(disp), hex(buf))\n"
            "r1 = libc.syscall(0x4d46, 6, buf, 32 << 20, 0, 0, 0)\n"
            "assert r1 == 0, (r1, ctypes.get_errno())\n"
            "buf2 = libc.syscall(0x4d46, 1, 16 << 20, 0, 0, 0, 0)\n"
            "assert buf + (32 << 20) < buf2 < buf + (48 << 20) and buf2 + (16 << 20) <= disp, (hex(buf2), hex(buf), hex(disp))\n"
            "assert libc.syscall(0x4d46, 6, buf, buf2 - buf, 0, 0, 0) == 0\n"
            "ctypes.set_errno(0)\n"
            "r2 = libc.syscall(0x4d46, 6, buf, 48 << 20, 0, 0, 0)\n"
            "assert r2 == -1 and ctypes.get_errno() == errno.ENOMEM, (r2, ctypes.get_errno())\n"
            "assert libc.syscall(0x4d46, 2, buf2, 16 << 20, 0, 0, 0) == 0\n"
            "assert libc.syscall(0x4d46, 6, buf, 48 << 20, 0, 0, 0) == 0\n"
            "assert libc.syscall(0x4d46, 2, buf, 48 << 20, 0, 0, 0) == 0\n"
            "assert libc.syscall(0x4d46, 2, disp, 65536, 0, 0, 0) == 0\n"
            "print('JITPOOL_GROW_OK')\n"
        )
        result = run_guest(
            ["/usr/bin/python3", "-c", code],
            timeout=120,
            host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "64"},
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), b"JITPOOL_GROW_OK", result.stderr)


if __name__ == "__main__":
    unittest.main()
