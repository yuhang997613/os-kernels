# Architecture — OS Kernels (Rust & C)

This document describes the four execution surfaces in this repository, the
interfaces between them, and the invariants each depends on. It reflects the
code as exported at commit `a68ec4a0ce57ee1e455592095faafa563aa9da41`, with
the corrections recorded in [REVIEW.md](REVIEW.md).

## 1. System map

```
                       ┌──────────────────────────────────────────┐
                       │        weave-os-core  (hosted, std)      │
                       │  process · memory · scheduler · ipc ·    │
                       │  syscall · mt                            │
                       │        ▲                  ▲              │
                       │        │                  │              │
   Python frontend ──▶ │  bin/serve (line proto)   bin/scenario    │
   (subprocess pipes)  └──────────────────────────────────────────┘
                                    │ same semantics, different medium
                                    ▼
   ┌──────────────────────────────────────────────────────────────┐
   │ weave-os-kernel (no_std, x86_64, nightly)                     │
   │ boot.S → kmain → IDT/PIC/PIT → RR scheduler → shell + pool    │
   └──────────────────────────────────────────────────────────────┘
                                    │ port of
                                    ▼
   ┌──────────────────────────────────────────────────────────────┐
   │ weave_os_kernel (C + GNU as, i686)                            │
   │ boot.S → kmain.c → idt.c/idt.S → RR scheduler → shell + pool  │
   └──────────────────────────────────────────────────────────────┘

   ┌──────────────────────────────────────────────────────────────┐
   │ kernel_module (Linux C, in-tree only)                         │
   │ kuramoto_sched (sched_class) · kuramoto_math (Q16.16)         │
   │ cpbl_kernel (rbtree learning) · tridomain_bridge (syscalls)   │
   │ qis_decoder (procfs, not in obj-m)                            │
   └──────────────────────────────────────────────────────────────┘
```

There are deliberately **two** notions of "kernel" here:

- a **self-contained bare-metal kernel** with its own boot path, interrupt
  controller and scheduler (`weave_os_kernel`, `weave-os-kernel`);
- a **hosted kernel model** that reproduces the same state machine and
  decisions in userspace (`weave-os-core`), used as a parity oracle and as a
  service backend.

`kernel_module` is a third thing again: code that would run inside a real
Linux kernel *if* Linux exported the scheduler internals it needs (it does
not; see §7).

## 2. Boot and machine model

### 2.1 Rust microkernel (`weave-os-kernel/boot.S`)

| Stage | What happens |
|---|---|
| Multiboot | `_start` jumps over a 12-byte multiboot header (`0x1BADB002`, flags `0x3`) placed in `.boot`; QEMU scans the first 8 KiB. |
| CPU checks | CPUID leaf 0/1 and `0x80000001` verify PAE and long-mode support; failure halts at `no_long`. |
| Paging | `CR4.PAE | OSFXSR | OSXMMEXCPT`, `CR3 = pml4`, `EFER.LME`, then `CR0.PG`. Static tables identity-map **0–16 MiB** with 2 MiB pages (8 PD entries). |
| GDT | null / 64-bit code (`L=1`) / data; far jump to `long_start`. |
| Stack | `boot_stack` in `.bss`, 16 KiB, top loaded into `%rsp`; `%rbp` zeroed. |
| Rust | `call kmain` — never returns. |

The linker script pins the load address at `0x100000` and keeps `.boot` first
so the multiboot header sits at the image base. `linker.ld` also discards
`.comment`, `.eh_frame` and `.note*` to keep the flat binary clean.

The kernel is linked as an `elf64-x86-64` executable with `rust-lld`, the
custom target `x86_64-weaveos.json` (`os = "none"`, `relocation-model =
static`, `disable-redzone = true`, `panic-strategy = abort`, `+sse2`) and
`-Zbuild-std=core,panic_abort`. `boot.o` is produced by GNU `as` and injected
through `RUSTFLAGS`; on MinGW it is converted from `pe-x86-64` to
`elf64-x86-64` first.

### 2.2 C microkernel (`weave_os_kernel/`)

`boot.S` provides `_start`, the GDT and the IDT; `idt.S` provides the
context-switch trampoline. The image is linked at `-Ttext=0x100000` with
`-nostdlib -no-pie`, then flattened with `objcopy -O binary` to
`weave_os_kernel.bin`. It is 32-bit throughout (`-m32`), so there is no
long-mode transition — this is the simpler ancestor of the Rust port.

## 3. Interrupt and trap ABI (Rust microkernel)

- **IDT**: 256 gates; exceptions 0–31 (error-code vectors 8, 10–14, 17, 21
  push a CPU error code), PIC IRQs 0–15 mapped to vectors 32–47, everything
  else lands on `isr_default`.
- **PIC**: 8259 master/slave remapped to 32–47; all other IRQs masked.
- **PIT**: channel 0, mode 3, divisor for 1 kHz (`TIMER_TICKS` increments in
  IRQ0).
- **Trap frame** (offsets from the frame base after the XMM save):

  | Offset | Contents |
  |---:|---|
  | 0–255 | `xmm0..xmm15` (16 B each) |
  | 256–376 | `r15 r14 r13 r12 rbp rbx r11 r10 r9 r8 rdi rsi rdx rcx rax` |
  | 376 | vector |
  | 384 | error code |
  | 392 | `rip` |
  | 400 | `cs` |
  | 408 | `rflags` |
  | 416 / 424 | `rsp` / `ss` (kept valid for same-ring `iretq`) |
  | 432 | total frame size |

- **Switch primitive**: `frame_switch(new_base)` restores the target's XMM
  registers, GPRs and `iretq` frame, then `iretq`s directly into the resumed
  task. It never returns to the caller, so there is no handler continuation
  chain to unwind.
- **Accounting**: `rdtsc` samples around handlers and task bodies produce the
  `[jitter]` and `[sched]` log lines; the window is 1024 IRQs.

## 4. Scheduling

### 4.1 Bare-metal round robin

Both bare-metal kernels run **4 tasks** (`NTASK = 4`): task 0 is the shell,
tasks 1–3 are workers. Each task gets `TICKS_PER_SLICE = 10` timer ticks
(10 ms at 1 kHz). On expiry the kernel switches to the next runnable task and
records a schedule event (`t<from>->t<to>`, per-task CPU counters). The shell
runs inside the rotation, so console input is serviced only when task 0 is
scheduled — the design is cooperative in practice even though preemption is
real.

### 4.2 Hosted PCU scheduler

`PcuScheduler` models a pool of "PCUs" (processing compute units) and five
policies:

| Policy | Selection rule |
|---|---|
| `WAVE_MOE` | First `n` free PCUs, or the last `n` when a quantum is required. |
| `ROUND_ROBIN` | Cursor over the free list, wrapping. |
| `PRIORITY` | First `n` free PCUs (simplified; mirrors the Python model). |
| `ENTROPY_AWARE` | Evenly spaced samples across the free list. |
| `NEURO_WAVE` | Falls back to `WAVE_MOE` (no NN backend). |

Allocation clamps demand to available PCUs, removes chosen PCUs from the free
list, records a `ScheduleDecision` (pid, policy, PCUs, bitwidth, quantum,
timestamp) and increments per-policy counters. `release(pid)` returns the
PCUs, de-duplicates and sorts. `stats()` exposes total/free/allocated/
decisions plus per-policy counts.

### 4.3 Kuramoto meta-scheduler

The meta-scheduler maps workload to an oscillator frequency and a phase, then
maps phase to a policy:

```
ω_i = ω_base · (0.5 + 1.5 · (util + qr + ent + pr)/4)
dθ_i/dt = ω_i + K · (1/N) Σ_j sin(θ_j − θ_i)
policy = phase_to_policy(θ_zone)
```

`phase_to_policy` splits `[0, 2π)` into quarters: `WAVE_MOE`, `ROUND_ROBIN`,
`PRIORITY`, `ENTROPY_AWARE`. Initial phases come from `Mt19937::init_by_array
(&[42])` and `res53() * 2π`, which is **bit-exact** with CPython's
`random.seed(42)` (asserted to 1e-17 in `mt.rs`). The coherence
`r = |mean(e^{iθ})|` is reported for every decision; `NEURO_WAVE` is
intentionally unreachable from `phase_to_policy` (only explicit PCU allocation
can choose it). This is asserted in `tests/kernel_parity.rs`, including
`r > 0.9` after 4000 decisions.

## 5. Hosted core layers (`weave-os-core`)

### 5.1 Process layer

```
spawn ──▶ READY ──set_state──▶ RUNNING ──kill──▶ ZOMBIE ──reap──▶ DEAD
                                   │
                                   └── BLOCKED / SLEEPING / QUANTUM_WAIT
```

`ProcessManager::new` creates `kthreadd` (pid 1, domain `kernel`) and `init`
(pid 2, domain `system`) before returning. Spawns without an explicit parent
inherit `init` as `ppid`. `count()`/`list()` exclude DEAD entries; the PCB
keeps creation/start/exit timestamps so `lifetime_ms()` is computable while
alive. `ps_table()` renders the shell-style table.

### 5.2 Memory layer

48-bit address space (`1 << 48`), 4 KiB pages, cursor starts at one page so
the NULL page is never mapped. `alloc` rounds up, rejects duplicate names and
returns `Err` on exhaustion; the NUMA zone is `(base / (space/4)) % 4`.
`end()` is inclusive (`base + size − 1`). There is **no** page-table walk and
no physical backing: this is a VMA bookkeeping model, not an MMU.

### 5.3 IPC layer

A wave message is a 22-byte header plus a complex vector:

```
s32? no: u32 sender | u32 receiver | u8 type | u8 coherence·255 |
f64 timestamp_seconds (big-endian) | 4-byte message id
```

`Psi = Vec<(f32, f32)>` is serialised as little-endian `(re, im)` pairs,
matching `numpy.complex64.tobytes()`. `coherence = mean(|psi|)`. The message
id is FNV-1a here (documented substitute for Python's `sha1(payload)[:4]`).
`WaveChannel` is a bounded FIFO; `IpcRouter` owns named channels plus a
pid → channel subscription index.

### 5.4 Syscall layer

Numbers are grouped by subsystem:

| Range | Subsystem | State |
|---|---|---|
| 1–7 | process control (exit, fork, exec, wait, getpid, kill, nice) | implemented |
| 10–12 | memory (brk, mmap, munmap) | implemented |
| 20–25 | files (open, close, read, write, lseek, stat) | implemented over an in-memory path→bytes map |
| 30–33 | sockets (socket, connect, send, recv) | implemented as in-process mailbox loopback |
| 40–42 | PCU (alloc, free, quant_set) | implemented |
| 50–52 | IPC (create, send, recv) | implemented |
| 60–61 | quantum telemetry | explicit `ENOSYS` unless a `QtmBackend` is attached |
| 90–92 | telemetry (uptime, pcu stats, mem stats) | implemented |
| 100–105 | Kuramoto (yield, coupling, force, order param, register, affinity) | registered `ENOSYS` stubs |
| 120–125 | security/PQC (hmac, intent, filter, KEM, sign, QKD) | registered `ENOSYS` stubs |

Dispatch is a `HashMap<i32, Box<dyn Fn(&mut Self, &[Arg]) -> SyscallResult>>`.
The handler is temporarily removed to satisfy the borrow checker and
immediately re-inserted; unknown numbers return `errno 38`. `Arg` is a
tagged union (`Int`, `Str`, `Bytes`, `Psi`) and `SyscallResult` carries
`retval`, `err` and an optional string payload (`sys_read` returns bytes
hex-encoded because the payload type is `String`).

### 5.5 MT19937

`Mt19937` implements `init_genrand`, `init_by_array` and `res53` exactly as
CPython's `_randommodule.c` does for array seeds. It is the only source of
randomness in the core and exists solely to reproduce the Python scheduler's
initial phases.

## 6. Python service bridge (`serve`)

`serve` is a long-lived stdin/stdout process. The Python side spawns it and
writes one command per line; the kernel answers one line per command. It is a
protocol bridge, not an RPC framework: no framing, no escaping, no
authentication.

```
$ printf 'ping\nspawn svc user 3\nsched_alloc 1 6 wave_moe\nmem_stats\nexit\n' | serve
OK rust-core-serve v0.1 (weave-os-core, replacement of weave_summer_os python kernel)
OK pong
OK pid=3 state=READY
OK pcus=6 list=0,1,2,3,4,5 policy=WAVE_MOE
OK mb=0.0078 vmas=1
OK serve-exit
```

Commands: `ping`, `ps`, `spawn <name> <domain> <prio>`, `kill <pid>`,
`sched_alloc <pid> <demand> <policy>`, `sched_release <pid>`,
`dispatch <nr> [int|string args…]`, `mem_alloc <name> <size> <pid> [bits]`,
`mem_stats`, `meta_select <zone> <util> <qr> <ent> <pr>`, `meta_stats`,
`exit`. Responses begin with `OK` or `ERR`; key/value pairs are
space-separated, list values comma-separated. Because arguments are split on
whitespace, string arguments cannot contain spaces — a deliberate limitation
of the line protocol.

## 7. Linux `sched_class` prototype (`kernel_module`)

### 7.1 Control law in fixed point

Kernel space has no FPU context guarantee, so everything is Q16.16:

| Constant | Value | Meaning |
|---|---:|---|
| `Q16_ONE` | 65536 | 1.0 |
| `Q16_PI` / `Q16_2PI` | 205887 / 411775 | π, 2π |
| `KURAMOTO_DT_Q16` | 7 | 100 µs step |
| `KURAMOTO_K_DEFAULT` | 32768 | K = 0.5 |
| `KURAMOTO_N_MAX` | 256 | oscillators per runqueue |

`kuramoto_sin` uses a 256-entry table. The index is
`(phase · 2^32·256/411775 + 2^31) >> 32` — the reciprocal multiply avoids
integer division in the O(N²) coupling loop; rounding instead of truncation
halves the worst-case error (≤ 0.0123 rad). `kuramoto_sin_diff(a,b)` adds a
full turn before reducing so `a < b` cannot wrap modulo `2^32`.
`kuramoto_advance_phases` performs one explicit Euler step and returns `r`;
`kuramoto_order_parameter` returns `r` and optionally `ψ`.

### 7.2 Scheduler hooks and the switch detector

`struct sched_class` is populated with all 14 hooks: `enqueue_task`,
`dequeue_task`, `pick_next_task`, `task_tick`, `task_fork`, `switched_to`,
`switched_from`, `prio_changed`, `get_rr_interval`, `update_curr`,
`select_task_rq`, `set_next_task`, `put_prev_task`, `balance`. The
"switch detector" is the point where an oscillator's phase passes 2π: the
next task is the one whose phase is closest to its wrap point
(`kuramoto_distance_to_wrap`). Phase lives authoritatively in the per-CPU
runqueue array; the per-task `phase` field is a read-through cache (FIX-K3).

### 7.3 Tri-domain bridge and CPBL

- **L1 reflexive** — `cpbl_lookup` matches text against an rbtree keyed by
  FNV-1a hash; a hit above the confidence threshold dispatches directly.
- **L2 cognitive** — on a miss the task is escalated (`TD_ESCALATED`); in a
  real deployment this would be a userspace upcall, in this code it is
  recorded.
- **L3 meta-cognitive** — `cpbl_feedback` updates success/fail counts and
  confidence; `cpbl_inject` pushes learned patterns back into L1;
  `cpbl_update_lyapunov` stores `V = (1 − r)²`.

Syscalls 100–105 are the userspace surface (`yield_kuramoto`,
`set_phase_coupling`, `inject_force`, `get_order_param`,
`register_oscillator`, `set_phase_affinity`).

### 7.4 Why it is in-tree only

`sched_class` is a kernel-internal object. Out-of-tree modules cannot see
`struct rq`, cannot call `add_nr_running`/`sub_nr_running`/`rq_clock_task`/
`resched_curr`/`task_on_rq_queued`, and since Linux 5.9 cannot append to the
scheduler class list (`.next` is gone). `kuramoto_sched.c` therefore fails
fast with `#error` unless `KURAMOTO_IN_TREE` is defined. The only verified
path is to copy the sources into `kernel/sched/` of a kernel tree, add them to
`obj-y`, build and boot; `KERNEL_EVIDENCE_AUDIT.md` records one such QEMU boot
(`sched_class registered (K=32768, dt=100µs, Nmax=256)`).

**Extraction gap:** `kuramoto_sched.h` and `cpbl_kernel.h` both
`#include "../nostos/kernel/gen/kernel_state.h"`, a header generated from
`nostos/kernel/state.yaml` in the monorepo. It is not part of this export, so
even an in-tree build of these exact files would fail until it is supplied.
The host math test sidesteps this by including only `kuramoto_math.c`.

### 7.5 QIS decoder

`qis_decoder.c` is an independent `procfs` consumer of QIS v2.1 streams
(`/proc/qis_rx`, `/proc/qis_info`): 4-byte fixed-length families (QOP, WOP,
MOP/EWOP, TOP, POP, EMQ, BRH, LSU, SYS), with SYS subclasses 8/9 carrying
`K` and `dt`. It is **not** listed in the Makefile's `obj-m`, so it is
source-only in this repository.

## 8. C microkernel boot flow (verified)

`make` (gcc `-m32 -ffreestanding -fno-pie -nostdlib …`) produces
`weave_os_kernel.elf` (37,200 B) and `weave_os_kernel.bin` (16,428 B). Under
QEMU i386 the serial console shows:

```
=== Weave OS bare-metal microkernel boot ===
[kernel] 4 processes registered (Kuramoto pool)
[kernel] IDT+PIC ready, timer IRQ0 1kHz (multi-task, rdtsc stats)
Weave OS v0.1 (bare-metal x86) kernel loop
keyboard shell: help | status | kuramoto | tick | echo <txt>
$ [kernel] tick=0 procs=4 phases=8,76,143,211
...
[sched] tick=30 sw=3 t2->t0 cpu=10,10,10
```

This is the strongest runtime evidence in the repository. The Rust port links
but could not be booted here (see REVIEW.md F-02).

## 9. Trust and verification boundaries

| Claim | Proved by | Not proved by |
|---|---|---|
| Export integrity | `python verify.py` (65 SHA-256 hashes) | it says nothing about behaviour |
| Hosted core semantics | 12 cargo tests + `scenario` + `serve` transcript | it does not exercise the freestanding kernel |
| C math correctness | 23-assertion host test (gcc, stub headers) | it does not exercise `sched_class` or CPBL |
| C module shape | `validate_kernel_module.py`, 48 textual checks | no compiler is invoked |
| Bare-metal scheduling | QEMU boot log of the C kernel | Rust kernel boot, real hardware |
| Linux integration | historical QEMU in-tree boot (2026-08-17) | this checkout has no kernel tree |

The architectural rule is that **each layer may only claim what its own
executable check demonstrates**. Docs that mix these registers (for example
citing textual 48/48 as build evidence) are treated as defects — see
`kernel_module/KERNEL_EVIDENCE_AUDIT.md`'s own FIX-K11 note.

## 10. Extension points

- **New syscall**: add a `SyscallNumber` variant and an arm in `from_i32`,
  register a handler in `register_all`, add a parity test. Unimplemented
  numbers must stay `ENOSYS` rather than returning a fabricated success.
- **New scheduling policy**: extend `SchedulePolicy`, `pick_*` and
  `policy_stats`, then add it to the parity test's policy loop.
- **New service command**: add a match arm in `serve.rs` and document it in
  the protocol table above; keep one line in / one line out.
- **New kernel-module test**: extend `host_tests/` and the `make host-test`
  target rather than adding more regex checks; textual lint is explicitly
  named `lint-text`, not `check`.
- **New component**: it must be added to `PROVENANCE.json` at extraction time;
  hand-editing the manifest breaks the only integrity check this repo has.
