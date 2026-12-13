# Processes that stay alive after fork: the current model and the redesign

Milestone 1 notes for the multi-process redesign (branch `refactor/multiproc`, local). The goal: related Linux
processes stay alive after `fork` without `exec`, start processes and threads, talk repeatedly with third parties and
make progress when work arrives. The test case is a launcher, its worker, a zygote and two live renderers.

## The current model (d1941972 and the 0918db80 prototype)

All Linux processes live in the one host process. A process started by `exec` gets its own mappings and, for i386
under FEX, its own low 4 GiB aperture (`pinguin_mm_ensure_low`). Sharing exists only between a process and its
descendants that have not exec'd yet: a family.

Invariants:

- Guest addresses are host addresses. 64-bit guests, FEX's own heap, code cache, thread state and TLS use raw 64-bit
  pointers. i386 guests go through `low_base`, but FEX's host-side state points into the aperture with raw pointers. No
  part of a family's memory can move to another address.
- A fork child borrows its parent's pages. The parent's writable private memory is saved at fork, eagerly by default
  (`snapshot_parent`; Garry's Mod: "fork copies 1317 MiB"), lazily with `PINGUIN_NATIVE_LAZY_FORK=1`, which refuses
  reply turns.
- One image is live at a time. The parent runs only in reply turns (`exchange_for_reply`); each turn swaps the saved
  pages in and out (`exchange_images` → `copy_back`).
- One borrower per parent. A sibling forked during a turn runs on its own snapshot while the parent waits inside its
  turn for the sibling's exec or exit, and gets no turns of its own (`allow_turn = !sibling`). A second renderer that
  never execs therefore stalls the zygote (reproduced: "cannot resume ... allowed 0").
- Turns are given on heuristics: the child's first untimed fd wait, an fd the parent can write, the parent's noted
  streams becoming readable or its sleep ending, a parent thread stopped halfway, a 100 ms slice for busy threads.
- Private futex keys are the bare address (`pinguin_futex_key_addr`); a family shares addresses, so a wake in one
  process can reach a waiter of another.
- A writer is "live" for the deadlock check only if its process is running (`find_poll_peer` skips frozen ones),
  although a frozen parent can run when its own borrower lends it a turn (a 4 KiB relay-gl-fork run: EDEADLK
  while the third party could still answer).
- Host calls run in turns and use the live image; host memory they allocate (Vulkan mappings) is outside every image.
  GPU work reading guest pages imported as host pointers after a switch would see the other image; zink does not
  import them.

## Costs measured

Exchange cost, current model (qemu, 16 KiB pages, parent with written heap, child asking 50 questions):

| Parent heap | Round trip, Linux | Round trip, Pinguin | Per exchange | Compared / moved |
|---|---|---|---|---|
| 256 MiB | 0.062 ms | 665 ms | 334 ms | 260 MiB / 0.42 MiB |

The exchange compares every saved page both ways; what changes between turns is tiny. On the device, Garry's Mod's
borrower spent 57-69 % of a core in memcmp and memmove (build 306).

Switching strategies (native PC, 4 KiB pages, 1150 regions; ratios matter, the device has 16 KiB pages and its own
fault cost):

| Image | Pages written | scan (today) | track (write-protect, fault, swap dirty) | remap (memfd per process) |
|---|---|---|---|---|
| 256 MiB | 100 | 11.1 ms | 1.2 ms | 3.4 ms |
| 1300 MiB | 100 | 54.6 ms | 1.9 ms | 3.3 ms |
| 1300 MiB | 2000 | 53.3 ms | 19.4 ms | 5.8 ms |
| 1300 MiB | 20000 | 55.5 ms | 171 ms | 10.9 ms |

A fault costs about 7 us; re-protecting fragmented regions grows with the pages written. Remap costs about 3 us a
region plus first touches, independent of image size.

## Options

1. Relocation (per-process address translation). Not viable: 64-bit guests and FEX's host-side state hold raw
   pointers. i386 guest data is already relocatable (per-process aperture), FEX's state is not.
2. Alternation between several images in one address space (generalising reply turns). Required by the invariant
   above. Two sub-choices:
   - Memory: exchange with change tracking (pages stay put; FEX, JIT and host pointers unaffected; testable on the
     PC), or remapping per-process backing at fixed addresses (no copy at all, COW forks with Mach VM on the device,
     file-backed memory the system does not count against the app; but every private mapping needs remappable backing
     and the PC cannot model COW).
   - Scheduling: one run token per family; the holder's image is live; the others' threads stay parked with their
     wait interests captured on the host side, woken by fd readiness, futex wakes, timers, child exits and signals.
3. Hybrid: the fast path stays as it is for children that exec soon (no switching at all), the general model only for
   families that keep a non-exec child alive.

No single-address-space option runs two processes of one family at the same time: their private pages share
addresses. Processes of different families (exec'd) still run in parallel.

## Choice

Option 3 built on option 2: a family scheduler with any number of live members, and exchanges whose cost follows what
changed rather than the image size. First change tracking at region granularity with a scan inside dirty regions only
(bounded faults, falls back to today's cost when a process writes everywhere), remapping kept as the next step for fork
memory on the device. Alongside: private futex keys per process, frozen-but-schedulable writers counted as live, wait
interests captured for parked members.

## Only the device can settle

Fault and mprotect cost with 16 KiB pages, Mach VM COW remaps, memory accounting of file-backed pages, the JIT's dual
mappings under write protection.
