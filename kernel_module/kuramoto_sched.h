/* kuramoto_sched.h — Kuramoto continuous-time scheduler sched_class.
 *
 * Maps the P0-1 ChronoScheduler onto the Linux sched_class interface.
 * The three required hooks (enqueue_task, dequeue_task, pick_next_task)
 * map directly onto register / unregister / switch-detector.
 */
#ifndef _KURAMOTO_SCHED_H
#define _KURAMOTO_SCHED_H

#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/sched.h>
#include "kuramoto_math.h"

/* ── Domain identifiers (P0-1 §4.2 three-domain integration) ── */
/* U4: 物理域编号改为引用唯一权威产物 nostos/kernel/gen/kernel_state.h,
 * 不再在本文件硬写 (此前与 SSOT 是两份独立定义, 改一处会漏另一处)。 */
#include "../nostos/kernel/gen/kernel_state.h"

enum kuramoto_domain {
	KDOM_ELECTRONIC = KPD_ELECTRONIC,   /* CMOS ring oscillator */
	KDOM_MAGNETIC   = KPD_MAGNETIC,     /* MTJ spin-torque      */
	KDOM_PHOTONIC   = KPD_PHOTONIC,     /* Laser rate equation  */
};

/* ── Task flags ─────────────────────────────────────────────── */
#define KURAMOTO_FLAG_QUANTUM   0x01   /* Quantum-bearing task      */
#define KURAMOTO_FLAG_PRIORITY  0x02   /* High-priority task        */
#define KURAMOTO_FLAG_REFLEX    0x04   /* L1 reflexive domain task  */
#define KURAMOTO_FLAG_COGNITIVE 0x08   /* L2 cognitive domain task  */

/* ── Extended task info ─────────────────────────────────────── */
struct kuramoto_task_info {
	struct task_struct	*task;
	struct list_head	 run_list;
	/*
	 * FIX-K3 (KERNEL_DEEP_DIVE.md): `phase` is now a *read-through cache*
	 * only.  The single source of truth for θ_i is
	 * `krq->phases[osc_index]`.  Old code kept two independent copies and
	 * only ever synced the *current* task (in task_tick_kuramoto), so
	 * every other task's snapshot stayed at its enqueue value (0) —
	 * distance_to_wrap(0) = 2π made all tasks tie and pick_next_task
	 * degenerated into "always take the list head", i.e. plain FIFO.
	 *
	 * Never read/write this field directly; use kuramoto_phase_of() /
	 * kuramoto_set_phase() so cache and field stay consistent.
	 */
	u32			 phase;            /* θ_i cache (Q16.16) */
	u32			 omega;            /* ω_i (Q16.16) */
	u32			 coupling_K;       /* per-task K   */
	u32			 priority_offset;  /* phase offset */
	int			 domain;           /* enum kuramoto_domain */
	int			 flags;
	u64			 last_run_ns;      /* last dispatch time */
	u64			 sum_exec_ns;      /* total runtime */
	int			 osc_index;        /* index into rq phase array */
};

/* ── Per-CPU runqueue ───────────────────────────────────────── */
struct kuramoto_rq {
	struct list_head	 runnable;       /* runnable tasks */
	int			 nr_running;     /* count */
	u64			 last_switch_ns; /* last ctx switch time */
	u64			 last_advance_ns;/* last Kuramoto step time */

	/* Kuramoto phase field — θ_i / ω_i 的唯一真值 (FIX-K3) */
	u32			 phases[KURAMOTO_N_MAX];  /* θ_i (Q16.16) */
	u32			 omegas[KURAMOTO_N_MAX];  /* ω_i (Q16.16) */
	/*
	 * FIX-K4 (KERNEL_DEEP_DIVE.md): reverse map slot → owner task.
	 * kuramoto_unregister_osc() compacts the arrays by swapping the last
	 * slot into the freed one, but the old code never updated the moved
	 * task's osc_index — it kept pointing at `last`, which is out of
	 * bounds after n_oscillators--.  owners[] lets us fix it up.
	 */
	struct kuramoto_task_info *owners[KURAMOTO_N_MAX];
	int			 n_oscillators;            /* current count */
	u32			 K;                         /* coupling strength */

	/* Order parameter (r, ψ) */
	u32			 r_current;     /* |mean(e^{iθ})| Q16.16 */
	u32			 psi_current;   /* arg(mean(e^{iθ})) Q16.16 */

	raw_spinlock_t	 lock;
};

/* ── Single source of truth for θ_i (FIX-K3) ─────────────────────
 *
 * Before this fix the module kept two phase variables: krq->phases[] (the
 * field, advanced by kuramoto_advance_rq) and kti->phase (a per-task
 * snapshot, read by pick_next_task_kuramoto).  The only sync point was
 * task_tick_kuramoto, and it only synced the *currently running* task —
 * so every other task's snapshot stayed at its enqueue-time value (0).
 * distance_to_wrap(0) = 2π is the maximum possible distance, so all
 * runnable tasks tied and the strict `<` comparison always kept the first
 * list entry: the "switch detector" degenerated into FIFO and the
 * continuous-time scheduler was continuous in name only.
 *
 * kuramoto_phase_of() / kuramoto_set_phase() are the only sanctioned
 * accessors; they keep cache and field consistent, and the setter reduces
 * modulo 2π so neither copy can drift out of range (FIX-K5).
 *
 * Declared in the header because tridomain_bridge.c (syscalls 100-105)
 * also mutates the phase and must obey the same invariant.
 */
static inline u32 kuramoto_phase_of(const struct kuramoto_rq *krq,
				    const struct kuramoto_task_info *kti)
{
	if (!kti)
		return 0;
	if (kti->osc_index < 0 || kti->osc_index >= krq->n_oscillators)
		return kti->phase;	/* not registered: fall back to cache */
	return krq->phases[kti->osc_index];
}

static inline void kuramoto_set_phase(struct kuramoto_rq *krq,
				      struct kuramoto_task_info *kti, u32 v)
{
	if (!kti)
		return;
	kti->phase = v % Q16_2PI;
	if (kti->osc_index >= 0 && kti->osc_index < krq->n_oscillators)
		krq->phases[kti->osc_index] = kti->phase;
}

/* ── Global scheduler state ─────────────────────────────────── */
struct kuramoto_sched_state {
	int			 registered;     /* sched_class registered */
	int			 n_tasks;        /* total tasks tracked */
	u64			 n_switches;     /* total pick_next calls */
	u64			 n_advances;     /* total phase advances */
	struct kuramoto_rq	*cpus[NR_CPUS];  /* per-cpu rq pointers */
};

/* ── API exported to test module ────────────────────────────── */

/* Per-CPU runqueue storage (defined in kuramoto_sched.c). */
DECLARE_PER_CPU(struct kuramoto_rq, kuramoto_runqueues);

/* The sched_class structure (for validator / test inspection). */
extern const struct sched_class kuramoto_sched_class;

/* Global state accessor. */
struct kuramoto_sched_state *kuramoto_get_state(void);

/* Register/unregister the sched_class (called from module init). */
int  kuramoto_sched_register(void);
void kuramoto_sched_unregister(void);

/* Locate a task's kuramoto info (or NULL). */
struct kuramoto_task_info *kuramoto_task_info(struct task_struct *p);

/* Helper: default omega derived from nice value (1.5^nice scaling). */
u32 kuramoto_omega_from_nice(int nice);

#endif /* _KURAMOTO_SCHED_H */
