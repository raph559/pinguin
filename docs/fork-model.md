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

## Prototype

Two stages, both opt-in on the same binary so the published path stays the reference:

- `PINGUIN_NATIVE_FORK_VIEWS=1` (core/procs.c): the views replace the byte exchange inside today's reply turns. One
  parent, one borrower at a time, as before.
- `PINGUIN_NATIVE_FAMILY=1` (core/family.c): the family scheduler. A fork no longer freezes the parent: the parent's
  memory goes into a file once, every member maps it privately, and the views of the member whose thread needs the
  memory are moved into place. Threads release the memory in their waits (`pinguin_signal_interrupt_check`, which every
  wait of the layer goes through, and before their first block) and take it back before touching guest memory: at the
  end of each wait helper (host fd waits, pipes, poll, select, epoll, sleeps, signal waits, wait4) and after every
  system call. A member that has had the memory 20 ms while another waits gives it up at its next safe point.
  Private futex keys name the process's memory.

What stays shared, by kind of page:

| Pages | After a fork |
|---|---|
| Private and writable (heap, stacks, data, anonymous memory kept in a file), and whatever shares a host page with it | a view per member, copied on write |
| Private and not writable at fork (code, read-only data, PROT_NONE reservations), in host pages of their own | one host mapping for the family until a member gives part of it write access; those host pages then become a view per member, the others keeping the old protection |
| Shared (MAP_SHARED files and anonymous memory, SysV segments) | one host mapping, as on Linux |
| FEX's code memory (core/jitpool.c) | the member in place's bytes; the others' are copies, swapped at each switch |

No member unmaps a shared host mapping while another member still uses it. A protection change without write access on
a private range still shared as one host mapping (making code PROT_NONE, say) applies to every member that shares it.

Views are whole host pages. A region is moved, mapped and protected as a whole, and a host with 16 KiB pages does that
only with whole host pages, while a 32-bit program packs its read-only GOT, its data and its .bss 4 KiB apart. A fork
therefore sorts p's memory by host page: a host page holding private writable memory and no shared memory is part of a
view, with whatever else it holds; the other host pages p maps are one mapping for the family. Each member's protection
of a host page in a view is the union of what it maps there, as the layer does outside a family: a 4 KiB PROT_NONE
range beside writable data stays readable for the host. A member giving memory back (munmap, exec, exit) touches only
what is its alone: its view in place gives way to a placeholder of the view's range, its own memory goes as whole
host pages, and what the others still use stays as it is. The PC's 16 KiB layer runs on a 4 KiB kernel, which would
take smaller ranges: the family counts regions not on whole host pages in its summary (none in the tests below).

Rules every wait must follow: no guest memory between giving the memory up and taking it back. ppoll and epoll work
on copies of the guest's arrays for that reason; a pipe read goes through a copy when its wait gave the memory up.

When a family ends, the remaining member keeps its views in place for its next fork, with one descriptor per file of
the family: a range found again is given to the child as a view of the same file plus the pages written since. A file
is taken again only if at least half of it is used again, and new memory never goes into such a file, so dead space
stays below live space. A range is dropped as a whole as soon as its mappings change (unmap, a new mapping, madvise).

Limits of the prototype: run on Linux only (Darwin's primitives are sketched below); FEX's code memory is copied byte
by byte at each switch; the break room and the low aperture of a member that ends before the others stay reserved
until the family ends; a protection change without write access on a range still shared as one mapping reaches every
member that shares it; a switch moves every region of the member (about 250 moves and 35 ms for window32's family).

### Measured (qemu 10, 16 KiB pages, same tests on native Linux, the published engine d1941972 and the prototype)

| Test | Linux | d1941972 | Prototype (family) |
|---|---|---|---|
| Zygote chain, 1 and 2 renderers, window relay, zygote pipe, SIGTERM and reap, 16 and 4 KiB | 32/32 | one-renderer cases fail, two renderers block | 32/32 |
| famtest: 3 children and a grandchild alive, 160 answers | 0.059 ms a round trip | blocks (cut at 285 s) | 1.25 ms (12.1 ms at worst), 331 switches in 57 ms |
| Socket round trip, 256 MiB parent heap | 0.065 ms | 724 ms | 1.11 ms |
| The same after the child wrote 128 MiB of it | | 420 ms | 1.97 ms |
| CPU for those 20 round trips (whole run) | | 17.1 + 1.0 s | 3.0 + 0.9 s |
| Peak memory of that run (engine process) | | 737 MB | 474 MB |
| fork then exec, 256 MiB heap | 6.2 ms | 424 ms | 275-281 ms (family off: 472 ms) |
| vfork then exec (subprocess) | 0.5 ms | 95.5 ms | 103.3 ms (family off: 98.7 ms) |
| Parent and child waiting forever on host sockets: CPU over 10 s | 0 | ends it with EDEADLK | 10 ms |

Fork tests (bash, mm, threads, signals, robustness): 48/48 with the family off; 36/48 with it on at 4 and 16 KiB. The 12
left check the reply-turn model itself: its log lines, and EDEADLK where a child waits for a parent that only waits for
it, which Linux leaves hanging and the family now does too (a pipe deadlock inside the layer is still reported). A
fork from a member copies its whole memory into the family's file each time a family forms (fork then exec: 270 MiB per
fork here); keeping the file from one fork to the next would leave only what was written since.

### Darwin (sketch, not run on a device)

The family already holds whole host pages (above), which is what Mach VM can move. What changes is how a view is made
and moved:

| Linux | Darwin |
|---|---|
| memfd, written once at fork; each member's view a private mapping of it | not needed: mach_vm_remap with copy=TRUE gives the child a copy-on-write duplicate of the range, the kernel's own fork semantics, in time proportional to its map entries |
| pagemap: the pages a member wrote since the file was written | not needed with copy=TRUE |
| mremap(MREMAP_FIXED, MREMAP_DONTUNMAP): move a view in or out | mach_vm_remap(copy=FALSE, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE) to the destination, then a fresh PROT_NONE reservation over the source |
| mprotect per host page | the same |

Views kept for the next fork (cc727f4) and their files (4dd2900) are Linux's answer to the cost of the copy into the
file; with copy-on-write duplicates the next fork costs the remap only, and nothing needs keeping.

The probe (core/family.c) checks these on pages of its own before anything relies on them: copy-on-write copies of
anonymous memory, of shared file memory (the layer's memory files) and of private file memory, written on both sides
before and after the other; twenty switches of two members' views, each writing between moves, and that a moved-from
range keeps none of what was written there; what a copy costs the process and that unmapping gives it back; copies and
switches over 120 regions laid out like window32's family. It writes "PINGUIN family probe: ..." lines to the session
log and does not claim anything about compressed or swapped pages, which it cannot make happen. On the PC it passes
in 0.3-0.4 s at 4 and 16 KiB; a switch of the 120 regions takes about 1 ms there, against 30-40 ms for the real
family's switches, whose time goes elsewhere than in moves.

One build serves both steps on a device:

| Environment | What happens |
|---|---|
| neither variable | nothing changes |
| PINGUIN_NATIVE_FAMILY_PROBE=1 | the probe runs at the start of the first program and only reports |
| PINGUIN_NATIVE_FAMILY=1 | on Darwin the probe runs first; a family forms only if it passed, else the failure is logged and forks keep the reply turns |
| PINGUIN_NATIVE_FAMILY_PROBE=require (or fail, which forces the failure) | the same rule on any host, to check the way back on the PC |

pinguin_native_family_probe(log_fd) runs it from the host app; pinguin-linux --family-probe on the PC.

To prove on a device before turning it on by default:
- copy=TRUE duplicates of ranges backed by the layer's memory files (core/filemem.c) and of anonymous memory keep
  copy-on-write semantics both ways, including pages compressed or swapped;
- a copy=FALSE remap followed by a reservation over the source leaves exactly one owner of the pages, and the
  destination's overwrite is atomic for threads of other members (they are stopped or waiting, as on Linux);
- FEX's code memory is not moved but exchanged by bytes (core/jitpool.c), so its executable alias stays as StikDebug
  made it: to confirm with the exchange's cost;
- the cost of a switch with the window32 family's 120 regions (on the PC 35 ms, 250 moves).

## Only the device can settle

Cost of mach_vm_remap moves and copy-on-write faults with 16 KiB pages; whether file-backed guest memory stays outside
the app's memory limit once copied on write; the byte exchange of the JIT pool under its dual mapping.
