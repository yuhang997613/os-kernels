# Layout — OS Kernels (Rust & C)

Annotated map of the repository. Paths marked **(locked)** are recorded in
`PROVENANCE.json` and hash-checked by `python verify.py`; they must not be
edited in place. Paths marked **(new)** were added by the 2026-11-25 review
and are repository metadata, outside the export manifest.

```
os-kernels/
├── .github/workflows/ci.yml      (new)  build/test CI: self-check, core, C tests, advisory kernel image
├── .gitattributes                       * -text, binary markers — bytes are stored exactly
├── .gitignore                           target/, __pycache__/, /build/, /dist/, *.log
├── Cargo.toml                    (new)  workspace root: members = ["weave-os-core"], excludes the kernel
├── Cargo.lock                    (new)  zero-dependency lockfile for weave-os-core 0.1.0
├── LICENSE                              MIT
├── Makefile                      (new)  verify · core · kernel · c-kernel · module · check
├── PROVENANCE.json               (locked) 65 file records: source path, source hash, export hash
├── README.md                     (new)  what/why/components/build matrix/quick start/limits/provenance
├── verify.py                            self-check: hashes, Python compile, README links
├── docs/
│   ├── ARCHITECTURE.md           (new)  boot ABI, core layers, service bridge, sched_class design
│   ├── REVIEW.md                 (new)  findings with severity + command ledger
│   └── LAYOUT.md                 (new)  this file
│
├── weave-os-core/                       hosted Rust OS core (stable, std, zero deps)
│   ├── Cargo.toml                (locked) package manifest; lib name weave_os_core
│   ├── src/
│   │   ├── lib.rs                (locked) module wiring + doc comment (Chinese)
│   │   ├── process.rs            (locked) ProcessState, Pcb, ProcessManager (pid 1 kthreadd, pid 2 init)
│   │   ├── memory.rs             (locked) VirtualMemory, Vma, NumaZone (48-bit, 4 KiB pages)
│   │   ├── scheduler.rs          (locked) PcuScheduler (5 policies), KuramotoMetaScheduler
│   │   ├── ipc.rs                (locked) WaveChannel, IpcRouter, Psi, 22-byte header
│   │   ├── syscall.rs            (locked) SyscallNumber 1–125, Arg, SyscallResult, dispatcher
│   │   ├── mt.rs                 (locked) MT19937, CPython-compatible seeding (+2 unit tests)
│   │   └── bin/
│   │       ├── scenario.rs       (locked) deterministic trace used as a parity oracle
│   │       └── serve.rs          (locked) stdin/stdout kernel service (one command per line)
│   └── tests/
│       └── kernel_parity.rs      (locked) 10 behaviour/parity tests
│
├── weave-os-kernel/                     freestanding x86_64 microkernel (nightly Rust)
│   ├── Cargo.toml                (locked) no_std bin, panic = "immediate-abort" profiles
│   ├── Makefile                  (locked) build/run/run-log — **broken as committed** (see REVIEW F-03)
│   ├── README.md                 (locked) component notes — 1 GiB/16 MiB and build-std mismatches
│   ├── boot.S                    (locked) multiboot header, long-mode transition, 16 MiB page tables
│   ├── linker.ld                 (locked) load at 0x100000, .boot first, discards notes/eh_frame
│   ├── x86_64-weaveos.json       (locked) custom target: os=none, static, no redzone, abort
│   └── src/
│       ├── main.rs               (locked) kmain, shell, Kuramoto pool, ksin/ksqrt, freestanding mem*
│       ├── idt.rs                (locked) IDT/PIC/PIT, TrapFrame, frame_switch, jitter stats
│       ├── io.rs                 (locked) port I/O, serial, VGA, rdtsc
│       └── kb.rs                 (locked) PS/2 keyboard IRQ + serial RX line editor
│
├── weave_os_kernel/                     original 32-bit C microkernel (i686, freestanding)
│   ├── Makefile                  (locked) gcc -m32 -ffreestanding -nostdlib; build/run/clean
│   ├── boot.S                    (locked) _start, GDT, IDT, 32-bit entry
│   ├── idt.c / idt.S             (locked) interrupt handlers + ctx_switch_asm
│   ├── kb.c                      (locked) PS/2 polling/keyboard
│   └── kmain.c                   (locked) console, PIT, round robin, shell, Kuramoto pool
│
└── kernel_module/                       Linux sched_class prototype (C) + Python tooling
    ├── Makefile                  (locked) obj-m: kuramoto_sched, tridomain_bridge, kuramoto_test
    │                                      targets: all/modules/clean/lint-text/compile/host-test/
    │                                      build-status/check
    ├── README.md                 (locked) component docs — stale build instructions (REVIEW F-07)
    ├── kuramoto_math.h/.c        (locked) Q16.16 math: 256-entry sin table, Euler step, r/ψ
    ├── kuramoto_sched.h/.c       (locked) sched_class hooks + phase runqueue; needs in-tree build
    ├── cpbl_kernel.h/.c          (locked) rbtree pattern table, injection, feedback, Lyapunov V
    ├── tridomain_bridge.h/.c     (locked) L1→L2→L3 pipeline + syscalls 100–105
    ├── test_module.c             (locked) self-test module (math + CPBL + hook/syscall tables)
    ├── qis_decoder.c             (locked) /proc/qis_rx + /proc/qis_info QIS v2.1 decoder (not in obj-m)
    ├── validate_kernel_module.py (locked) textual validator: 48 regex/structure checks
    ├── kernel_module_benchmark.py(locked) benchmark driver; projected numbers without root/headers
    ├── KERNEL_EVIDENCE_AUDIT.md  (locked) historical build/boot evidence and dead ends (2026-08)
    ├── ISA_AUDIT_v21.md          (locked) QIS ISA v2.1 audit
    ├── PERFORMANCE_IMPROVEMENTS.md (locked) performance notes
    ├── WAVELM_KURAMOTO_QIS.md    (locked) WaveLM/Kuramoto/QIS design note
    ├── host_tests/
    │   ├── kuramoto_math_host_test.c (locked) 23 assertions, real executable
    │   └── stub/linux/{bug,kernel,string,types}.h (locked) minimal kernel headers for the host build
    └── agent_os/                 (locked) adjacent agent-market prototype (NOT kernel scheduling)
        ├── README.md, taxonomy.py, artifacts.py, market.py, harness.py,
        ├── experiment.py, experiment3.py, admission.py, computer.py, __init__.py
        └── dsh/                  (locked) DSH profiles + local Ollama gateway
```

## Rules that follow from the layout

1. **PROVENANCE is the boundary.** 65 paths are immutable. Allowed edits in
   this repository are limited to `README.md`, `docs/*.md`, the root
   `Cargo.toml`/`Cargo.lock`, the root `Makefile`, and
   `.github/workflows/*.yml`. Anything else must go through a new export.
2. **`verify.py` is byte-exact.** `.gitattributes` sets `* -text` so checkout
   bytes match the hashes; do not let an editor rewrite line endings in
   provenance-covered files.
3. **Build outputs never live in the tree.** `target/` (cargo), `host_tests/
   kuramoto_math_host_test*`, `weave_os_kernel/*.o|*.elf|*.bin` and
   `kernel.bin` are ignored or cleaned by their Makefiles. `make clean-host`
   and `make -C weave_os_kernel clean` are the expected cleanup steps.
4. **One generated input is missing.** `kernel_state.h` is generated upstream
   and was not exported; this is the reason `kuramoto_sched.h` /
   `cpbl_kernel.h` cannot compile here (REVIEW F-04), not an intentional stub.
5. **Evidence lives next to the component it describes.** Historical audits
   are in `kernel_module/*.md`; current, reproducible evidence is in
   `docs/REVIEW.md` §4 and the README build matrix. Do not mix the two.
6. **`agent_os/` is separate.** It shares a directory with the kernel module
   but not its build, its tests, or its dependency model (it expects network
   endpoints). Treat it as an adjacent prototype.

## Where to start

| You want to… | Go to |
|---|---|
| Check the export is intact | `README.md` → Quick start → `python verify.py` |
| Understand the hosted kernel model | `weave-os-core/src/lib.rs`, then `docs/ARCHITECTURE.md` §5 |
| Drive the core from Python | `docs/ARCHITECTURE.md` §6 (`serve` protocol) |
| Read the scheduler control law | `weave-os-core/src/scheduler.rs`, `kernel_module/kuramoto_math.h` |
| Understand the boot path | `weave-os-kernel/boot.S` + `docs/ARCHITECTURE.md` §2 |
| Reproduce the working builds | `docs/REVIEW.md` §4, or `make core`, `make kernel`, `make module` |
| See what is *not* verified | `README.md` → Limitations, `docs/REVIEW.md` §2 |
