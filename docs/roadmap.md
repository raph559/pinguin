# Pinguin roadmap

State on 2026-11-28, build 47 (commit 380863c).

## Goal

Run ARM64 Linux programs natively on iPhone, without a virtual machine, as an engine an app can embed. The product it serves is a SteamOS-like iPhone app: a Steam library on the phone, with games that run.

## Where it is

Verified on an iPhone 16 Pro (iOS 27.2.1, LiveContainer with StikDebug JIT):

- Valve's ARM64 Linux Steam client signs in, shows its interface, downloads and installs games.
- Pressing Play runs Steam's launcher, which stops in the first compatibility tool (below).
- Memory use reaches about 3.5 GB before any game.
- The Linux screen fills the display in landscape (build 45; not yet confirmed in detail).

The first game tried is a Unity title with a Linux x86-64 build. Steam launches it as:

```
FEX-Emu/fex-compat-tool  ->  SteamLinuxRuntime_4/_v2-entry-point  ->  game.x86_64
```

FEX-Emu (installed by Steam itself) translates x86-64 to ARM64. The runtime is Valve's container of PC Linux libraries.

## What blocks a game, in order

| # | Blocker | Size | Confidence that it can be solved |
|---|---------|------|----------------------------------|
| 0 | `fex-compat-tool` runs `/usr/bin/printenv` (added in build 46) | Done | |
| 1 | FEX inside Pinguin: a position-independent x86-64 program runs on the iPhone (app button "FEX test", build 47, verified) | Done | |
| 2 | FEX expects a PC Linux root with graphics drivers in `/usr/share/guestos/fex-mesa` (part of SteamOS) | Medium | Probable |
| 3 | Programs that must load below 4 GiB cannot (see below) | Large | Plausible, unproven |
| 4 | The runtime container needs namespaces and mounts, which Pinguin does not provide | Medium | Probable |
| 5 | Games need OpenGL or Vulkan; only OpenGL ES is forwarded to the GPU, and only for ARM64 programs | Very large | Likely |
| 6 | Speed (two translators stacked), memory, audio, controller input | Ongoing | Unknown until a game runs |

### The low-address limit

iOS reserves the low 4 GiB of every app's address space. Verified: Pinguin refuses ARM64 programs linked at a fixed low address, and this game's executable is a fixed-address (non-PIE) x86-64 image loaded at `0x200000`.

Not verified: FEX is understood to place guest memory at the guest's own addresses, so it could not load such a program unless FEX itself gained an address offset (as QEMU's user mode has with `guest_base`). 32-bit games need low addresses throughout. Windows games through Wine are expected to hit the same limit, because Windows programs expect memory below 4 GiB.

## FEX findings

The FEX binary from Steam's FEX-Emu runs a static position-independent x86-64 program inside the layer, on the PC and on the iPhone, after adding `personality` and holding the area past a program's break (iOS places mappings upward; FEX claims that page). FEX normally starts its helper `FEXServer` by forking without exec, which the layer cannot do: the helper has to be started first (the FEX test does).

The Steam Linux Runtime on the phone is stored unassembled (verified against its manifest, `usr-mtree.txt.gz`): none of its 944 symbolic links exist, the loader's `lib64/ld-linux-x86-64.so.2` among them, and 608 files with names the store cannot hold sit under hashed directories. Any program that needs a library through a link (`bash` needs `libtinfo.so.6`) requires the manifest to be applied first. It is believed, not verified, that Steam's own tools do this when a game starts.

Build 48's FEX test runs, through a minimal root of links, the static program, the runtime's own `uname` and a small program with a thread. Both libraries-using programs need only the loader and the C library, and run natively on a PC with exactly the files pulled from the phone. On the iPhone the static program passed and `uname` failed: FEX got stuck repeating a misaligned-access fault (Mach code `0x101`) in its own translated code. The layer reported it as `SIGSEGV` at the start of its block; Linux sends `SIGBUS` (`BUS_ADRALN`) at the faulting instruction, which FEX catches and repairs. Build 49 reports both as Linux does. The PC test covers the faulting instruction's address; the signal from iOS is checked by the app's own test.

Build 49 on the iPhone: both fault checks and the static program passed, and the PC's loader started under FEX but could not open `libc.so.6`. FEX opens every file of its x86 root with `openat2` and `RESOLVE_IN_ROOT` (FEX-2607, `FileManagement.cpp`), which the layer lacked, so FEX looked outside the root. Build 50 adds `openat2`, and because that flag keeps links inside the root, its x86 root holds copies of the three files (APFS clones in the app) instead of links into Steam's runtime. The manifest step must build the root the same way. Not yet run on the iPhone.

## Plan

1. Run a dynamically linked x86-64 program through FEX, with x86 libraries from the Steam Linux Runtime (build 50, waiting for the iPhone run). Then apply the runtime's manifest so that any of its programs runs.
2. Then decide on the address offset (blocker 3) and on graphics (blocker 5).
3. Let the layer handle FEXServer's daemonizing fork.

Watch the address space: FEX alone reserved about 1 GiB for the hello program, and Steam's web helper already holds most of the roughly 64 GiB the iPhone leaves.

## Open problems in the engine and app

- A crashed Steam web helper cannot restart: its 32 GiB reservation no longer fits. Holding freed ranges caused out-of-memory and was reverted (commit 349027c).
- The Steam updater's progress window does not draw.
- One thread translates at a time; lookups of translated code no longer take the lock.
- Pinguin does not sandbox guest programs.
