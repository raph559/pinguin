(function () {
  "use strict";

  const root = document.documentElement;

  // Theme
  const themeBtn = document.getElementById("theme-toggle");
  const themeLabel = themeBtn ? themeBtn.querySelector(".theme-label") : null;

  function applyTheme(theme) {
    root.setAttribute("data-theme", theme);
    if (themeBtn && themeLabel) {
      const isDark = theme === "dark";
      themeBtn.setAttribute("aria-pressed", String(isDark));
      themeLabel.textContent = isDark ? "Light" : "Dark";
    }
  }

  applyTheme(root.getAttribute("data-theme") === "dark" ? "dark" : "light");

  if (themeBtn) {
    themeBtn.addEventListener("click", function () {
      const next = root.getAttribute("data-theme") === "dark" ? "light" : "dark";
      applyTheme(next);
      try {
        localStorage.setItem("pinguin-theme", next);
      } catch (_) {}
    });
  }

  // Mobile menu
  const menuBtn = document.getElementById("menu-toggle");
  const mobileNav = document.getElementById("mobile-nav");

  if (menuBtn && mobileNav) {
    menuBtn.addEventListener("click", function () {
      const expanded = menuBtn.getAttribute("aria-expanded") === "true";
      menuBtn.setAttribute("aria-expanded", String(!expanded));
      mobileNav.hidden = expanded;
    });
    mobileNav.querySelectorAll("a").forEach(function (link) {
      link.addEventListener("click", function () {
        menuBtn.setAttribute("aria-expanded", "false");
        mobileNav.hidden = true;
      });
    });
  }

  // Translation figure
  const WHY = {
    adrp: {
      title: "adrp x1, 0x4000",
      text: "Translated code runs inside the dual-mapped JIT cache, gigabytes away from the original guest ELF mapping. Executing ADRP unmodified computes the wrong page, so the translator materializes the guest page address as constants."
    },
    tpidr: {
      title: "mrs x2, tpidr_el0",
      text: "Darwin uses TPIDR_EL0 and TPIDRRO_EL0 for its own libpthread thread-specific data. Reading or writing the hardware register directly collides with iOS, so the guest value lives in the per-thread pinguin_ctx."
    },
    svc: {
      title: "svc #0",
      text: "Darwin traps svc #0x80 with XNU syscall numbers in x16, not Linux numbers in x8. Running Linux svc #0 raw terminates or invokes the wrong kernel call, so the block exits to pinguin_syscall() with the guest context saved."
    },
    blr: {
      title: "blr x9",
      text: "x9 holds a guest virtual address whose page is non-executable. The translator sets the guest return address and resolves x9 through a lock-free direct-mapped lookup table (2^20 slots) to its JIT block, without entering C on every call."
    }
  };

  const rows = document.querySelectorAll(".xrow.is-rewrite");
  const whyTitle = document.getElementById("why-title");
  const whyText = document.getElementById("why-text");

  function selectInsn(key) {
    const item = WHY[key];
    if (!item || !whyTitle || !whyText) return;
    whyTitle.textContent = item.title;
    whyText.textContent = item.text;
    rows.forEach(function (row) {
      row.setAttribute("aria-pressed", String(row.getAttribute("data-insn") === key));
    });
  }

  rows.forEach(function (row) {
    row.addEventListener("click", function () {
      selectInsn(row.getAttribute("data-insn"));
    });
  });
  selectInsn("svc");

  // Syscall index, grouped by source file as in docs/syscalls.md
  const GROUPS = [
    {
      name: "Files and I/O",
      file: "sys_fs.c",
      calls: [[5, "setxattr"], [6, "lsetxattr"], [7, "fsetxattr"], [8, "getxattr"], [9, "lgetxattr"],
        [10, "fgetxattr"], [11, "listxattr"], [12, "llistxattr"], [13, "flistxattr"],
        [14, "removexattr"], [15, "lremovexattr"], [16, "fremovexattr"], [17, "getcwd"], [23, "dup"],
        [24, "dup3"], [25, "fcntl"], [29, "ioctl"], [32, "flock"], [33, "mknodat"], [34, "mkdirat"],
        [35, "unlinkat"], [36, "symlinkat"], [37, "linkat"], [38, "renameat"], [43, "statfs"],
        [44, "fstatfs"], [45, "truncate"], [46, "ftruncate"], [47, "fallocate"], [48, "faccessat"],
        [49, "chdir"], [50, "fchdir"], [52, "fchmod"], [53, "fchmodat"], [54, "fchownat"],
        [55, "fchown"], [56, "openat"], [57, "close"], [59, "pipe2"], [61, "getdents64"], [62, "lseek"],
        [63, "read"], [64, "write"], [65, "readv"], [66, "writev"], [67, "pread64"], [68, "pwrite64"],
        [69, "preadv"], [70, "pwritev"], [71, "sendfile"], [72, "pselect6"], [73, "ppoll"],
        [78, "readlinkat"], [79, "newfstatat"], [80, "fstat"], [81, "sync"], [82, "fsync"],
        [83, "fdatasync"], [88, "utimensat"], [166, "umask"], [223, "fadvise64"], [276, "renameat2"],
        [279, "memfd_create"], [285, "copy_file_range"], [286, "preadv2"], [287, "pwritev2"],
        [291, "statx"], [437, "openat2"], [439, "faccessat2"]]
    },
    {
      name: "Identity, time and scheduling",
      file: "sys_misc.c",
      calls: [[92, "personality"], [93, "exit"], [94, "exit_group"], [96, "set_tid_address"],
        [99, "set_robust_list"], [100, "get_robust_list"], [101, "nanosleep"], [113, "clock_gettime"],
        [114, "clock_getres"], [115, "clock_nanosleep"], [119, "sched_setscheduler"],
        [120, "sched_getscheduler"], [121, "sched_getparam"], [122, "sched_setaffinity"],
        [123, "sched_getaffinity"], [124, "sched_yield"], [125, "sched_get_priority_max"],
        [126, "sched_get_priority_min"], [140, "setpriority"], [141, "getpriority"], [143, "setregid"],
        [144, "setgid"], [145, "setreuid"], [146, "setuid"], [147, "setresuid"], [148, "getresuid"],
        [149, "setresgid"], [150, "getresgid"], [151, "setfsuid"], [152, "setfsgid"], [153, "times"],
        [158, "getgroups"], [159, "setgroups"], [160, "uname"], [163, "getrlimit"], [164, "setrlimit"],
        [165, "getrusage"], [167, "prctl"], [168, "getcpu"], [169, "gettimeofday"], [172, "getpid"],
        [173, "getppid"], [174, "getuid"], [175, "geteuid"], [176, "getgid"], [177, "getegid"],
        [178, "gettid"], [179, "sysinfo"], [261, "prlimit64"], [272, "kcmp"], [278, "getrandom"],
        [283, "membarrier"], [293, "rseq"], [444, "landlock_create_ruleset"], [445, "landlock_add_rule"],
        [446, "landlock_restrict_self"]]
    },
    {
      name: "Sockets",
      file: "sys_net.c",
      calls: [[198, "socket"], [199, "socketpair"], [200, "bind"], [201, "listen"], [202, "accept"],
        [203, "connect"], [204, "getsockname"], [205, "getpeername"], [206, "sendto"], [207, "recvfrom"],
        [208, "setsockopt"], [209, "getsockopt"], [210, "shutdown"], [211, "sendmsg"], [212, "recvmsg"],
        [242, "accept4"], [243, "recvmmsg"], [269, "sendmmsg"]]
    },
    {
      name: "Virtual memory",
      file: "sys_mm.c",
      calls: [[214, "brk"], [215, "munmap"], [216, "mremap"], [222, "mmap"], [226, "mprotect"],
        [227, "msync"], [228, "mlock"], [229, "munlock"], [230, "mlockall"], [231, "munlockall"],
        [232, "mincore"], [233, "madvise"], [270, "process_vm_readv"], [271, "process_vm_writev"]]
    },
    {
      name: "Timers and timerfd",
      file: "sys_timer.c, sys_timerfd.c",
      calls: [[85, "timerfd_create"], [86, "timerfd_settime"], [87, "timerfd_gettime"],
        [102, "getitimer"], [103, "setitimer"], [107, "timer_create"], [108, "timer_gettime"],
        [109, "timer_getoverrun"], [110, "timer_settime"], [111, "timer_delete"],
        [264, "name_to_handle_at"]]
    },
    {
      name: "Polling, epoll and inotify",
      file: "sys_poll.c",
      calls: [[19, "eventfd2"], [20, "epoll_create1"], [21, "epoll_ctl"], [22, "epoll_pwait"],
        [26, "inotify_init1"], [27, "inotify_add_watch"], [28, "inotify_rm_watch"],
        [436, "close_range"], [441, "epoll_pwait2"]]
    },
    {
      name: "Processes and exec",
      file: "sys_proc.c",
      calls: [[95, "waitid"], [129, "kill"], [154, "setpgid"], [155, "getpgid"], [156, "getsid"],
        [157, "setsid"], [221, "execve"], [260, "wait4"], [281, "execveat"]]
    },
    {
      name: "SysV IPC",
      file: "sys_ipc.c",
      calls: [[190, "semget"], [191, "semctl"], [192, "semtimedop"], [193, "semop"], [194, "shmget"],
        [195, "shmctl"], [196, "shmat"], [197, "shmdt"]]
    },
    {
      name: "Signals",
      file: "sys_signal.c",
      calls: [[132, "sigaltstack"], [133, "rt_sigsuspend"], [134, "rt_sigaction"],
        [135, "rt_sigprocmask"], [136, "rt_sigpending"], [137, "rt_sigtimedwait"],
        [138, "rt_sigqueueinfo"], [139, "rt_sigreturn"], [240, "rt_tgsigqueueinfo"]]
    },
    {
      name: "Threads and futex",
      file: "sys_thread.c",
      calls: [[98, "futex"], [130, "tkill"], [131, "tgkill"], [220, "clone"], [435, "clone3"],
        [449, "futex_waitv"]]
    }
  ];

  const TOTAL = GROUPS.reduce(function (n, g) { return n + g.calls.length; }, 0);

  const indexEl = document.getElementById("syscall-index");
  const searchInput = document.getElementById("syscall-search");
  const countEl = document.getElementById("syscall-count");
  const emptyEl = document.getElementById("syscall-empty");
  const resetBtn = document.getElementById("syscall-reset");

  function nameNode(name, q) {
    const span = document.createElement("span");
    const at = q ? name.indexOf(q) : -1;
    if (at < 0) {
      span.textContent = name;
      return span;
    }
    const mark = document.createElement("mark");
    mark.textContent = name.slice(at, at + q.length);
    span.append(name.slice(0, at), mark, name.slice(at + q.length));
    return span;
  }

  function renderIndex() {
    if (!indexEl) return;
    const q = (searchInput ? searchInput.value : "").trim().toLowerCase();
    const frag = document.createDocumentFragment();
    let shown = 0;

    GROUPS.forEach(function (group) {
      const calls = group.calls
        .filter(function (c) { return !q || c[1].includes(q) || String(c[0]) === q || String(c[0]).startsWith(q); })
        .sort(function (a, b) { return a[1] < b[1] ? -1 : 1; });
      if (calls.length === 0) return;
      shown += calls.length;

      const section = document.createElement("section");
      section.className = "group";

      const head = document.createElement("div");
      const h3 = document.createElement("h3");
      h3.textContent = group.name;
      const meta = document.createElement("p");
      meta.className = "group-meta";
      const file = document.createElement("code");
      file.textContent = group.file;
      meta.append(String(group.calls.length) + " in ", file);
      head.append(h3, meta);

      const ul = document.createElement("ul");
      calls.forEach(function (c) {
        const li = document.createElement("li");
        const nr = document.createElement("span");
        nr.className = "nr";
        nr.textContent = String(c[0]);
        li.append(nameNode(c[1], q), nr);
        ul.appendChild(li);
      });

      section.append(head, ul);
      frag.appendChild(section);
    });

    indexEl.replaceChildren(frag);
    if (countEl) {
      countEl.textContent = q ? shown + " of " + TOTAL + " match" : TOTAL + " syscalls";
    }
    if (emptyEl) emptyEl.hidden = shown !== 0;
  }

  if (searchInput) searchInput.addEventListener("input", renderIndex);
  if (resetBtn) {
    resetBtn.addEventListener("click", function () {
      if (searchInput) {
        searchInput.value = "";
        searchInput.focus();
      }
      renderIndex();
    });
  }
  renderIndex();

  // Guide tabs
  const tabs = document.querySelectorAll(".tab");
  const panels = document.querySelectorAll(".panel");

  function selectTab(tab) {
    const target = tab.getAttribute("data-tab");
    tabs.forEach(function (t) {
      const active = t === tab;
      t.classList.toggle("is-active", active);
      t.setAttribute("aria-selected", String(active));
      t.tabIndex = active ? 0 : -1;
    });
    panels.forEach(function (panel) {
      panel.hidden = panel.id !== "guide-panel-" + target;
    });
  }

  tabs.forEach(function (tab, i) {
    tab.tabIndex = i === 0 ? 0 : -1;
    tab.addEventListener("click", function () { selectTab(tab); });
    tab.addEventListener("keydown", function (e) {
      if (e.key !== "ArrowRight" && e.key !== "ArrowLeft") return;
      const next = tabs[(i + (e.key === "ArrowRight" ? 1 : tabs.length - 1)) % tabs.length];
      selectTab(next);
      next.focus();
    });
  });

  // Copy buttons
  document.querySelectorAll(".copy-btn").forEach(function (btn) {
    btn.addEventListener("click", function () {
      const id = btn.getAttribute("data-copy");
      const codeEl = id ? document.getElementById(id) : null;
      if (!codeEl || !navigator.clipboard) return;
      navigator.clipboard.writeText(codeEl.textContent || "").then(function () {
        btn.textContent = "Copied";
        setTimeout(function () { btn.textContent = "Copy"; }, 1600);
      }, function () {
        btn.textContent = "Copy failed";
        setTimeout(function () { btn.textContent = "Copy"; }, 2000);
      });
    });
  });
})();
