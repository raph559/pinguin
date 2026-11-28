(function () {
  "use strict";

  // ---- Theme toggle ----
  const root = document.documentElement;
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

  const savedTheme = (function () {
    try {
      return localStorage.getItem("pinguin-theme");
    } catch (_) {
      return null;
    }
  })();

  if (savedTheme === "dark" || savedTheme === "light") {
    applyTheme(savedTheme);
  } else if (window.matchMedia && window.matchMedia("(prefers-color-scheme: dark)").matches) {
    applyTheme("dark");
  } else {
    applyTheme("light");
  }

  if (themeBtn) {
    themeBtn.addEventListener("click", function () {
      const next = root.getAttribute("data-theme") === "dark" ? "light" : "dark";
      applyTheme(next);
      try {
        localStorage.setItem("pinguin-theme", next);
      } catch (_) {}
    });
  }

  // ---- Mobile menu ----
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

  // ---- Block Translator Inspector ----
  const EXAMPLES = {
    svc: {
      guest: "mov  x8, #64          // __NR_write\nsvc  #0               // Linux syscall trap",
      why: "Darwin traps svc #0x80 with XNU syscall numbers in x16, not Linux numbers in x8. Running Linux svc #0 raw terminates or invokes the wrong kernel call.",
      jit: "stp  x16, x17, [sp, #-16]!\nadr  x16, rec_svc    // MD_EXIT_SVC + next pc\nldr  x17, [x16]      // md_common_exit\nbr   x17             // save ctx -> md_syscall()"
    },
    tpidr: {
      guest: "mrs  x0, tpidr_el0    // read glibc TLS pointer",
      why: "Darwin uses TPIDR_EL0 and TPIDRRO_EL0 for its own libpthread thread-specific data. Reading or writing the hardware register directly collides with iOS.",
      jit: "mrs  x16, tpidrro_el0   // Darwin TSD base\nand  x16, x16, #~7\nldr  x16, [x16, #ctx_slot]\nldr  x0,  [x16, #OFF_TPIDR]"
    },
    x18: {
      guest: "add  x18, x18, #8     // guest uses x18 as GPR",
      why: "Apple's ARM64 ABI reserves x18 for the platform. Modifying x18 in userspace risks corruption across Darwin context switches and signal handlers.",
      jit: "// pick scratch x16 not referenced by insn\nldr  x16, [ctx, #OFF_X18]\nadd  x16, x16, #8       // a64_uses_x18() rewrite\nstr  x16, [ctx, #OFF_X18]"
    },
    adrp: {
      guest: "adrp x1, #0x4000      // relative to guest PC",
      why: "Translated code runs inside the 256 MiB JIT cache, gigabytes away from the original guest ELF mapping. Executing ADRP unmodified computes the wrong page.",
      jit: "movz x1, #0x0000      // materialize guest page\nmovk x1, #0x55a4, lsl #16\nmovk x1, #0x0001, lsl #32"
    },
    blr: {
      guest: "blr  x9               // indirect function call",
      why: "x9 holds a guest virtual address whose page is non-executable. The translator must resolve x9 to its JIT RX block without entering C on every call.",
      jit: "movz x30, #<ret_pc>   // set guest return address\nmov  x16, x9          // probe 4096-entry lock-free\nb    md_lookup        // md_lookup_table[(pc>>2)&4095]"
    },
    hostcall: {
      guest: "mov  x16, #42         // hostcall table index\nmov  x8,  #0x4d44     // MD_SYS_HOSTCALL\nsvc  #0               // guest libGLESv2 stub",
      why: "Linux AAPCS64 puts narrow stack arguments in 8-byte slots, while Darwin packs them tightly. Pinguin marshals the frame before calling ANGLE or Mesa.",
      jit: "// exits to md_hostcall(ctx):\n// 1. md_hostcall_frame(sig, gx, gd, gsp, darwin=1)\n// 2. md_hostcall_invoke(fn, &frame, ret)\n// 3. write x0/d0 back to guest ctx"
    }
  };

  const insnGuest = document.getElementById("insn-guest");
  const insnWhy = document.getElementById("insn-why");
  const insnJit = document.getElementById("insn-jit");
  const insnTabs = document.querySelectorAll(".insn-tab");

  function selectInsn(key) {
    const item = EXAMPLES[key];
    if (!item || !insnGuest || !insnWhy || !insnJit) return;
    insnGuest.textContent = item.guest;
    insnWhy.textContent = item.why;
    insnJit.textContent = item.jit;
    insnTabs.forEach(function (tab) {
      const active = tab.getAttribute("data-insn") === key;
      tab.classList.toggle("is-active", active);
      tab.setAttribute("aria-selected", String(active));
    });
  }

  insnTabs.forEach(function (tab) {
    tab.addEventListener("click", function () {
      selectInsn(tab.getAttribute("data-insn"));
    });
  });
  selectInsn("svc");

  // ---- Syscall Explorer (all 180 implemented Linux AArch64 syscalls) ----
  const SYSCALLS = [
    // Filesystem & I/O (52)
    [17, "getcwd", "fs"], [23, "dup", "fs"], [24, "dup3", "fs"], [25, "fcntl", "fs"],
    [29, "ioctl", "fs"], [32, "flock", "fs"], [33, "mknodat", "fs"], [34, "mkdirat", "fs"],
    [35, "unlinkat", "fs"], [36, "symlinkat", "fs"], [37, "linkat", "fs"], [38, "renameat", "fs"],
    [43, "statfs", "fs"], [44, "fstatfs", "fs"], [45, "truncate", "fs"], [46, "ftruncate", "fs"],
    [47, "fallocate", "fs"], [48, "faccessat", "fs"], [49, "chdir", "fs"], [50, "fchdir", "fs"],
    [52, "fchmod", "fs"], [53, "fchmodat", "fs"], [54, "fchownat", "fs"], [55, "fchown", "fs"],
    [56, "openat", "fs"], [57, "close", "fs"], [59, "pipe2", "fs"], [61, "getdents64", "fs"],
    [62, "lseek", "fs"], [63, "read", "fs"], [64, "write", "fs"], [65, "readv", "fs"],
    [66, "writev", "fs"], [67, "pread64", "fs"], [68, "pwrite64", "fs"], [71, "sendfile", "fs"],
    [72, "pselect6", "fs"], [73, "ppoll", "fs"], [78, "readlinkat", "fs"], [79, "newfstatat", "fs"],
    [80, "fstat", "fs"], [81, "sync", "fs"], [82, "fsync", "fs"], [83, "fdatasync", "fs"],
    [88, "utimensat", "fs"], [166, "umask", "fs"], [223, "fadvise64", "fs"], [276, "renameat2", "fs"],
    [279, "memfd_create", "fs"], [285, "copy_file_range", "fs"], [291, "statx", "fs"], [439, "faccessat2", "fs"],
    // Memory (12)
    [214, "brk", "mm"], [215, "munmap", "mm"], [216, "mremap", "mm"], [222, "mmap", "mm"],
    [226, "mprotect", "mm"], [227, "msync", "mm"], [228, "mlock", "mm"], [229, "munlock", "mm"],
    [230, "mlockall", "mm"], [231, "munlockall", "mm"], [232, "mincore", "mm"], [233, "madvise", "mm"],
    // Processes (9)
    [95, "waitid", "proc"], [129, "kill", "proc"], [154, "setpgid", "proc"], [155, "getpgid", "proc"],
    [156, "getsid", "proc"], [157, "setsid", "proc"], [221, "execve", "proc"], [260, "wait4", "proc"],
    [281, "execveat", "proc"],
    // Threads (5)
    [98, "futex", "thread"], [130, "tkill", "thread"], [131, "tgkill", "thread"], [220, "clone", "thread"],
    [435, "clone3", "thread"],
    // Signals (7)
    [132, "sigaltstack", "signal"], [133, "rt_sigsuspend", "signal"], [134, "rt_sigaction", "signal"],
    [135, "rt_sigprocmask", "signal"], [136, "rt_sigpending", "signal"], [137, "rt_sigtimedwait", "signal"],
    [139, "rt_sigreturn", "signal"],
    // Networking (18)
    [198, "socket", "net"], [199, "socketpair", "net"], [200, "bind", "net"], [201, "listen", "net"],
    [202, "accept", "net"], [203, "connect", "net"], [204, "getsockname", "net"], [205, "getpeername", "net"],
    [206, "sendto", "net"], [207, "recvfrom", "net"], [208, "setsockopt", "net"], [209, "getsockopt", "net"],
    [210, "shutdown", "net"], [211, "sendmsg", "net"], [212, "recvmsg", "net"], [242, "accept4", "net"],
    [243, "recvmmsg", "net"], [269, "sendmmsg", "net"],
    // Polling (9)
    [19, "eventfd2", "poll"], [20, "epoll_create1", "poll"], [21, "epoll_ctl", "poll"], [22, "epoll_pwait", "poll"],
    [26, "inotify_init1", "poll"], [27, "inotify_add_watch", "poll"], [28, "inotify_rm_watch", "poll"],
    [436, "close_range", "poll"], [441, "epoll_pwait2", "poll"],
    // SysV IPC (8)
    [190, "semget", "ipc"], [191, "semctl", "ipc"], [192, "semtimedop", "ipc"], [193, "semop", "ipc"],
    [194, "shmget", "ipc"], [195, "shmctl", "ipc"], [196, "shmat", "ipc"], [197, "shmdt", "ipc"],
    // Timers (7)
    [102, "getitimer", "timer"], [103, "setitimer", "timer"], [107, "timer_create", "timer"],
    [108, "timer_gettime", "timer"], [109, "timer_getoverrun", "timer"], [110, "timer_settime", "timer"],
    [111, "timer_delete", "timer"],
    // Timerfd (4)
    [85, "timerfd_create", "timerfd"], [86, "timerfd_settime", "timerfd"], [87, "timerfd_gettime", "timerfd"],
    [264, "name_to_handle_at", "timerfd"],
    // Misc, Identity, Time, Scheduling (49)
    [93, "exit", "misc"], [94, "exit_group", "misc"], [96, "set_tid_address", "misc"],
    [99, "set_robust_list", "misc"], [100, "get_robust_list", "misc"], [101, "nanosleep", "misc"],
    [113, "clock_gettime", "misc"], [114, "clock_getres", "misc"], [115, "clock_nanosleep", "misc"],
    [119, "sched_setscheduler", "misc"], [120, "sched_getscheduler", "misc"], [121, "sched_getparam", "misc"],
    [122, "sched_setaffinity", "misc"], [123, "sched_getaffinity", "misc"], [124, "sched_yield", "misc"],
    [140, "setpriority", "misc"], [141, "getpriority", "misc"], [143, "setregid", "misc"],
    [144, "setgid", "misc"], [145, "setreuid", "misc"], [146, "setuid", "misc"],
    [147, "setresuid", "misc"], [148, "getresuid", "misc"], [149, "setresgid", "misc"],
    [150, "getresgid", "misc"], [151, "setfsuid", "misc"], [152, "setfsgid", "misc"],
    [153, "times", "misc"], [158, "getgroups", "misc"], [159, "setgroups", "misc"],
    [160, "uname", "misc"], [163, "getrlimit", "misc"], [164, "setrlimit", "misc"],
    [165, "getrusage", "misc"], [167, "prctl", "misc"], [168, "getcpu", "misc"],
    [169, "gettimeofday", "misc"], [172, "getpid", "misc"], [173, "getppid", "misc"],
    [174, "getuid", "misc"], [175, "geteuid", "misc"], [176, "getgid", "misc"],
    [177, "getegid", "misc"], [178, "gettid", "misc"], [179, "sysinfo", "misc"],
    [261, "prlimit64", "misc"], [278, "getrandom", "misc"], [283, "membarrier", "misc"],
    [293, "rseq", "misc"]
  ].sort(function (a, b) { return a[0] - b[0]; });

  const CATEGORIES = [
    ["all", "All"],
    ["fs", "Filesystem"],
    ["misc", "Misc & Time"],
    ["net", "Networking"],
    ["mm", "Memory"],
    ["poll", "Polling"],
    ["proc", "Processes"],
    ["ipc", "SysV IPC"],
    ["signal", "Signals"],
    ["timer", "Timers"],
    ["thread", "Threads"],
    ["timerfd", "Timerfd"]
  ];

  const filterBar = document.getElementById("syscall-filters");
  const scrollWrap = document.getElementById("syscall-scroll");
  const grid = document.getElementById("syscall-grid");
  const searchInput = document.getElementById("syscall-search");
  const countEl = document.getElementById("syscall-count");
  const emptyEl = document.getElementById("syscall-empty");
  const resetBtn = document.getElementById("syscall-reset");

  let activeCat = "all";

  function countFor(cat) {
    if (cat === "all") return SYSCALLS.length;
    return SYSCALLS.filter(function (s) { return s[2] === cat; }).length;
  }

  function renderFilters() {
    if (!filterBar) return;
    filterBar.innerHTML = "";
    CATEGORIES.forEach(function (pair) {
      const btn = document.createElement("button");
      btn.type = "button";
      btn.className = "filter-btn" + (pair[0] === activeCat ? " is-active" : "");
      btn.textContent = pair[1] + " (" + countFor(pair[0]) + ")";
      btn.addEventListener("click", function () {
        activeCat = pair[0];
        renderFilters();
        renderSyscalls();
      });
      filterBar.appendChild(btn);
    });
  }

  function renderSyscalls() {
    if (!grid || !countEl || !emptyEl) return;
    const q = (searchInput ? searchInput.value : "").trim().toLowerCase();
    const matches = SYSCALLS.filter(function (item) {
      if (activeCat !== "all" && item[2] !== activeCat) return false;
      if (!q) return true;
      return item[1].toLowerCase().includes(q) || String(item[0]).includes(q);
    });

    countEl.textContent = matches.length + " / " + SYSCALLS.length + " syscalls";
    grid.innerHTML = "";

    if (matches.length === 0) {
      if (scrollWrap) scrollWrap.hidden = true;
      emptyEl.hidden = false;
      return;
    }

    if (scrollWrap) scrollWrap.hidden = false;
    emptyEl.hidden = true;
    const frag = document.createDocumentFragment();
    matches.forEach(function (item) {
      const div = document.createElement("div");
      div.className = "syscall-item";

      const left = document.createElement("span");
      left.className = "syscall-name";
      left.textContent = item[1];

      const nr = document.createElement("span");
      nr.className = "syscall-nr";
      nr.textContent = "#" + item[0];

      div.appendChild(left);
      div.appendChild(nr);
      frag.appendChild(div);
    });
    grid.appendChild(frag);
  }

  if (searchInput) {
    searchInput.addEventListener("input", renderSyscalls);
  }
  if (resetBtn) {
    resetBtn.addEventListener("click", function () {
      activeCat = "all";
      if (searchInput) searchInput.value = "";
      renderFilters();
      renderSyscalls();
    });
  }

  renderFilters();
  renderSyscalls();

  // ---- Guide Tabs ----
  const guideTabs = document.querySelectorAll(".guide-tab");
  const guidePanels = document.querySelectorAll(".guide-panel");

  guideTabs.forEach(function (tab) {
    tab.addEventListener("click", function () {
      const target = tab.getAttribute("data-tab");
      guideTabs.forEach(function (t) {
        const active = t === tab;
        t.classList.toggle("is-active", active);
        t.setAttribute("aria-selected", String(active));
      });
      guidePanels.forEach(function (panel) {
        panel.hidden = panel.id !== "guide-panel-" + target;
      });
    });
  });

  // ---- Copy buttons ----
  document.querySelectorAll(".copy-btn").forEach(function (btn) {
    btn.addEventListener("click", function () {
      const id = btn.getAttribute("data-copy");
      const codeEl = id ? document.getElementById(id) : null;
      if (!codeEl) return;
      const text = codeEl.textContent || "";
      const finish = function () {
        btn.textContent = "Copied";
        setTimeout(function () { btn.textContent = "Copy"; }, 1600);
      };
      if (navigator.clipboard && navigator.clipboard.writeText) {
        navigator.clipboard.writeText(text).then(finish, finish);
      } else {
        finish();
      }
    });
  });
})();
