# kernel_module — Kuramoto OS / Tri-Domain OS Linux sched_class port

This directory ports the P0-1 **Kuramoto OS** continuous-time scheduler and the
P0-2 **Tri-Domain Bridge** cognitive architecture into a Linux kernel
`sched_class` module, as described in:

- P0-1 §7 future-work direction 3 (OS-level integration via `sched_class`)
- P0-2 §7 future-work direction 1 (Linux kernel `sched_class` port)

## Files

| File | Purpose |
|------|---------|
| `kuramoto_math.h` / `kuramoto_math.c` | Q16.16 fixed-point math: 256-entry sin table, phase advance (Euler integration of the Kuramoto ODE), order-parameter `r`/`ψ` computation. |
| `kuramoto_sched.h` / `kuramoto_sched.c` | The `sched_class` implementation. All required hooks: `enqueue_task`, `dequeue_task`, `pick_next_task`, `task_tick`, `task_fork`, `switched_to`, `switched_from`, `prio_changed`, `get_rr_interval`, `update_curr`, `select_task_rq`, `set_next_task`, `put_prev_task`, `balance`. |
| `cpbl_kernel.h` / `cpbl_kernel.c` | CPBL learning core: rbtree-backed pattern table, L2→L1 pattern injection, Lyapunov `V = (1−r)²` monitoring. |
| `tridomain_bridge.h` / `tridomain_bridge.c` | Tri-Domain Bridge: L1 reflexive classifier, L2 cognitive escalation, L3 meta-cognitive learning; syscall handlers 100–105. |
| `test_module.c` | Self-test module: exercises the math, CPBL learning, switch-detector logic, and inspects the `sched_class` hook table + syscall table on load. |
| `Makefile` | Standard out-of-tree kernel module build. |
| `validate_kernel_module.py` | Static validator: checks that all `sched_class` hooks, syscalls 100–105, CPBL learning, and Kuramoto advance are present. |

## Architecture

```
  kuramoto_sched.ko                 tridomain_bridge.ko
  ┌──────────────────────┐         ┌────────────────────────┐
  │ kuramoto_sched.c     │         │ tridomain_bridge.c     │
  │  (sched_class hooks) │         │  (L1/L2/L3 pipeline)   │
  │   #include ──────────┼─┐       │   #include ────────────┼─┐
  └──────────────────────┘ │       └────────────────────────┘ │
                           ▼                                  ▼
  ┌──────────────────────┐         ┌────────────────────────┐
  │ kuramoto_math.c      │         │ cpbl_kernel.c          │
  │  (sin table, ODE, r) │         │  (rbtree, Lyapunov V)  │
  └──────────────────────┘         └────────────────────────┘

  kuramoto_test.ko
  ┌──────────────────────┐
  │ test_module.c        │
  │  #include math.c     │
  │  #include cpbl.c     │
  │  (self-test on load) │
  └──────────────────────┘
```

The math and CPBL cores are textually `#include`d into their parent modules so
each `.ko` is self-contained, while remaining available as separate `.c` files
for inspection and validation.

## Building (on a Linux host with kernel headers)

```bash
cd kernel_module
make            # builds kuramoto_sched.ko, tridomain_bridge.ko, kuramoto_test.ko
make check      # runs the Python validator (no kernel headers needed)
```

## Loading

```bash
sudo insmod kuramoto_sched.ko      # registers the sched_class
sudo insmod tridomain_bridge.ko    # registers syscalls 100–105
sudo insmod kuramoto_test.ko       # runs self-tests, check dmesg
dmesg | grep kuramoto_test
```

Unload in reverse order:

```bash
sudo rmmod kuramoto_test
sudo rmmod tridomain_bridge
sudo rmmod kuramoto_sched
```

## Syscalls (100–105)

| Nr | Name | Signature |
|----|------|-----------|
| 100 | `yield_kuramoto` | `long yield_kuramoto(void)` — reset calling task's phase to 0 |
| 101 | `set_phase_coupling` | `long set_phase_coupling(int pid, u32 K)` — set per-task coupling K |
| 102 | `inject_force` | `long inject_force(int pid, s32 force, u64 duration_ns)` — discrete→continuous impulse |
| 103 | `get_order_param` | `long get_order_param(void)` — read global order parameter r |
| 104 | `register_oscillator` | `long register_oscillator(int domain, u32 omega, u32 phase)` — register E/M/P oscillator |
| 105 | `set_phase_affinity` | `long set_phase_affinity(int pid, int *peers, int n)` — declare peer set |

## sched_class hooks

The three required hooks map directly onto the reference simulator:

| `sched_class` hook | Maps to (ChronoScheduler) |
|--------------------|---------------------------|
| `enqueue_task` | `register(pid, …)` |
| `dequeue_task` | `unregister(pid)` |
| `pick_next_task` | switch detector (phase wraps past 2π) |

Full hooks implemented: `enqueue_task`, `dequeue_task`, `pick_next_task`,
`task_tick`, `task_fork`, `switched_to`, `switched_from`, `prio_changed`,
`get_rr_interval`, `update_curr`, `select_task_rq`, `set_next_task`,
`put_prev_task`, `balance`.

## Fixed-point arithmetic

All angles and frequencies use Q16.16 fixed point (no floating point in
kernel space).  Key constants:

- `Q16_ONE = 65536` (1.0)
- `Q16_2PI = 411775` (2π)
- `Q16_PI = 205887` (π)
- `KURAMOTO_DT_Q16 = 7` (100 µs in Q16.16 seconds)

The 256-entry sine table stores `sin(2π·i/256) × 65536` for `i ∈ [0, 256)`.
