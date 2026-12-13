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

Exchange cost, current model (qemu, 16 KiB pages, parent with written heap, child asking questions over a socket):

| Parent heap | Child wrote first | Round trip, Linux | Round trip, Pinguin | Compared / moved per exchange |
|---|---|---|---|---|
| 256 MiB | nothing | 0.062 ms | 665 ms | 260 MiB / 0.42 MiB |
| 256 MiB | 128 MiB of it | 0.081 ms | 408 ms | 260 MiB / 128 MiB |

An exchange compares every saved page, and moves every page in which the two images differ, which is all that either
side wrote since fork. Tracking writes would save the compare, not the moves. On the device, Garry's Mod's borrower
spent 57-69 % of a core in memcmp and memmove (build 306).

Switching by moving copy-on-write views (tests/fixtures/cowmove.c, three processes taking turns, 1150 regions): at
fork the image goes once into a shared file (memfd); every process maps it privately, so writes are copied on first
write; a switch moves the outgoing process's mapping away and the incoming one's into place with mremap, page tables
and all, keeping the range it leaves mapped (MREMAP_DONTUNMAP), so no address range is ever free during a switch.

| Image | Pages each process writes between switches | Switch, native | Switch, qemu 10 | Private memory at the end |
|---|---|---|---|---|
| 256 MiB | 100 | 6.6 ms | 8.9 ms | 1 MiB |
| 1300 MiB | 2000 | 12.8 ms | 16.3 ms | 33 MiB |
| 1300 MiB | 20000 | 16.5 ms | | 306 MiB |
| 1300 MiB, 150 regions | 100 | 3.5 ms | 4.2 ms | 1 MiB |

Each process kept its own writes in every run. A switch costs two mremap calls (3-6 us each) for each contiguous run of
the image and grows a little with the pages mapped; it does not depend on the image size or on how far the images
diverged. A fork from a process that already wrote copies only what it wrote (pagemap tells its pages from the file's):
8 MiB in 16 ms, 78 MiB in 95 ms. Linux 6.17 and later move a range that mprotect split into several mappings in one
call, with or without MREMAP_DONTUNMAP (tests/fixtures/cowcheck.c). qemu 10 moves correctly but reports the range a
MREMAP_DONTUNMAP move leaves as unmapped (mincore); the host keeps it mapped.

Byte exchange strategies for comparison (native PC, 4 KiB pages, 1150 regions, tests/fixtures/swapbench.c):

| Image | Pages differing | scan (today) | track (write-protect, fault, swap noted pages) | remap (memfd per process) |
|---|---|---|---|---|
| 256 MiB | 100 | 11.1 ms | 1.2 ms | 3.4 ms |
| 1300 MiB | 100 | 54.6 ms | 1.9 ms | 3.3 ms |
| 1300 MiB | 2000 | 53.3 ms | 19.4 ms | 5.8 ms |
| 1300 MiB | 20000 | 55.5 ms | 171 ms | 10.9 ms |

## Options

1. Relocation (per-process address translation). Not viable: 64-bit guests and FEX's host-side state hold raw
   pointers. i386 guest data is already relocatable (per-process aperture), FEX's state is not.
2. Alternation between several images in one address space (generalising reply turns), with one of:
   - byte exchange with write tracking: cost grows with the divergence, and host system calls writing into
     write-protected pages fail with EFAULT;
   - one backing file per process mapped over the same addresses: no copy at a switch, a full copy at each fork and N
     full images in memory;
   - copy-on-write views moved into place: no copy at a switch, a fork copies what the forking process wrote (nothing
     on the device, where Mach VM copies on write), memory as on Linux with a real fork.
3. Hybrid: the fast path stays as it is for children that exec soon, the general model only for families that keep a
   non-exec child alive.

No single-address-space option runs two processes of one family at the same time: their private pages share
addresses. Processes of different families (exec'd) still run in parallel.

## Choice

Copy-on-write views moved into place, under a family scheduler:

- Memory: two host primitives, duplicate a range copy-on-write and move a range over another without leaving a hole.
  Linux: memfd mapped privately, mremap with MREMAP_FIXED and MREMAP_DONTUNMAP, pagemap to find what a process wrote.
  Darwin: mach_vm_remap with copy for the duplicate, without copy and VM_FLAGS_OVERWRITE for the move. FEX's code memory
  (core/jitpool.c) cannot be remapped on iOS and keeps the byte exchange.
- Scheduling: one image live per family, any number of members. A thread holds its process's image while it runs
  guest code and releases it while it waits; the image goes to a member with a runnable thread once every thread of
  the live member waits or its slice ends. Waits keep their state on the host side (fd readiness, futexes, timers,
  child exits, signals) and take the image back before they touch guest memory.
- Alongside: private futex keys per process, deadlock checks that count members which can still run.
- Hybrid: a child that execs before the parent needs to run costs one switch; nothing changes for processes that do
  not fork.

## Only the device can settle

Cost of mach_vm_remap moves and copy-on-write faults with 16 KiB pages; whether file-backed guest memory stays outside
the app's memory limit once copied on write; the byte exchange of the JIT pool under its dual mapping.
