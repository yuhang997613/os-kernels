# Review — OS Kernels (Rust & C)

Review date: 2026-11-25. Scope: the extracted repository
`dist/repos-v2/os-kernels` at export commit
`a68ec4a0ce57ee1e455592095faafa563aa9da41`.

**Verdict:** the hosted Rust core is genuinely working and tested; the C
microkernel builds and boots in QEMU; the Rust microkernel compiles and links
but does not boot under the documented QEMU command; the Linux module cannot
be built from this export at all (by design *and* by a missing generated
header). The main defects found are build-path and documentation defects, not
algorithmic ones.

This review changed only repository-level files (`README.md`, `docs/*`,
`Cargo.toml`, `Cargo.lock`, `Makefile`, CI). Every file recorded in
`PROVENANCE.json` — including the defective component Makefiles and READMEs —
is left byte-identical, and `python verify.py` passes.

## 1. What is solid

- **Export integrity works and is honest.** `verify.py` hashes 65 files and
  refuses to pass if one byte changed. It is narrow (it does not build
  anything) but it does exactly what it claims.
- **The hosted core has real tests.** 12 tests (2 MT19937 vectors + 10
  behaviour/parity tests) pass on stable Windows and WSL; the CPython
  `random.seed(42)` sequence matches to 1e-17.
- **The scenario and service binaries run.** `scenario` exits 0 and prints a
  coherent lifecycle/scheduler/memory/IPC trace; `serve` answers the line
  protocol correctly (verified transcript in README).
- **The C fixed-point math is actually exercised.** `make host-test` compiles
  and runs 23 assertions on the host, including the corrected sine index,
  phase reduction over 200 000 steps, `sin_diff` antisymmetry and the order
  parameter under coupled/uncoupled dynamics.
- **The 32-bit C kernel boots.** Built with gcc 13 (`-m32 -ffreestanding`) and
  booted in `qemu-system-i386`; the serial log shows the boot banner, 4
  processes, 1 kHz PIT, phase evolution and round-robin switch events.
- **Prior audits are recorded, not hidden.** `KERNEL_EVIDENCE_AUDIT.md`
  documents failed out-of-tree builds and the eventual in-tree QEMU boot;
  `FIX-K*` comments explain numeric defects (sine range reduction, order
  parameter magnitude, phase aliasing) that were found and fixed.
- **Unimplemented syscalls return `ENOSYS`.** The core does not fake quantum
  telemetry, PQC or Kuramoto syscalls; it registers them and returns errno 38.

## 2. Findings

Severity: **P0** blocks the primary claim or a build; **P1** misleads or
blocks a component; **P2** documentation/quality; **P3** nit.

| ID | Sev | Finding | Evidence | Status |
|---|---|---|---|---|
| F-01 | P0 | Any cargo command inside the extracted repo failed because cargo walked up into the enclosing WeaveSummer workspace, which does not list this export. | Before fix: `cargo metadata --offline` and `cargo test --offline` both exit **101**, "current package believes it's in a workspace when it's not" (workspace: `WeaveSummer/Cargo.toml`). | **Fixed** by adding the root `Cargo.toml` workspace shim; both now exit **0** |
| F-02 | P1 | The Rust microkernel image cannot be booted with the documented QEMU command. | `qemu-system-x86_64 -kernel <ELF>` → "Cannot load x86-64 image, give a 32bit one"; `-kernel kernel.bin` → "Error while loading elf kernel". The C i386 ELF boots fine with the analogous command. | Open; documented as a limitation |
| F-03 | P0 | `weave-os-kernel/Makefile` cannot build the kernel as committed: no `--target x86_64-weaveos.json` (and no `.cargo/config.toml` to supply it) and no `-Z build-std`. | Running its cargo line verbatim exits **101**: "the crate `core` was compiled with a panic strategy which is incompatible with `immediate-abort`". Adding `--target` + `-Zbuild-std=core,panic_abort` exits **0** and links a 188,808-byte ELF. | Cannot fix in place (hash-locked); documented + root `make kernel` |
| F-04 | P0 | `kernel_module` cannot be compiled from this export. Out-of-tree `sched_class` is impossible on Linux ≥ 5.9, **and** two headers include a generated monorepo header that was not exported. | `kuramoto_sched.c:34` `#error` guard; `kuramoto_sched.h:18` and `cpbl_kernel.h:23` `#include "../nostos/kernel/gen/kernel_state.h"`; no `kernel_state.h` exists in the tree. | Open; documented as a limiting condition |
| F-05 | P1 | CI only ran `python verify.py`; no compiler or test runner was invoked. | Old `.github/workflows/ci.yml` had a single step. | **Fixed** in the rewritten workflow |
| F-06 | P1 | The self-check cannot detect broken builds, and cannot detect edits to files added outside the manifest (docs, CI, lockfile). | `verify.py` reads only `PROVENANCE.json`, `*.py` and README links; it never calls cargo/gcc/make. | Open by design; CI now covers builds |
| F-07 | P2 | `kernel_module/README.md` instructions are stale and contradict the Makefile. | README:52 "`make` builds … .ko"; README:55 "`make check` runs the Python validator". Actual `Makefile:118` `check = lint-text host-test build-status`; out-of-tree `.ko` build is impossible. | Open (hash-locked); corrected in root docs |
| F-08 | P2 | `weave-os-kernel/README.md` overstates two things. | README:9 "static identity page tables, 1 GiB" — `boot.S:94-112` maps **16 MiB**. README:37-38 "built with `-Z build-std=core,panic_abort`" — the Makefile passes neither `build-std` nor `--target`. | Open (hash-locked); corrected in root docs |
| F-09 | P2 | Five nightly warnings from freestanding `mem*` definitions using `*mut u8` / `*const u8` where the compiler runtime expects `c_void`. | `cargo +nightly check` emits "suspicious definition of the runtime `memcpy`/`memset`/`memcmp`/…" at `src/main.rs:78-119`. | Open; ABI-compatible on x86_64 but should be `c_void` |
| F-10 | P2 | The hosted core's Kuramoto (100–105) and security/PQC (120–125) syscalls are stubs, though the enum makes them look implemented. | `syscall.rs:200-207` registers them as `errno(-1, 38)`. | Documented; behaviour is honest `ENOSYS` |
| F-11 | P3 | `weave-os-kernel/Cargo.toml` still uses the legacy `cargo-features = ["panic-immediate-abort"]` header. | `Cargo.toml:1`; nightly 1.100 parses it, but the mechanism is deprecated. | Open (hash-locked); remove when crate is next edited |
| F-12 | P3 | `qis_decoder.c` is presented as part of the module but is not built. | `kernel_module/Makefile:14-16` `obj-m` lists only `kuramoto_sched`, `tridomain_bridge`, `kuramoto_test`. | Documented |
| F-13 | P3 | `ipc.rs` doc comment says the header is 8 bytes; the pack format produces 22. | `ipc.rs:33` "8 字节控制头"; fields are 4+4+1+1+8+4 = 22 bytes (`header_pack`). | Open (hash-locked); corrected in ARCHITECTURE |
| F-14 | P3 | `Vma::end()` underflows for a zero-size VMA (zero-size allocations are accepted and aligned to 0). | `memory.rs:32-34` `base + size - 1`; `alloc` accepts `size = 0` and produces `size = 0`. | Open; only reached by `dump()`/diagnostics |
| F-15 | P3 | `kernel_module_benchmark.py` produces *projected* numbers when it cannot load the module; the risk is downstream citation as measurements. | Script docstring lines 23-31; falls back to an analytical model when not root/Linux/no headers. | Documented; do not cite as measured |
| F-16 | P3 | The Rust core has one stable warning (`unused_parens` at `ipc.rs:18`); rustdoc reports an unread `name` field. | `cargo test` output, both hosts. | Cosmetic |

### F-01 detail — the workspace trap (fixed)

The export is physically nested inside the WeaveSummer monorepo. `weave-os-core`
and `weave-os-kernel` have their own manifests but no `[workspace]` table, so
cargo walks up to `WeaveSummer/Cargo.toml`, whose `members` list does not
contain `dist/repos-v2/os-kernels/...`. Every cargo invocation therefore
aborted before compiling anything:

```
error: current package believes it's in a workspace when it's not:
current:   .../dist/repos-v2/os-kernels/weave-os-core/Cargo.toml
workspace: .../WeaveSummer/Cargo.toml
```

Adding a workspace root at `os-kernels/Cargo.toml` stops the walk-up:

```toml
[workspace]
resolver = "2"
members = ["weave-os-core"]
exclude = ["weave-os-kernel"]
```

`weave-os-kernel` stays excluded so its nightly-only profile
(`panic = "immediate-abort"`) never reaches stable cargo. In a fresh clone
(e.g. CI) the excluded kernel crate is its own workspace — confirmed by
copying the tree to a path outside the monorepo and running
`cargo +nightly metadata --offline`, exit **0** with `workspace_root` =
`weave-os-kernel`. Inside the monorepo that same command still exits 101,
because exclusion makes cargo resume walking upward; this is an artefact of
the nested checkout, not of a fresh clone. The corrected kernel build was
therefore verified in a fresh-clone copy.

### F-02/F-03 detail — Rust kernel build and boot

- Verified build (fresh-clone copy, Windows nightly 1.100.0, offline):
  `as --64 boot.S` (PE→ELF converted with objcopy), then
  `cargo +nightly build --release --target x86_64-weaveos.json -Zjson-target-spec -Zbuild-std=core,panic_abort`
  with `boot.o` in `RUSTFLAGS` → exit **0**, 21.64 s, ELF 188,808 bytes,
  `objcopy -O binary` → 34,960 bytes.
- `cargo +nightly check` alone → exit **0**, 28.78 s, 5 warnings.
- Boot attempts: `qemu-system-x86_64 -kernel <elf64>` rejected as non-32-bit;
  `-kernel kernel.bin` rejected because QEMU's multiboot loader expects an
  ELF. The 32-bit C kernel's ELF boots with the same QEMU binary, which
  isolates the problem to the 64-bit multiboot image.
- Consequence: the README's `make run` and `make run-log` targets are
  **unverified** for this port. A future fix is a 32-bit multiboot stub or an
  `-kernel`-compatible container (e.g. an ELF32 shim), not a code change to
  `kmain`.

### F-04 detail — Linux module

Two independent blockers:

1. **By design.** `kuramoto_sched.c` depends on `struct rq`, `add_nr_running`,
   `sub_nr_running`, `rq_clock_task`, `resched_curr`, `task_on_rq_queued`,
   `DEQUEUE_SLEEP` and the `sched_class` list, none exported to modules
   (`#error` at line 34). The historical success was an in-tree `obj-y` build
   of a self-compiled Linux 6.8 booted under QEMU
   (`KERNEL_EVIDENCE_AUDIT.md`, 2026-08-17 entry).
2. **Extraction gap.** `kuramoto_sched.h:18` and `cpbl_kernel.h:23` include
   `../nostos/kernel/gen/kernel_state.h` (domain-id SSOT generated from
   `state.yaml`). That path does not exist here, so even an in-tree build of
   this exact export fails. `test_module.c` includes both modules' headers and
   is affected too.

The host math test is unaffected because it includes only `kuramoto_math.c`
and stub `linux/*.h` headers; that is why a real 23-assertion execution is
possible while the module itself is not buildable.

## 3. Code-level notes (not defects worth blocking on)

- `sys_read` returns a hex-encoded payload because `SyscallResult.payload` is
  `String`, while the Python kernel returns raw bytes (`syscall.rs:343-355`).
  This is documented in the code but is a real cross-language asymmetry.
- `ProcessManager::kill` transitions to ZOMBIE and leaves the PCB in the
  table; `sys_wait` reaps only ZOMBIE. A second `wait` on a DEAD pid returns
  the exit code without a reap. Harmless for the model; surprising for POSIX
  readers.
- `SystemTime::now()` is used for timestamps (not monotonic); wall-clock
  adjustments can reorder `created_at`/`exited_at`. The kernel model does not
  depend on ordering.
- `PcuScheduler::pick_wave_moe` relies on `n = min(demand, free.len())` at
  the call site to keep slicing in bounds; the function is private, so this
  holds today, but a future direct caller could panic on overflow.
- The `Mt19937` twist condition (`mti >= N`) is correct for a fresh
  `init_by_array` (leaves `mti = N`), and the CPython vectors confirm it.
- The C `kuramoto_sin` table index uses a reciprocal multiply and round-to-
  nearest; the host test's measured max deviation is 0.01227, inside its 0.02
  bound.
- The C kernel's `idt.S` lacks a `.note.GNU-stack` section, producing a linker
  deprecation warning about executable stacks. Cosmetic for a freestanding
  image, but worth fixing in the source.
- `weave-os-kernel` links `boot.o` through `RUSTFLAGS`, which cargo cannot
  fingerprint; the Makefile compensates by touching `src/main.rs`. That is
  fragile (incremental builds can skip the re-link if only `boot.S` changes).

## 4. Verification ledger

Every row was executed in this session; `exit` is the process exit code, not
an inference from output.

| # | Command | Exit | Observed |
|---|---|---:|---|
| 1 | `python verify.py` (before changes) | 0 | `ok provenance`, `ok python-compile`, `ok readme-links`, `PASS` |
| 2 | `cargo metadata --offline` in `weave-os-core/` (before fix) | 101 | workspace error (F-01) |
| 3 | `cargo test --offline` in `weave-os-core/` (before fix) | 101 | same error |
| 4 | `cargo metadata --offline --format-version 1` at root (after fix) | 0 | 1 package (`weave-os-core 0.1.0`), 4 targets |
| 5 | `cargo test --offline` (Windows stable 1.96.0) | 0 | 2 unit + 10 integration = 12 passed, 0 failed |
| 6 | `cargo test --offline` (WSL stable 1.98.1) | 0 | 12 passed, 0 failed |
| 7 | `cargo run --offline --bin scenario` | 0 | deterministic scenario trace |
| 8 | `serve` with 6 piped commands | 0 | `OK pong`, `OK pid=3 …`, `OK pcus=6 …`, `OK base=0x1000 …`, `OK policy=PRIORITY r=0.3521`, `OK mb=0.0078 vmas=1` |
| 9 | `cargo +nightly metadata --offline` (kernel, in situ) | 101 | parent-workspace error (F-01 artefact) |
| 10 | `cargo +nightly metadata --offline` (fresh clone) | 0 | `workspace_root = weave-os-kernel` |
| 11 | `cargo +nightly check … -Zbuild-std=core,panic_abort` | 0 | 28.78 s, 5 warnings |
| 12 | Verbatim Makefile cargo line (no `--target`/build-std) | 101 | panic-strategy incompatibility (F-03) |
| 13 | Corrected kernel build + link | 0 | 21.64 s, ELF 188,808 B, `elf64-x86-64` |
| 14 | `qemu-system-x86_64 -kernel <elf64>` | — | "Cannot load x86-64 image, give a 32bit one" (F-02) |
| 15 | `qemu-system-x86_64 -kernel kernel.bin` | — | "Error while loading elf kernel" (F-02) |
| 16 | `make lint-text` (kernel_module, WSL) | 0 | 48 passed, 0 failed |
| 17 | `make host-test` (kernel_module, WSL gcc 13) | 0 | 23 passed, 0 failed |
| 18 | `make build-status` (kernel_module, WSL) | 0 | `KERNEL_BUILD_SKIPPED KDIR=… absent` |
| 19 | `make` (weave_os_kernel, WSL) | 0 | `.elf` 37,200 B, `.bin` 16,428 B |
| 20 | `qemu-system-i386 -kernel weave_os_kernel.elf …` (5 s) | 0* | boot banner, 4 procs, PIT, `[sched]` lines, phase evolution |
| 21 | `make verify`, `make core`, `make module` (WSL, root Makefile) | 0 / 0 / 0 | PASS; 12 tests; 48 lint + 23 assertions + `KERNEL_BUILD_SKIPPED` |
| 22 | `make kernel` (nested checkout, WSL nightly + rust-src) | 101 | excluded-crate workspace walk-up (F-01 artefact); recipe verified in a fresh-clone copy instead (rows 11–13) |
| 23 | `python verify.py` (after changes) | 0 | `PASS` |

\* The QEMU run was bounded by `timeout 5` and piped through `head`; exit 0
reflects the pipeline, while the captured serial output is the evidence that
the kernel booted.

Not run: `insmod` (no kernel tree/root), real `kuramoto_sched.ko` build,
Rust-kernel boot, `agent_os.experiment` (needs models/network), and any
network operation. No command exceeded the 300 s cap.

## 5. Recommendations, in priority order

1. **Fix the kernel crate's build metadata** (upstream, then re-export):
   add `.cargo/config.toml` with `build.target = "x86_64-weaveos.json"` and
   `build-std = ["core", "panic_abort"]`, so `cargo +nightly build` works
   without hand-written flags. Then `weave-os-kernel/Makefile` becomes correct
   as written.
2. **Make the Rust image bootable.** QEMU's multiboot loader needs a 32-bit
   ELF (or a Linux bzImage-style container). Either emit an ELF32 wrapper
   around the 64-bit payload or document a GRUB/`-device loader` boot path and
   verify it. Do not claim `make run` until one path is green.
3. **Restore the generated header** (`nostos/kernel/gen/kernel_state.h`) to
   the export, or vendor a minimal generated header with the three domain ids,
   so the in-tree module build is at least mechanically possible. Keep the
   `KURAMOTO_IN_TREE` guard.
4. **Fix the `mem*` signatures** (`*mut c_void`/`*const c_void`) and add
   `#[allow(...)]` only if the ABI difference is genuinely intended.
5. **Correct the component-level docs** (`weave-os-kernel/README.md`: 16 MiB,
   not 1 GiB; `kernel_module/README.md`: `make check` builds/tests, the
   validator is `lint-text`, `.ko` is in-tree only). They are hash-locked, so
   this belongs in the next export rather than a local edit.
6. **Treat `validate_kernel_module.py` as a lint, never as build evidence** —
   the Makefile already renamed the target to `lint-text` for this reason;
   keep that separation in papers and READMEs.
7. **Keep the build matrix in the root README current.** When the nightly
   toolchain changes, re-run the kernel job; the matrix is a snapshot, not a
   promise.

## 6. Threats to validity

- **Environment-specific evidence.** Numbers come from Windows 11 + WSL2
  Ubuntu 24.04, nightly 1.100.0, gcc 13.3, QEMU from the Ubuntu package.
  Other toolchains may expose different warnings or linker behaviour.
- **Fresh-clone workaround.** The kernel build was verified in a copy outside
  the monorepo. Inside this checkout, cargo cannot see the excluded kernel
  crate as standalone (F-01 artefact). CI checks out a fresh tree, so the CI
  job is representative of a normal clone, not of this nested directory.
- **No hardware.** All scheduling claims are from QEMU/serial logs; no
  physical machine, no real-time measurements, no jitter numbers were
  produced.
- **Historical claims not re-run.** The 2026-08 in-tree kernel boot, the
  48/48 validator and the benchmark numbers are treated as documented claims.
  This review only re-ran the checks listed in §4.
