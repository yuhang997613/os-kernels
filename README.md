# OS Kernels (Rust & C)

[![CI](https://github.com/yuhang997613/os-kernels/actions/workflows/ci.yml/badge.svg)](https://github.com/yuhang997613/os-kernels/actions/workflows/ci.yml) [![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

> One repository, one subproject — part of a [29-repository research portfolio](https://github.com/yuhang997613?tab=repositories).

Two bare-metal microkernels, a hosted Rust OS core, a Linux `sched_class`
prototype, and the Python tooling that tests them — extracted from the
WeaveSummer monorepo.

This is a research repository, not a production kernel. It exists to make
three claims checkable:

1. A 32-bit C microkernel (`weave_os_kernel`) and a freestanding 64-bit Rust
   port (`weave-os-kernel`) boot and schedule tasks on real hardware/QEMU.
2. The process/scheduler/memory/IPC/syscall semantics of the Python Weave
   kernel can be reproduced in stable Rust (`weave-os-core`) with the same
   observable decisions, verified by tests and a deterministic scenario dump.
3. A Kuramoto-oscillator `sched_class` and a tri-domain (L1/L2/L3) bridge can
   be expressed as Linux kernel C — with the caveat that Linux does not export
   the `sched_class` internals it needs, so it only builds in-tree.

Everything below was measured on 2026-11-25 in this checkout. Commands are
quoted with their exit codes, and the build matrix separates *verified* from
*configured but unverified*. Nothing here is inferred to work because it
"should".

## What is in here

| Component | Language | What it is |
|---|---|---|
| `weave-os-core/` | Rust (hosted, stable) | OS core library: PCB/process manager, 48-bit virtual memory with VMAs, PCU + Kuramoto meta-scheduler, wave-field IPC, syscall dispatcher, CPython-compatible MT19937. Ships two binaries: `scenario` (deterministic dump) and `serve` (line-protocol kernel service for Python frontends). |
| `weave-os-kernel/` | Rust (`no_std`, nightly) | Freestanding x86_64 microkernel: multiboot → long mode, serial + VGA console, IDT/PIC/PIT (1 kHz), full-frame preemptive round-robin over 4 tasks, PS/2 keyboard shell, 4-process Kuramoto oscillator pool. |
| `weave_os_kernel/` | C + GNU as (i686) | The original 32-bit microkernel that `weave-os-kernel` ports: same boot path, console, PIT, scheduler and Kuramoto pool, built with `gcc -m32 -ffreestanding -nostdlib`. |
| `kernel_module/` | C (Linux kbuild) + Python tooling | Kuramoto `sched_class` port, CPBL learning core, Tri-Domain Bridge (syscalls 100–105), QIS v2.1 `/proc` decoder, a host-side fixed-point math test, a textual validator, a benchmark driver, and an unrelated `agent_os/` experiment harness. |

65 files, 434,901 bytes are recorded in `PROVENANCE.json`.

## Why it exists

- **Portability evidence.** `weave-os-core` is a behaviour-aligned port of the
  Python `weave_summer_os/kernel` modules. Its parity tests and `scenario`
  binary are the oracle the Python side is compared against; MT19937 is
  bit-exact against CPython `random.seed(42)`.
- **Scheduler research.** The Kuramoto scheduler treats tasks as coupled
  oscillators (`dθᵢ/dt = ωᵢ + (K/N)Σⱼ sin(θⱼ−θᵢ)`); the order parameter `r`
  is both the scheduling signal and the CPBL Lyapunov variable (`V = (1−r)²`).
  The C module is the kernel-space exploration of that idea.
- **A service seam.** `serve` lets a Python process own policy/telemetry while
  the kernel state machine runs in Rust, over a dead-simple stdin/stdout
  protocol instead of FFI or a daemon.

## Kernel components

### 1. `weave-os-core` — hosted OS core (stable Rust)

Six modules, no external crates:

| Module | Contents | Invariant |
|---|---|---|
| `process.rs` | `ProcessState` (NEW…DEAD + QUANTUM_WAIT), `Pcb`, `ProcessManager` | `kthreadd` (pid 1) and `init` (pid 2) exist before any spawn; spawn is bounded by `max_pids`; kill → ZOMBIE, reap → DEAD. |
| `memory.rs` | `VirtualMemory`, `Vma`, `NumaZone` | 48-bit space, 4 KiB alignment, NULL page skipped, unique VMA names, NUMA zone derived from address quarter. |
| `scheduler.rs` | `PcuScheduler` (WAVE_MOE / ROUND_ROBIN / PRIORITY / ENTROPY_AWARE / NEURO_WAVE), `KuramotoMetaScheduler` | Allocations are a subset of free PCUs; release returns them sorted; meta-scheduler phases come from CPython-compatible MT19937. |
| `ipc.rs` | `WaveChannel`, `IpcRouter`, `Psi = Vec<(f32,f32)>` | Bounded channels reject at depth; `coherence = mean(|psi|)`; header is 22 bytes big-endian. |
| `syscall.rs` | `SyscallNumber` 1–125, `Arg`, `SyscallResult`, `SyscallDispatcher` | Unimplemented numbers return `ENOSYS (38)`, never a fake success; the dispatcher re-inserts handlers it temporarily removes. |
| `mt.rs` | `Mt19937` (`init_genrand`, `init_by_array`, `res53`) | Bit-exact with CPython's `random.seed(42)` sequence. |

Binaries: `scenario` prints a fixed lifecycle/scheduler/memory/IPC/syscall/meta
trace; `serve` exposes the live state machine as `OK key=value` lines.

### 2. `weave-os-kernel` — freestanding x86_64 microkernel (nightly Rust)

- Multiboot header + 32-bit entry, CPUID/PAE/long-mode checks, static
  identity page tables for the first **16 MiB** (2 MiB pages), 16 KiB boot
  stack, far jump into 64-bit `kmain`.
- Serial console at `0x3F8` (TX/RX) and VGA text; the same byte stream feeds
  both.
- 256-gate IDT, 8259 PIC remapped to vectors 32–47, PIT at 1 kHz.
- Full-frame preemptive scheduler: 4 tasks (shell + 3 workers), 10-tick
  slices, round-robin; every stub snapshots GPRs + XMM0–15 + the `iretq`
  frame, and `frame_switch` pops the target frame (no continuation chains).
- PS/2 keyboard IRQ1 and serial RX share one line editor; shell commands
  `help | status | kuramoto | tick | echo <txt>`.
- Kuramoto pool: 4 processes, `K = 1.8`, `dt = 0.05`, a range-reduced 9th-order
  Taylor `ksin` and Newton `ksqrt` (no libm), order parameter printed as
  `|Σe^{iθ}|/N`.
- Freestanding `memcpy`/`memmove`/`memset`/`memcmp` and an `itoa_u64` used by
  the serial logger.

### 3. `weave_os_kernel` — original 32-bit C microkernel

Same design in C/GNU as: `boot.S` (`_start`, GDT, IDT), `idt.c`/`idt.S`
(handlers + `ctx_switch_asm`), `kb.c` (PS/2), `kmain.c` (console, PIT,
round-robin, shell, Kuramoto pool). Its `Makefile` uses `gcc -m32
-ffreestanding -nostdlib` and `objcopy -O binary` to produce a multiboot ELF
and a flat image. This is the reference the Rust port is checked against.

### 4. `kernel_module` — Linux `sched_class` + tri-domain bridge

- `kuramoto_math.[ch]`: Q16.16 fixed point, 256-entry sine table with a
  corrected index mapping, Euler phase advance, order parameter `r`/`ψ`,
  wrap-distance helper.
- `kuramoto_sched.[ch]`: all 14 `sched_class` hooks; the switch detector
  fires when a phase passes 2π.
- `cpbl_kernel.[ch]`: rbtree pattern table, L2→L1 injection, feedback,
  Lyapunov `V = (1−r)²`.
- `tridomain_bridge.[ch]`: L1 reflex → L2 escalation → L3 learning pipeline
  and syscall handlers 100–105.
- `qis_decoder.c`: standalone `/proc/qis_rx` + `/proc/qis_info` decoder for
  QIS v2.1 streams (not part of the three-module Makefile build).
- `host_tests/`: a real hosted executable test of the fixed-point math with
  stub `linux/*.h` headers (23 assertions).
- Python tooling: `validate_kernel_module.py` (textual inspection, 48 checks),
  `kernel_module_benchmark.py` (measures only with root + headers, otherwise
  emits **projected** numbers and says so), `agent_os/` (agent market/harness
  prototype, unrelated to kernel scheduling).

## Build matrix

Toolchains actually present in the verification environment:

| Tool | Version | Where |
|---|---|---|
| Python | 3.13.5 (Windows), 3.12.3 (WSL) | both |
| Cargo / rustc stable | 1.96.0 (Windows), 1.98.1 (WSL) | both |
| Cargo / rustc nightly | 1.100.0-nightly, `rust-src` installed | Windows |
| gcc | 13.3.0 (Ubuntu), 8.1.0 MinGW (no libc headers) | WSL / Windows |
| GNU make | 4.3 | WSL only |
| QEMU | `qemu-system-i386`, `qemu-system-x86_64` | WSL only |

| Component | Toolchain | Command | Verified? |
|---|---|---|---|
| Repository self-check | Python 3 | `python verify.py` | **Yes** — `PASS`, exit 0 |
| `weave-os-core` metadata | stable cargo | `cargo metadata --offline --format-version 1` | **Yes** — exit 0, one package, 4 targets |
| `weave-os-core` tests | stable cargo | `cargo test --offline` | **Yes** — 12 passed, 0 failed (Windows and WSL) |
| `weave-os-core` scenario | stable cargo | `cargo run --offline --bin scenario` | **Yes** — exit 0 |
| `weave-os-core` service | stable cargo | `cargo run --offline --bin serve` + pipe | **Yes** — exit 0, `OK` replies |
| `weave-os-kernel` type-check | nightly + `rust-src` + build-std | `cargo +nightly check --release --target x86_64-weaveos.json -Zjson-target-spec -Zbuild-std=core,panic_abort` (fresh-clone copy) | **Yes** — exit 0, 5 warnings |
| `weave-os-kernel` image | same | explicit `--target` + `-Zbuild-std=core,panic_abort` with `boot.o` in `RUSTFLAGS` (fresh-clone copy) | **Yes** — 188,808-byte `elf64-x86-64`, exit 0 |
| `weave-os-kernel` boot | QEMU | `qemu-system-x86_64 -kernel kernel.bin …` | **No** — QEMU rejects the ELF64 multiboot image and the flat binary |
| `weave_os_kernel` (C) build | gcc `-m32 -ffreestanding -nostdlib` | `make` in `weave_os_kernel/` | **Yes** — `.elf` 37,200 B, `.bin` 16,428 B, exit 0 |
| `weave_os_kernel` (C) boot | QEMU i386 | `qemu-system-i386 -kernel weave_os_kernel.elf -serial stdio -display none` | **Yes** — boot banner, 4 procs, RR `[sched]` lines |
| C fixed-point math test | gcc + make | `make host-test` in `kernel_module/` | **Yes** — 23 passed, 0 failed |
| C module textual check | Python | `make lint-text` in `kernel_module/` | **Yes** — 48 passed, 0 failed |
| `.ko` build | Linux kbuild | `make` in `kernel_module/` | **No** — by design out-of-tree (see below); no kernel build tree here |
| QIS decoder | kbuild | not in `obj-m` | **No** — source present, not built by the Makefile |

### The two build-path defects you will hit

1. **The committed `weave-os-kernel/Makefile` cannot build the kernel as
   written.** It runs `cargo +nightly build --release -Zjson-target-spec`
   without `--target x86_64-weaveos.json` (the crate has no
   `.cargo/config.toml` to supply one) and without `-Zbuild-std`, so cargo
   targets the host and then fails with:

   ```
   error: the crate `core` was compiled with a panic strategy which is
          incompatible with `immediate-abort`
   ```

   The README's claim that it "is built with `-Z build-std=core,panic_abort`"
   is aspirational. The working invocation, verified here, is:

   ```bash
   cd weave-os-kernel
   as --64 boot.S -o boot.o
   RUSTFLAGS="-C link-arg=-Tlinker.ld -C link-arg=-nostdlib -C link-arg=-static \
              -C link-arg=$PWD/boot.o -C force-frame-pointers=yes" \
     cargo +nightly build --release --target x86_64-weaveos.json \
       -Zjson-target-spec -Zbuild-std=core,panic_abort
   objcopy -O binary target/x86_64-weaveos/release/weave-os-kernel kernel.bin
   ```

   `weave-os-kernel/Makefile` is part of the immutable export (hash-locked by
   `PROVENANCE.json`), so this repository documents the corrected command
   instead of editing it. The root `Makefile` exposes it as `make kernel`.

2. **`kernel_module` cannot be built out-of-tree on any modern kernel.** Its
   own source says so (`kuramoto_sched.c` `#error` guard): `struct rq`,
   `add_nr_running`, `resched_curr`, `DEQUEUE_SLEEP` and the `sched_class`
   list are not exported; `.next` disappeared in Linux 5.9. It has booted
   successfully only as an in-tree `obj-y` build of a self-compiled Linux 6.8
   under QEMU (recorded in `kernel_module/KERNEL_EVIDENCE_AUDIT.md`).
   In this extracted tree a second blocker exists: both `kuramoto_sched.h`
   and `cpbl_kernel.h` include `../nostos/kernel/gen/kernel_state.h`, a
   generated monorepo header that was not exported. The host math test avoids
   that dependency by compiling only `kuramoto_math.c`.

## Quick start

Prerequisites: Python ≥ 3.9, stable Rust, and (for the C parts) gcc + make.
No network is required for the Rust core: it has zero dependencies.

```bash
git clone https://github.com/yuhang997613/os-kernels.git
cd os-kernels

# 1. Repository self-check: provenance hashes + Python compile + README links.
python verify.py

# 2. Hosted Rust core: metadata, 12 tests, deterministic scenario.
cargo metadata --offline --format-version 1
cargo test --offline
cargo run --offline --bin scenario

# 3. Kernel service protocol (Python frontends spawn this binary).
printf 'ping\nspawn svc user 3\nsched_alloc 1 6 wave_moe\nmem_stats\nexit\n' \
  | cargo run --offline --quiet --bin serve

# 4. C fixed-point math: compile and execute 23 assertions (Linux/macOS).
make -C kernel_module host-test

# 5. The 32-bit C microkernel (needs gcc -m32), then boot it.
make -C weave_os_kernel
qemu-system-i386 -kernel weave_os_kernel/weave_os_kernel.elf \
  -serial stdio -display none

# 6. Optional: nightly Rust kernel image (standalone checkout only).
make kernel        # produces a 64-bit ELF; see the checkout note below
```

The nightly kernel target requires a **standalone clone**. Inside the
WeaveSummer tree this export is nested, and cargo resumes walking up past the
excluded `weave-os-kernel` crate to the monorepo manifest, so `make kernel`
stops with the workspace error from F-01 (exit 101). CI checks out a fresh
tree, where the same recipe builds successfully; the image was verified in
such a fresh-clone copy (188,808-byte ELF).

Expected `verify.py` output:

```
ok   provenance
ok   python-compile
ok   readme-links
PASS
```

`Cargo.toml` / `Cargo.lock` at the repository root are a workspace shim. They
exist because without them cargo walks up into the enclosing WeaveSummer
monorepo and refuses to build this extracted checkout
(`current package believes it's in a workspace when it's not`). The workspace
contains only `weave-os-core`; `weave-os-kernel` is excluded so its
nightly-only profile settings never leak into stable-cargo commands.

## Applications

- **Reference oracle.** `cargo run --bin scenario` and the parity tests give
  the Python `weave_summer_os` kernel a fixed, reviewable comparison target;
  `serve` makes the Rust core usable by a Python supervisor without FFI.
- **Scheduler experiments.** The Kuramoto meta-scheduler (hosted) and the
  `sched_class`/CPBL prototype (kernel space) are two expressions of the same
  control law; the Q16.16 core is small enough to audit and to port.
- **Teaching / bring-up.** `weave_os_kernel` is a compact, self-contained
  multiboot x86 kernel (boot → long mode → interrupts → preemptive tasks) that
  builds in one `make` and boots in QEMU in seconds.
- **Agent systems research.** `kernel_module/agent_os/` is a separate
  prototype for model-market routing, artifact DAGs and tool gating; treat it
  as an adjacent experiment, not part of the kernel.

## Limitations

- **No network was used for verification.** All cargo commands ran
  `--offline`; the Rust core has no dependencies, so this is not a workaround.
- **`weave-os-kernel` boots are unverified here.** The image links, but QEMU
  refuses an x86-64 multiboot ELF (`Cannot load x86-64 image, give a 32bit
  one`) and the flat `kernel.bin` (`Error while loading elf kernel`). The
  README's `make run` is therefore not reproducible on the tested QEMU.
- **`weave-os-kernel/Makefile` is broken as committed** (missing `--target`
  and `-Zbuild-std`); use the root `make kernel` target. The file is
  provenance-locked and intentionally not edited.
- **`make kernel` does not work inside this nested checkout.** Cargo walks up
  to the enclosing WeaveSummer workspace because the excluded kernel crate is
  not a member anywhere; the target exits 101 with the F-01 error. It works in
  a fresh clone (and in CI). This is an artefact of the review workspace, not
  of a normal clone.
- **The Linux module is in-tree only and still missing a header.**
  `kernel_state.h` is generated in the monorepo and absent here, so even an
  in-tree build of this export would fail; the historical QEMU boot evidence
  predates the extraction.
- **No `.ko`, no `insmod`, no measured scheduler numbers here.** The
  benchmark script's fallback values are explicitly *projected*; do not cite
  them as measurements.
- **The 64-bit kernel has 5 compiler warnings** from `#[no_mangle]` `mem*`
  signatures (`*mut u8` where the runtime expects `*mut c_void`). They are
  ABI-compatible on x86_64 but should be fixed.
- **Hosted only.** `weave-os-core` uses `std`; it is not the freestanding
  kernel and cannot be linked into one.
- **Single-threaded by construction.** `SyscallDispatcher`, `IpcRouter` and
  `PcuScheduler` are `&mut self` state machines; there is no locking layer.
- **`verify.py` is a packaging check, not a build check.** It hashes exported
  files and compiles Python; it never invokes cargo, gcc or kbuild. New files
  added by this review (`Cargo.toml`, `Cargo.lock`, docs, CI, root Makefile)
  are intentionally outside `PROVENANCE.json`.
- **`qis_decoder.c` is not built** by the kernel_module Makefile (`obj-m`
  lists only `kuramoto_sched`, `tridomain_bridge`, `kuramoto_test`).
- **Historical evidence is historical.** `KERNEL_EVIDENCE_AUDIT.md` and
  `ISA_AUDIT_v21.md` record test campaigns from 2026-08; this review did not
  re-run them and treats them as claims, not verified facts.
- Several source files carry Chinese comments encoded as UTF-8; tooling must
  read them as UTF-8 (Rust accepts them; MSVC/GBK consoles display mojibake).

## Verification (what `python verify.py` proves)

`verify.py` has three checks and no third-party dependencies:

1. **provenance** — every path in `PROVENANCE.json` exists and its SHA-256
   matches (text files are normalised to LF before hashing).
2. **python-compile** — every `.py` file compiles under the running
   interpreter, except `verify.py` itself and `pycdc_tool` fixtures.
3. **readme-links** — every relative link in `README.md` resolves.

It does **not** run tests, compile Rust/C, or validate the architecture docs.
That is what CI (`.github/workflows/ci.yml`) adds: `cargo metadata` + `cargo
test` for the core, the 23-assertion C host test, the textual module lint, and
an advisory nightly kernel image build.

## Provenance

Extracted from the WeaveSummer monorepo at commit
`a68ec4a0ce57ee1e455592095faafa563aa9da41` on 2026-11-25. `PROVENANCE.json`
records each file's source path, source hash and export hash for all 65 files
(434,901 bytes). The manifest is immutable: no file listed there is modified
by this review, and `python verify.py` re-checks every hash.

Files added by this review — `Cargo.toml`, `Cargo.lock`, `README.md`,
`docs/ARCHITECTURE.md`, `docs/REVIEW.md`, `docs/LAYOUT.md`, the root
`Makefile`, and `.github/workflows/ci.yml` — are repository-level metadata and
are deliberately not in the export manifest.

## Documentation

- [Architecture](docs/ARCHITECTURE.md) — boot ABI, core layers, service
  bridge, `sched_class` design.
- [Review](docs/REVIEW.md) — findings, severity, evidence, and what remains
  unverified.
- [Layout](docs/LAYOUT.md) — annotated file tree and ownership rules.

## License

MIT. See [LICENSE](LICENSE).
