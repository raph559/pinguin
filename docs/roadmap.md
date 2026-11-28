# Pinguin roadmap

State on 2026-11-28, build 46 (commit 0a2b50e).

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
| 1 | FEX inside Pinguin: runs a position-independent x86-64 program on the PC; not yet run on the iPhone (app button "FEX test") | Testing | Unknown on the iPhone |
| 2 | FEX expects a PC Linux root with graphics drivers in `/usr/share/guestos/fex-mesa` (part of SteamOS) | Medium | Probable |
| 3 | Programs that must load below 4 GiB cannot (see below) | Large | Plausible, unproven |
| 4 | The runtime container needs namespaces and mounts, which Pinguin does not provide | Medium | Probable |
| 5 | Games need OpenGL or Vulkan; only OpenGL ES is forwarded to the GPU, and only for ARM64 programs | Very large | Likely |
| 6 | Speed (two translators stacked), memory, audio, controller input | Ongoing | Unknown until a game runs |

### The low-address limit

iOS reserves the low 4 GiB of every app's address space. Verified: Pinguin refuses ARM64 programs linked at a fixed low address, and this game's executable is a fixed-address (non-PIE) x86-64 image loaded at `0x200000`.

Not verified: FEX is understood to place guest memory at the guest's own addresses, so it could not load such a program unless FEX itself gained an address offset (as QEMU's user mode has with `guest_base`). 32-bit games need low addresses throughout. Windows games through Wine are expected to hit the same limit, because Windows programs expect memory below 4 GiB.

## FEX findings

On the PC, the FEX binary from Steam's FEX-Emu runs a static position-independent x86-64 program inside the layer after adding `personality`. FEX normally starts its helper `FEXServer` by forking without exec, which the layer cannot do: the helper has to be started first (the FEX test does).

## Plan

1. Run the FEX test on the iPhone.
2. If FEX runs there, decide on the address offset and on graphics, and let the layer handle FEXServer's daemonizing fork.
3. If it does not, aim the engine at ARM64 Linux applications and games, which need no FEX.

## Open problems in the engine and app

- A crashed Steam web helper cannot restart: its 32 GiB reservation no longer fits. Holding freed ranges caused out-of-memory and was reverted (commit 349027c).
- The Steam updater's progress window does not draw.
- One thread translates at a time; lookups of translated code no longer take the lock.
- Pinguin does not sandbox guest programs.
