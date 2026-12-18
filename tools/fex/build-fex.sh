#!/bin/bash
# Builds the app's FEX and FEXServer for ARM64 Linux, and their OpenGL and Vulkan thunks: FEX-2607-76-g37265b1, the version Steam installs, with the fixes on
# the pinguin branch of github.com/raph559/FEX: a jump to itself (`jmp $`, which HotSpot writes while it patches code)
# exits through the block lookup instead of looping in host code that never sees the rewrite; pages of x86 code are
# write-protected before FEX reads them, not after; and an exit is not linked to a block invalidated since it was
# looked up (such a link was never removed). Faults it passes on to the x86 program are logged. Upstream's fix for
# SpillSRA (762932354) is applied: a fault in translated code left the x86 vector registers in the AVX layout on CPUs
# without 256-bit SVE, such as Apple's, so every even-numbered XMM register came back with another one's value. Upstream's
# 4e1ad46b1 is applied too: FEX dropped an x86 load whose value went unused, but Java's compiled code relies on such a
# load faulting on a null object (`cmp rax, [reg]`), so a null went on into code that did not expect it. So are 7e3e4f81a
# and 19dba4a3e: growing the dynamically sized L1 lookup cache left entries where invalidation no longer looked, and a
# later shrink handed them back, so FEX ran old code at an address HotSpot had rewritten. And blocks dropped after a
# write to their x86 page are used again when the bytes they came from did not change, instead of being compiled again
# (708ef22): a write next to code, in the same page, made FEX recompile it, which with 16 KiB host pages kept Java
# programs' threads in FEX's compiler. And FEX runs its code where Pinguin lets it (bcc737447 and the two before it):
# its x86 registers leave x18 alone, which iOS clears; code is written through a second, writable view of memory the
# debugger authorised for execution; code memory comes from Pinguin (private system call 0x4d46), which then runs that
# code as it is instead of translating it, and calls from it to FEX go through the addresses Pinguin gives. System calls
# return through FEX's dispatcher, not into the block that made them (d23358d2c): a thread asleep in one holds no code
# buffer, and an old buffer only such threads hold goes back to Pinguin at once instead of filling its memory. The
# loader looks for room for the guest's stack and vDSO in large steps rather than a page at a time (30342e953): where
# iOS gives no address space up to the top FEX computes (58 GiB short of it without the increased memory limit),
# each search took 15 million tries. A compile no longer holds the code invalidation lock while it decodes and
# generates code (4890e7d0e): a write to x86 code waited for every compile in flight; a block whose pages were written
# in the meantime is now dropped and compiled again. Addresses below 4 GiB, which iOS forbids, are backed inside
# Pinguin's 4 GiB-aligned aperture queried via syscall 0x4d46(5, &LowBase) and translated across the ARM64 JIT,
# frontend, SMC fault tracking, ELF loader, vDSO, signal frames, and x64/x32 syscalls (6ca5e2af8), with zero extra JIT
# instructions when LowBase is 0. Per-thread VA use is reduced for iOS's constrained address space (acc1e329c):
# LookupCache skips the 256 MiB L2 tables when FEX_DISABLEL2CACHE=1 (272 -> 16 MiB/thread), and rpmalloc uses 16 MiB
# spans with alignment padding trimmed in FEX_rp_mmap (512 -> 16 MiB retained per span). Host thunks (libvulkan, libGL)
# translate guest < 4 GiB pointers through fex_get_low_mem_base() while preserving opaque Vulkan/X11 handles and GL
# buffer offsets (f2deab11e), and the X display name a guest gives them is read there too (c3db88f47): a program
# linked below 4 GiB, as Godot's exports are, keeps it in its heap there. thunkgen, which writes their code at build
# time, is built for this PC (thunkgen/CMakeLists.txt) and given to the ARM64 build (2a88c30a9); the guest side is
# x86-64, this PC's own architecture. A fault where nothing is mapped is no longer taken for a write to x86 code
# (3f9aa82af): host code given an untranslated address below 4 GiB faulted there forever instead of crashing. An
# absolute path whose first component the top of the rootfs lacks (/home, for one) is not looked up in the rootfs
# (179e70d0a): that lookup always failed, and came before nearly every access a game made to its own files. FEX counts
# the blocks it compiles at a RIP it compiled before, and those made from the same bytes (fbbdb35d2), for Pinguin's log.
# Under TSO emulation, rep movs/stos of bytes and 64-bit words run FEX's wide copy loops between two full barriers
# instead of one ordered access per element, and Enhanced REP MOVSB is advertised again so glibc uses it for large
# copies (6733a2db5): x86 orders a string instruction against its neighbours as a whole, not element by element.
# A new writable MAP_SHARED alias of a file that already has an executable alias (such as .NET's W^X double mapper)
# starts write-protected under SMC mtrack so its first write traps and invalidates cached translations of the
# executable alias (cb92260e6). 64-bit blocks at >= 4 GiB speculatively omit per-access LowBase checks and recover
# on SEGV_MAPERR if they touch a mapped < 4 GiB page, and CallRetStack is shrunk to 64 KiB and cleared in user space
# without madvise MADV_DONTNEED syscalls during SMC invalidation (10e4c2eff). Host code buffers start at 16 MiB (with
# fallback down to 4 MiB under contention) and extend in place via 0x4d46(6) up to 192 MiB without discarding compiled
# blocks so multi-process launchers and Electron/Chromium helpers share the host JIT pool (4dc406acb). The GL thunk
# also answers for GLVND's libGLX.so.0 and libOpenGL.so.0 (04a51e0a7): HOI4 links libOpenGL.so.0, and the root has no
# x86 GL driver for GLVND to dispatch to. A forwarded guest fault names the file and offset of its rip, and when the
# host pc is outside the JIT (a call through a null pointer) the guest code that made the call (9ca9b1769). Clearing a
# thread's call-ret stack writes only each entry's guest address (b6e39939f): another thread's clear could land
# between a push's two words and leave a matching entry that returned to host address 0 (RimWorld, CoreCLR's JIT).
# Register allocation no longer merges a prior register move or constant across OP_GUESTOPCODE into a faulting
# instruction (4d237e649): doing so deleted the prior write before a fault boundary, so a speculative < 4 GiB fault
# in SDL3's SDL_SetAtomicPointer_REAL resumed at xchg with stale %rax == _this and crashed Terraria on startup.
# Host-pointer LoadMem/StoreMem ops (segment_arrays[] for mov gs, eax in 32-bit ld-linux.so.2 TLS init, and x87
# slow-path STATE loads/stores) are marked HOST_SXTX/HOST_UXTW so GenerateMemOperand skips LowBase translation, raw
# < 4 GiB pointers in 32-bit clone/fork/set_thread_area/fcntl/socketcall/iovec32/sockopt are translated through
# LowToHostPtr (with getsockopt SO_RCVTIMEO_OLD/SO_SNDTIMEO_OLD passing &len), and 32-bit host thunks translate
# GuestStackBumpAllocator and enable gl_low4g (92434fa49). Remaining LowBase paths are fixed across FEXCore
# (OpDispatchBuilder::ThunkOp reading Op->PC+2, Dispatcher::CallbackPtr pushing ThunkCallbackRet to guest RSP,
# CONFIG_SMC_FULL and MonoBackpatcherWrite), LinuxEmulation (SignalDelegator 32-bit sigreturn OldSP, stack_t32/sigval32
# raw 32-bit preservation, 32-bit LoadLib/IsLibLoaded layouts, host-to-guest trampoline ARM64 icache flush, x32 sys_ipc
# and SeccompEmulator), and 32-bit libGL thunks (lock-free proc-token and recyclable opaque-handle tables for
# glXGetProcAddress/GLXContext/GLXFBConfig/GLsync, guest-cached returned C strings, GuestMalloc/GuestFree shadow-buffer
# bridge for glMapBuffer*/glFlushMappedBufferRange*/glUnmapBuffer*/glGet*BufferPointerv*, and expanded gl_low4g void*
# coverage across ARB/EXT/DSA/legacy GL calls) (0670fc1a3). Internal mprotected fault and guard pages
# (InterruptFaultPage in InternalThreadState, JITGuardPage, CallRetStack guards, AltStackPtr overflow guard, and
# non-host CodeBuffer tail guard) are aligned and sized to 16 KiB (HOST_GUARD_PAGE_SIZE) with Dispatcher's deferred-signal
# exit store switched from strb to 64-bit str, so mprotect(PROT_NONE) on 16 KiB hosts (iOS / Apple Silicon) never shares
# a host page with BaseFrameState or writable neighbours and deferred async signals such as Mono GC's SIGPWR always trap
# and deliver (67d0a7341). A guest signal frame that would leave the alternate signal stack is not written and the
# process gets SIGSEGV, as Linux x86 does: a crash handler faulting on every delivery wrote its frames on below the
# alternate stack, into the iOS app's own memory (76f14ea0d). Its fault lines name the host library of a fault outside
# its own code, from the host (b6f6aef25). On host pages smaller than 16 KiB, the guard at the end of a JIT buffer is
# the buffer's last 16 KiB (guard4k.patch): mmap aligns a buffer to the host page only, so the last 16 KiB-aligned page
# it touched could reach 12 KiB past its end, and PROT_NONE there took the first pages of the next mapping away.
# fst and fstp to m32 and m64 round a zero or a normal value in the dispatcher's stub instead of calling softfloat,
# with the bits softfloat gives under every rounding mode (e1553140d): an x87 audio mixer spent most of its time there.
# So do fadd, fsub and fmul for zeros and normal values, under every precision and rounding control (fda04d6d5), and
# each inline x87 path in the dispatcher first writes to the CPU state the guest registers a softfloat call would have
# written there, so a signal taken in it finds them (85f30b9ec). The 32-bit allocator unmaps a range in one host call,
# not one for each 4 KiB page: freeing a 1 MiB block made 256 calls (d1b630eb5). Comparisons, fist and fistp to m16,
# and additions of values 64 or more binary orders apart are inline too, with softfloat's bits (ab49e8ca8): they were
# most of the softfloat calls left in an x87 audio mixer. The code of 32-bit shared libraries none of whose instructions
# moves an 80-bit value or the FPU state, and of which x87 is at least 5%, computes x87 in double; everything else keeps
# 80 bits (b3e631354, X87ReducedPrecisionLibraries, on by default). The file is found whether it is executable or not
# (cce1ca83b) and read only once a block of it with x87 instructions is compiled, up to its first 80-bit instruction
# (bc2ad8758). A PAUSE whose loop reads memory next waits for that memory to change (an exclusive load and WFE) once
# its spin has gone on for 20 microseconds, instead of spinning at full speed (318cf0513, SpinPauseWait), and sleeps 50
# to 100 microseconds at a time once that memory has stayed the same for 200, so that the thread leaves its core
# (209199217). Each thread counts the spins it begins and their time, for the host's report (68ead9b28). A PAUSE that
# ends its decoded block, as in a loop entered past it (`jmp 2f; 1: pause; 2: ...`), watches what the block after it
# reads (33dd09f5b): Tomb Raider's GL ring is laid out so, and its PAUSE had stayed a yield. Memory read through a bare
# register, [reg] (GPRDirect), is watched too (cdc40bcb2): the ring reads its byte with xchg %al,(%esi). A block
# computing x87 in double converts the x87 values it reads from and writes back to the 80-bit state in the block
# itself (dda358c84), not through dispatcher handlers that first wrote the static registers to the CPU state: a
# third of the samples of Tomb Raider's FMOD mixer thread were those calls. The dispatcher logs where each
# fallback handler starts in its code. A 32-bit program's GL buffer shadows (below 4 GiB, in its heap) go back to
# the heap when their buffer is unmapped without glUnmapBuffer, deleted or given new data store, which kept them for
# good (e9b5c597e): Tomb Raider's 32-bit heap ran out after 5 to 34 minutes. The 32-bit allocator says when a
# mapping finds no room below 4 GiB, with the largest free run. A thread's PAUSE spin counts go to the host's
# counters before it sleeps in a spin too, not only every 16 spins (7c7df35cf): a short program reported none.
# A fork child compiles into a code buffer of its own, of the first size, and gives the one it took over from its
# parent back to the host at its first compile (forkbuffer.patch): the host exchanged that buffer between them at every
# switch of their memory, and kept it for the child: a fork of Garry's Mod's game kept the game's old 84 MiB.
# Cross-builds in Docker with the toolchain Steam's build was made with (Debian trixie, clang 19). The programs land in
# $PINGUIN_NATIVE_CACHE/fex-pinguin-192 (default ~/.cache/pinguin), the thunks in its usr/ as FEX lays them out, where
# ios/tools/package.py takes them from.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
CACHE=${PINGUIN_NATIVE_CACHE:-$HOME/.cache/pinguin}
SRC=${FEX_SOURCE:-$CACHE/fex-src}
COMMIT=7c7df35cf78c663413d260004c6e392c2b4ece75
OUT=$CACHE/fex-pinguin-192

if [ ! -d "$SRC/.git" ]; then
    git clone https://github.com/raph559/FEX "$SRC"
fi
git -C "$SRC" fetch -q origin pinguin
git -C "$SRC" checkout -q "$COMMIT"
git -C "$SRC" submodule update -q --init --recursive

backend=FEXCore/Source/Interface/Core/CPUBackend.cpp
allocator=Source/Tools/LinuxEmulation/LinuxSyscalls/LinuxAllocator.cpp
pools=FEXCore/include/FEXCore/Utils/ThreadPoolAllocator.h
backend_h=FEXCore/Source/Interface/Core/CPUBackend.h
core=FEXCore/Source/Interface/Core/Core.cpp
syscalls=Source/Tools/LinuxEmulation/LinuxSyscalls/Syscalls.cpp
patched=$(mktemp -d)
trap 'rm -rf "$patched"' EXIT
# Keep the checkout clean: patch copies of the files, mounted over them. Embed the revision and patch digest in each
# patched translation unit so an older binary with the same COMMIT is detectable.
for file in "$backend" "$allocator" "$pools" "$backend_h" "$core" "$syscalls"; do
    mkdir -p "$patched/$(dirname "$file")"
    cp "$SRC/$file" "$patched/$file"
done
for name in code-cache-192.patch sysv32.patch guard4k.patch forkbuffer.patch; do
    patch --silent --fuzz=0 -d "$patched" -p1 -i "$HERE/$name"
done
python3 "$HERE/verify-build.py" --emit code-cache-192.patch >> "$patched/$backend"
python3 "$HERE/verify-build.py" --emit sysv32.patch >> "$patched/$allocator"
python3 "$HERE/verify-build.py" --emit guard4k.patch >> "$patched/$backend"
python3 "$HERE/verify-build.py" --emit forkbuffer.patch >> "$patched/$syscalls"
docker build -q -t pinguin-fexbuild "$HERE" > /dev/null
# FEX's uname version holds __DATE__ and __TIME__: built at the commit's time, two builds of COMMIT are the same bytes
# (sources at /src and the recipe at /tc on every machine).
SOURCE_DATE_EPOCH=$(git -C "$SRC" log -1 --format=%ct "$COMMIT")
export SOURCE_DATE_EPOCH
docker run --rm --user "$(id -u):$(id -g)" -e JOBS -e SOURCE_DATE_EPOCH -v "$SRC:/src" \
    -v "$patched/$backend:/src/$backend:ro" -v "$patched/$allocator:/src/$allocator:ro" \
    -v "$patched/$pools:/src/$pools:ro" -v "$patched/$backend_h:/src/$backend_h:ro" -v "$patched/$core:/src/$core:ro" \
    -v "$patched/$syscalls:/src/$syscalls:ro" -v "$HERE:/tc:ro" -w /src \
    pinguin-fexbuild bash -c '
set -e
if [ ! -f build-thunkgen/build.ninja ]; then
    cmake -S /tc/thunkgen -B build-thunkgen -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-19 \
        -DCMAKE_CXX_COMPILER=clang++-19 -DFEX_SOURCE=/src > build-thunkgen.configure.log
fi
nice -n 15 ninja -C build-thunkgen thunkgen > build-thunkgen.log
# thunkgen reads the host side of the thunks as ARM64 code.
THUNKGEN_EXTRA_FLAGS=--target=aarch64-linux-gnu cmake -S . -B build-arm64 -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE=/tc/toolchain-aarch64.cmake -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_STEAM_SUPPORT=ON -DBUILD_TESTING=OFF -DBUILD_THUNKS=ON -DBUILD_FEXCONFIG=OFF -DENABLE_CCACHE=OFF \
    -DTHUNKGEN_EXECUTABLE=/src/build-thunkgen/generator/thunkgen \
    -DTUNE_CPU=none -DTUNE_ARCH=generic -DOVERRIDE_VERSION=FEX-2607-76-g37265b1 \
    -DOVERRIDE_HASH=37265b109a4bba9e10241972dfcb3d1fdb8f3f9a > build-arm64.configure.log
nice -n 15 ninja -C build-arm64 -j "${JOBS:-8}" FEX FEXServer GL-host-64 vulkan-host-64 GL-host-32 > build-arm64.log
if [ ! -f build-guest64/build.ninja ]; then
    cmake -S ThunkLibs/GuestLibs -B build-guest64 -G Ninja -DCMAKE_BUILD_TYPE=Release -DBITNESS=64 \
        -DENABLE_CLANG_THUNKS=ON -DCMAKE_TOOLCHAIN_FILE=/src/Data/CMake/toolchain_x86_64.cmake \
        -DFEX_PROJECT_SOURCE_DIR=/src -DGENERATOR_EXE=/src/build-thunkgen/generator/thunkgen -DX86_DEV_ROOTFS=/ \
        > build-guest64.configure.log
fi
nice -n 15 ninja -C build-guest64 GL-guest vulkan-guest VDSO-guest > build-guest64.log
if [ ! -f build-guest32/build.ninja ]; then
    cmake -S ThunkLibs/GuestLibs -B build-guest32 -G Ninja -DCMAKE_BUILD_TYPE=Release -DBITNESS=32 \
        -DENABLE_CLANG_THUNKS=ON -DCMAKE_TOOLCHAIN_FILE=/src/Data/CMake/toolchain_x86_32.cmake \
        -DFEX_PROJECT_SOURCE_DIR=/src -DGENERATOR_EXE=/src/build-thunkgen/generator/thunkgen -DX86_DEV_ROOTFS=/ \
        > build-guest32.configure.log
fi
nice -n 15 ninja -C build-guest32 GL-guest VDSO-guest > build-guest32.log
'
rm -rf "$OUT/usr"
mkdir -p "$OUT/usr/lib/aarch64-linux-gnu/fex-emu/HostThunks" \
         "$OUT/usr/lib/aarch64-linux-gnu/fex-emu/HostThunks_32" \
         "$OUT/usr/share/fex-emu/GuestThunks" \
         "$OUT/usr/share/fex-emu/GuestThunks_32"
cp "$SRC/build-arm64/Bin/FEX" "$SRC/build-arm64/Bin/FEXServer" "$OUT/"
cp "$SRC"/build-arm64/HostLibs_64/lib{GL,vulkan}-host.so "$OUT/usr/lib/aarch64-linux-gnu/fex-emu/HostThunks/"
cp "$SRC"/build-arm64/HostLibs_32/libGL-host.so "$OUT/usr/lib/aarch64-linux-gnu/fex-emu/HostThunks_32/"
cp "$SRC"/build-guest64/lib{GL,vulkan,VDSO}-guest.so "$OUT/usr/share/fex-emu/GuestThunks/"
cp "$SRC"/build-guest32/lib{GL,VDSO}-guest.so "$OUT/usr/share/fex-emu/GuestThunks_32/"
cp "$SRC/Data/ThunksDB.json" "$OUT/usr/share/fex-emu/"
echo "$COMMIT" > "$OUT/COMMIT"
python3 "$HERE/verify-build.py" "$OUT"
file "$OUT/FEX" "$OUT/FEXServer" "$OUT"/usr/*/*/fex-emu/*/*.so "$OUT"/usr/share/fex-emu/*/*.so
