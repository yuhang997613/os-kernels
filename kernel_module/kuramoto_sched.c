// kuramoto_sched.c — Kuramoto continuous-time scheduler sched_class port.
//
// P0-1 §7 future-work direction 3: ports the user-space ChronoScheduler
// reference into a real Linux kernel sched_class.  The three required
// hooks — enqueue_task, dequeue_task, pick_next_task — map directly onto
// the reference simulator's register / unregister / switch-detector.
//
// Build: see Makefile.  This module textually #includes kuramoto_math.c
// so the fixed-point math is compiled into the same .ko.
//
// ── Build-mode notice (FIX-K10, KERNEL_DEEP_DIVE.md) ─────────────────
//
// This file CANNOT be built as an out-of-tree .ko on any modern kernel.
// sched_class depends on symbols mainline simply does not export:
//
//   add_nr_running / sub_nr_running / rq_clock_task / resched_curr /
//   task_on_rq_queued   — internal to kernel/sched/sched.h
//   struct rq           — not visible to external modules
//   DEQUEUE_SLEEP       — internal enum
//   .next in sched_class — removed in 5.9 (replaced by __sched_class_##name)
//
// That is precisely why sched_ext exists from 6.12 onwards.  Measured
// failures are recorded in KERNEL_EVIDENCE_AUDIT.md (2026-08-15 and
// 2026-08-22 entries).
//
// The ONLY verified-working build mode is in-tree: drop this file into
// kernel/sched/ of a kernel source tree, add it to the Makefile and build
// the kernel (obj-y).  See tools/kuramoto_vm/ for the reproduction recipe.
//
// Rather than emit a wall of confusing "implicit declaration" errors, we
// fail fast with an explanation when KURAMOTO_IN_TREE is not defined.
// Pass -DKURAMOTO_IN_TREE=1 (the in-tree Makefile fragment does) to build.
//
#ifndef KURAMOTO_IN_TREE
#error "kuramoto_sched.c requires an in-tree build: sched_class internals " \
       "(struct rq, add_nr_running, resched_curr, DEQUEUE_SLEEP) are not " \
       "exported to external modules. Copy this file into kernel/sched/, " \
       "add kuramoto_sched.o to obj-y, and build with -DKURAMOTO_IN_TREE=1. " \
       "See kernel_module/KERNEL_EVIDENCE_AUDIT.md and tools/kuramoto_vm/."
#endif

#include <linux/module.h>
#include <linux/version.h>      /* LINUX_VERSION_CODE (FIX-K10) */
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/sched/task.h>
#include <linux/rbtree.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/percpu.h>
#include <linux/cpumask.h>
#include <linux/atomic.h>
#include <linux/sched/signal.h>
#include <linux/sched/rt.h>

/* Textual include: compile the math into this module. */
#include "kuramoto_math.c"

#include "kuramoto_sched.h"

#define KURAMOTO_DT_US		100	/* 100 µs integration step */
#define KURAMOTO_ADVANCE_INTERVAL_NS  100000ULL

/* ── Per-CPU runqueue ───────────────────────────────────────── */
DEFINE_PER_CPU(struct kuramoto_rq, kuramoto_runqueues);

/* ── Global scheduler state ─────────────────────────────────── */
static struct kuramoto_sched_state g_state = {
	.registered	= 0,
	.n_tasks	= 0,
	.n_switches	= 0,
	.n_advances	= 0,
};

struct kuramoto_sched_state *kuramoto_get_state(void)
{
	return &g_state;
}

/* ── Default omega from nice value (1.5^nice scaling, CFS-style) ─ */
u32 kuramoto_omega_from_nice(int nice)
{
	/* Base ω₀ = 2π/1ms ≈ 6283 rad/s.  In Q16.16 that's ≈ 411_505_152
	 * which overflows u32, so we scale down: use a base of 2π/s and
	 * let the coupling drive the effective rate.  For a kernel demo
	 * a base of 0x10000 (1.0 rad/s) with nice weighting is enough. */
	u32 base = Q16_ONE;	/* 1.0 rad/s in Q16.16 */
	int delta = nice - 0;

	if (delta < -20)
		delta = -20;
	if (delta > 19)
		delta = 19;
	/* 1.5^(-delta) ≈ shift; approximate with 0.7× per nice level. */
	if (delta < 0) {
		int steps = -delta;
		while (steps-- > 0)
			base += (base >> 1);	/* ×1.5 per step */
	} else {
		int steps = delta;
		while (steps-- > 0)
			base -= (base >> 2);	/* ÷~1.33 per step */
	}
	if (base == 0)
		base = 1;
	return base;
}

/* ── Task info allocation ───────────────────────────────────── */
static struct kuramoto_task_info *
kuramoto_alloc_info(struct task_struct *p)
{
	struct kuramoto_task_info *kti;

	kti = kzalloc(sizeof(*kti), GFP_ATOMIC);
	if (!kti)
		return NULL;
	kti->task = p;
	kti->phase = 0;
	kti->omega = kuramoto_omega_from_nice(task_nice(p));
	kti->coupling_K = KURAMOTO_K_DEFAULT;
	kti->priority_offset = 0;
	kti->domain = KDOM_ELECTRONIC;
	kti->flags = 0;
	kti->last_run_ns = 0;
	kti->sum_exec_ns = 0;
	kti->osc_index = -1;
	INIT_LIST_HEAD(&kti->run_list);
	if (rt_prio(p->prio))
		kti->flags |= KURAMOTO_FLAG_PRIORITY;
	return kti;
}

/* Attach/detach the kuramoto_task_info to a task_struct.
 *
 * The canonical kernel approach embeds sched_info into task_struct;
 * for a loadable module we store the pointer in a small hash table
 * keyed by task pointer so we do not need to patch task_struct. */
static DEFINE_SPINLOCK(kti_table_lock);
static struct kuramoto_task_info *kti_table[1024];
#define KTI_HASH(p)  (((unsigned long)(p) >> 6) & 1023)

static void kti_attach(struct task_struct *p, struct kuramoto_task_info *kti)
{
	unsigned long flags;
	int idx = KTI_HASH(p);

	spin_lock_irqsave(&kti_table_lock, flags);
	/* Linear probe for a free slot starting at idx. */
	for (int i = 0; i < 1024; i++) {
		int slot = (idx + i) & 1023;
		if (!kti_table[slot]) {
			kti_table[slot] = kti;
			spin_unlock_irqrestore(&kti_table_lock, flags);
			return;
		}
	}
	spin_unlock_irqrestore(&kti_table_lock, flags);
	/* Table full — the info is still reachable from the runqueue. */
}

struct kuramoto_task_info *kuramoto_task_info(struct task_struct *p)
{
	unsigned long flags;
	int idx = KTI_HASH(p);
	struct kuramoto_task_info *ret = NULL;

	spin_lock_irqsave(&kti_table_lock, flags);
	for (int i = 0; i < 1024; i++) {
		int slot = (idx + i) & 1023;
		if (kti_table[slot] && kti_table[slot]->task == p) {
			ret = kti_table[slot];
			break;
		}
	}
	spin_unlock_irqrestore(&kti_table_lock, flags);
	return ret;
}

static void kti_detach(struct task_struct *p)
{
	unsigned long flags;
	int idx = KTI_HASH(p);

	spin_lock_irqsave(&kti_table_lock, flags);
	for (int i = 0; i < 1024; i++) {
		int slot = (idx + i) & 1023;
		if (kti_table[slot] && kti_table[slot]->task == p) {
			kti_table[slot] = NULL;
			break;
		}
	}
	spin_unlock_irqrestore(&kti_table_lock, flags);
}

/* ── Helper: advance the per-CPU Kuramoto field ─────────────── */
static void kuramoto_advance_rq(struct kuramoto_rq *krq)
{
	u64 now = ktime_get_ns();

	if (krq->n_oscillators <= 0)
		return;
	if (now - krq->last_advance_ns < KURAMOTO_ADVANCE_INTERVAL_NS)
		return;

	krq->r_current = kuramoto_advance_phases(krq->phases, krq->omegas,
						 krq->n_oscillators,
						 krq->K, KURAMOTO_DT_Q16);
	krq->last_advance_ns = now;
	g_state.n_advances++;
}

/* NOTE (FIX-K3): kuramoto_phase_of() / kuramoto_set_phase() live in
 * kuramoto_sched.h — tridomain_bridge.c needs them too.  Always mutate
 * the phase through them; never touch kti->phase directly. */

/* ── Helper: register a task as an oscillator in the rq field ── */
static int kuramoto_register_osc(struct kuramoto_rq *krq,
				 struct kuramoto_task_info *kti)
{
	int idx;

	if (krq->n_oscillators >= KURAMOTO_N_MAX)
		return -ENOSPC;
	idx = krq->n_oscillators;
	krq->phases[idx] = kti->phase;
	krq->omegas[idx] = kti->omega;
	krq->owners[idx] = kti;		/* FIX-K4: reverse map for fixups */
	krq->n_oscillators++;
	kti->osc_index = idx;
	return 0;
}

static void kuramoto_unregister_osc(struct kuramoto_rq *krq,
				    struct kuramoto_task_info *kti)
{
	int idx = kti->osc_index;
	int last;

	if (idx < 0 || idx >= krq->n_oscillators)
		return;
	last = krq->n_oscillators - 1;
	if (idx != last) {
		/* Swap with last to keep the array compact. */
		krq->phases[idx] = krq->phases[last];
		krq->omegas[idx] = krq->omegas[last];
		krq->owners[idx] = krq->owners[last];
		/*
		 * FIX-K4 (KERNEL_DEEP_DIVE.md): the task whose oscillator was
		 * at `last` now lives at idx, so its osc_index must follow.
		 * The old code carried exactly this comment but no code, so
		 * the moved task kept indexing `last` — which is out of bounds
		 * once n_oscillators-- runs — and read/wrote another task's
		 * phase (or garbage) from then on.
		 */
		if (krq->owners[idx])
			krq->owners[idx]->osc_index = idx;
	}
	krq->owners[last] = NULL;
	krq->n_oscillators--;
	kti->osc_index = -1;
}

/* ═══════════════════════════════════════════════════════════════
 *  sched_class hooks
 * ═══════════════════════════════════════════════════════════════ */

/* enqueue_task_kuramoto: register a runnable task (maps to ChronoScheduler.register). */
static void
enqueue_task_kuramoto(struct rq *rq, struct task_struct *p, int flags)
{
	struct kuramoto_rq *krq = this_cpu_ptr(&kuramoto_runqueues);
	struct kuramoto_task_info *kti;
	unsigned long irq_flags;

	kti = kuramoto_task_info(p);
	if (!kti) {
		kti = kuramoto_alloc_info(p);
		if (!kti)
			return;
		kti_attach(p, kti);
		g_state.n_tasks++;
	}

	raw_spin_lock_irqsave(&krq->lock, irq_flags);
	list_add_tail(&kti->run_list, &krq->runnable);
	krq->nr_running++;
	add_nr_running(rq, 1);
	if (kti->osc_index < 0)
		kuramoto_register_osc(krq, kti);
	raw_spin_unlock_irqrestore(&krq->lock, irq_flags);
}

/* dequeue_task_kuramoto: unregister a task (maps to ChronoScheduler.unregister). */
static void
dequeue_task_kuramoto(struct rq *rq, struct task_struct *p, int flags)
{
	struct kuramoto_rq *krq = this_cpu_ptr(&kuramoto_runqueues);
	struct kuramoto_task_info *kti;
	unsigned long irq_flags;

	kti = kuramoto_task_info(p);
	if (!kti)
		return;

	raw_spin_lock_irqsave(&krq->lock, irq_flags);
	if (!list_empty(&kti->run_list)) {
		list_del_init(&kti->run_list);
		krq->nr_running--;
		sub_nr_running(rq, 1);
	}
	kuramoto_unregister_osc(krq, kti);
	raw_spin_unlock_irqrestore(&krq->lock, irq_flags);

	/* Free the info if the task is exiting. */
	if (flags & DEQUEUE_SLEEP) {
		kti_detach(p);
		kfree(kti);
		g_state.n_tasks--;
	}
}

/* pick_next_task_kuramoto: the switch detector — fire when a phase wraps past 2π. */
static struct task_struct *
pick_next_task_kuramoto(struct rq *rq)
{
	struct kuramoto_rq *krq = this_cpu_ptr(&kuramoto_runqueues);
	struct kuramoto_task_info *kti, *best = NULL;
	u32 min_dist = U32_MAX;
	unsigned long irq_flags;

	raw_spin_lock_irqsave(&krq->lock, irq_flags);

	if (krq->nr_running == 0) {
		raw_spin_unlock_irqrestore(&krq->lock, irq_flags);
		return NULL;
	}

	/* Advance the Kuramoto phase field. */
	kuramoto_advance_rq(krq);

	/* Switch detector: pick the task whose phase is closest to the
	 * 2π wrap point.  This is the continuous-time analogue of CFS's
	 * "leftmost vruntime" — the task that is about to expire. */
	list_for_each_entry(kti, &krq->runnable, run_list) {
		/* FIX-K3: read the field, not the never-updated snapshot. */
		u32 dist = kuramoto_distance_to_wrap(kuramoto_phase_of(krq, kti));

		if (dist < min_dist) {
			min_dist = dist;
			best = kti;
		}
	}

	if (best) {
		/*
		 * Reset the chosen task's phase (it has "wrapped").
		 *
		 * FIX-K3: this must write back into the field.  The old code
		 * only cleared best->phase (the cache) and left
		 * krq->phases[osc_index] advancing from its pre-reset value;
		 * the next task_tick then copied the field back over the
		 * cache, silently undoing the reset.
		 */
		kuramoto_set_phase(krq, best, 0);
		if (best->osc_index >= 0)
			best->task->se.exec_start = rq_clock_task(rq);
		krq->last_switch_ns = ktime_get_ns();
		g_state.n_switches++;
		raw_spin_unlock_irqrestore(&krq->lock, irq_flags);
		return best->task;
	}

	raw_spin_unlock_irqrestore(&krq->lock, irq_flags);
	return NULL;
}

/* task_tick_kuramoto: periodic tick — advance phases & maybe resched. */
static void
task_tick_kuramoto(struct rq *rq, struct task_struct *p, int queued)
{
	struct kuramoto_rq *krq = this_cpu_ptr(&kuramoto_runqueues);
	struct kuramoto_task_info *kti;
	unsigned long irq_flags;

	raw_spin_lock_irqsave(&krq->lock, irq_flags);
	kuramoto_advance_rq(krq);

	kti = kuramoto_task_info(p);
	if (kti && kti->osc_index >= 0) {
		/*
		 * FIX-K3: refresh the cache from the field.  The old code did
		 * this too, but only for `p` — the currently running task —
		 * which is why every other task's snapshot was stale.
		 */
		u32 phase = kuramoto_phase_of(krq, kti);

		kti->phase = phase;
		/* If this task's phase has wrapped, request resched.
		 * (FIX-K5: kuramoto_advance_phases now reduces modulo 2π, so
		 * this branch is defensive only — but it must still write
		 * through, hence kuramoto_set_phase.) */
		if (phase >= Q16_2PI) {
			kuramoto_set_phase(krq, kti, 0);
			resched_curr(rq);
		}
	}
	raw_spin_unlock_irqrestore(&krq->lock, irq_flags);
}

/* task_fork_kuramoto: initialise phase state for a new task. */
static void
task_fork_kuramoto(struct task_struct *p)
{
	struct kuramoto_task_info *kti;

	kti = kuramoto_alloc_info(p);
	if (!kti)
		return;
	kti_attach(p, kti);
	g_state.n_tasks++;
}

/* update_curr_kuramoto: accumulate runtime statistics. */
static void
update_curr_kuramoto(struct rq *rq)
{
	struct task_struct *curr = rq->curr;
	struct kuramoto_task_info *kti;
	u64 now = rq_clock_task(rq);
	u64 delta;

	if (!curr)
		return;

	kti = kuramoto_task_info(curr);
	if (!kti)
		return;

	delta = now - curr->se.exec_start;
	if ((s64)delta < 0)
		delta = 0;
	kti->sum_exec_ns += delta;
	curr->se.exec_start = now;
}

/* switched_to_kuramoto: a task entered this sched_class. */
static void
switched_to_kuramoto(struct rq *rq, struct task_struct *p)
{
	struct kuramoto_task_info *kti;

	kti = kuramoto_task_info(p);
	if (!kti) {
		kti = kuramoto_alloc_info(p);
		if (!kti)
			return;
		kti_attach(p, kti);
		g_state.n_tasks++;
	}
	if (task_on_rq_queued(p))
		resched_curr(rq);
}

/* switched_from_kuramoto: a task left this sched_class. */
static void
switched_from_kuramoto(struct rq *rq, struct task_struct *p)
{
	struct kuramoto_rq *krq = this_cpu_ptr(&kuramoto_runqueues);
	struct kuramoto_task_info *kti;
	unsigned long irq_flags;

	kti = kuramoto_task_info(p);
	if (!kti)
		return;

	raw_spin_lock_irqsave(&krq->lock, irq_flags);
	if (!list_empty(&kti->run_list)) {
		list_del_init(&kti->run_list);
		krq->nr_running--;
	}
	kuramoto_unregister_osc(krq, kti);
	raw_spin_unlock_irqrestore(&krq->lock, irq_flags);
}

/* prio_changed_kuramoto: priority change → recompute ω. */
static void
prio_changed_kuramoto(struct rq *rq, struct task_struct *p, int oldprio)
{
	struct kuramoto_task_info *kti = kuramoto_task_info(p);

	if (!kti)
		return;
	kti->omega = kuramoto_omega_from_nice(task_nice(p));
	if (rt_prio(p->prio))
		kti->flags |= KURAMOTO_FLAG_PRIORITY;
	else
		kti->flags &= ~KURAMOTO_FLAG_PRIORITY;
	if (task_on_rq_queued(p) && rq->curr != p)
		resched_curr(rq);
}

/* get_rr_interval_kuramoto: round-robin interval = period 2π/ω. */
static unsigned int
get_rr_interval_kuramoto(struct rq *rq, struct task_struct *p)
{
	struct kuramoto_task_info *kti = kuramoto_task_info(p);

	if (!kti || kti->omega == 0)
		return 1;	/* 1 ms fallback */
	/*
	 * T = 2π / ω, converted to milliseconds.
	 *
	 * FIX-K13 (KERNEL_DEEP_DIVE.md): the old comment claimed
	 * "(Q16_2PI << 16) / ω", which is wrong on two counts — an extra
	 * 2^16 factor and no ms conversion.  The expression below is the
	 * correct one: Q16_2PI / ω is the period in seconds (both operands
	 * are Q16.16 so the scaling cancels), and × 1000 yields ms.
	 */
	return (unsigned int)div_u64((u64)Q16_2PI * 1000, kti->omega);
}

/* select_task_rq_kuramoto: pick a CPU for a waking task (SMP). */
static int
select_task_rq_kuramoto(struct task_struct *p, int cpu, int flags)
{
	int best_cpu = cpu;
	int best_load = INT_MAX;
	int c;

	/* Pick the least-loaded CPU among the allowed set. */
	for_each_cpu(c, p->cpus_ptr) {
		struct kuramoto_rq *krq = &per_cpu(kuramoto_runqueues, c);
		int load = krq->nr_running;

		if (load < best_load) {
			best_load = load;
			best_cpu = c;
		}
	}
	return best_cpu;
}

/* set_next_task_kuramoto: called when the task is about to run. */
static void
set_next_task_kuramoto(struct rq *rq, struct task_struct *p, bool first)
{
	struct kuramoto_task_info *kti = kuramoto_task_info(p);

	if (kti) {
		struct kuramoto_rq *krq = this_cpu_ptr(&kuramoto_runqueues);

		kti->last_run_ns = ktime_get_ns();
		/* FIX-K3: write through to the field, not just the cache. */
		kuramoto_set_phase(krq, kti, 0);
	}
	p->se.exec_start = rq_clock_task(rq);
}

/* put_prev_task_kuramoto: called when the current task is being replaced. */
static void
put_prev_task_kuramoto(struct rq *rq, struct task_struct *p)
{
	update_curr_kuramoto(rq);
}

/* balance_kuramoto: SMP load balance hook (returns true if pulled tasks). */
static int
balance_kuramoto(struct rq *rq, struct task_struct *prev, struct rq_flags *rf)
{
	/* No cross-CPU migration in the reference port; rely on
	 * select_task_rq for placement. */
	return 0;
}

/* ── sched_class structure ────────────────────────────────────
 *
 * The sched_class interface requires only three hooks for the
 * Kuramoto port (enqueue_task, dequeue_task, pick_next_task); the
 * remaining hooks are provided for full kernel integration.
 */
const struct sched_class kuramoto_sched_class = {
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 9, 0)
	/*
	 * FIX-K10 (KERNEL_DEEP_DIVE.md): Linux < 5.9 chained scheduling
	 * classes through an explicit .next pointer.  From 5.9 on the
	 * classes are collected into a linker-built list via
	 * __sched_class_##name and the member no longer exists — leaving it
	 * in is a hard "has no member named 'next'" build failure on every
	 * modern kernel.
	 */
	.next			= NULL,
#endif
	.enqueue_task		= enqueue_task_kuramoto,
	.dequeue_task		= dequeue_task_kuramoto,
	.yield_task		= NULL,
	.yield_to_task		= NULL,
	.wakeup_preempt		= NULL,

	.pick_next_task		= pick_next_task_kuramoto,
	.put_prev_task		= put_prev_task_kuramoto,
	.set_next_task		= set_next_task_kuramoto,

	.balance		= balance_kuramoto,
	.select_task_rq		= select_task_rq_kuramoto,
	.migrate_task_rq	= NULL,

	.task_tick		= task_tick_kuramoto,
	.task_fork		= task_fork_kuramoto,
	.task_dead		= NULL,

	.switched_to		= switched_to_kuramoto,
	.switched_from		= switched_from_kuramoto,
	.prio_changed		= prio_changed_kuramoto,

	.get_rr_interval	= get_rr_interval_kuramoto,
	.update_curr		= update_curr_kuramoto,

#ifdef CONFIG_UCLAMP_TASK
	.uclamp_enabled		= 0,
#endif
};

/* ── Registration (module load/unload) ──────────────────────── */
int kuramoto_sched_register(void)
{
	int cpu;

	if (g_state.registered)
		return -EBUSY;

	for_each_possible_cpu(cpu) {
		struct kuramoto_rq *krq = &per_cpu(kuramoto_runqueues, cpu);

		INIT_LIST_HEAD(&krq->runnable);
		krq->nr_running = 0;
		krq->n_oscillators = 0;
		krq->K = KURAMOTO_K_DEFAULT;
		krq->r_current = 0;
		krq->psi_current = 0;
		krq->last_switch_ns = ktime_get_ns();
		krq->last_advance_ns = ktime_get_ns();
		raw_spin_lock_init(&krq->lock);
		g_state.cpus[cpu] = krq;
	}

	g_state.registered = 1;
	pr_info("kuramoto_sched: sched_class registered (K=%u, dt=%uµs, Nmax=%d)\n",
		KURAMOTO_K_DEFAULT, KURAMOTO_DT_US, KURAMOTO_N_MAX);
	return 0;
}

void kuramoto_sched_unregister(void)
{
	int cpu;

	if (!g_state.registered)
		return;

	for_each_possible_cpu(cpu) {
		struct kuramoto_rq *krq = &per_cpu(kuramoto_runqueues, cpu);
		struct kuramoto_task_info *kti, *tmp;
		unsigned long flags;

		raw_spin_lock_irqsave(&krq->lock, flags);
		list_for_each_entry_safe(kti, tmp, &krq->runnable, run_list) {
			list_del_init(&kti->run_list);
			kfree(kti);
		}
		krq->nr_running = 0;
		krq->n_oscillators = 0;
		raw_spin_unlock_irqrestore(&krq->lock, flags);
	}

	/* Clear the kti hash table. */
	for (int i = 0; i < 1024; i++)
		kti_table[i] = NULL;

	g_state.registered = 0;
	pr_info("kuramoto_sched: sched_class unregistered (switches=%llu, advances=%llu)\n",
		g_state.n_switches, g_state.n_advances);
}

/* ── Export symbols for the test module ─────────────────────── */
EXPORT_SYMBOL(kuramoto_sched_class);
EXPORT_SYMBOL(kuramoto_get_state);
EXPORT_SYMBOL(kuramoto_sched_register);
EXPORT_SYMBOL(kuramoto_sched_unregister);
EXPORT_SYMBOL(kuramoto_task_info);
EXPORT_SYMBOL(kuramoto_omega_from_nice);
EXPORT_SYMBOL(kuramoto_runqueues);

/* ── Module init / exit ─────────────────────────────────────── */
static int __init kuramoto_sched_init(void)
{
	int ret = kuramoto_sched_register();

	if (ret)
		pr_err("kuramoto_sched: registration failed (%d)\n", ret);
	return ret;
}

static void __exit kuramoto_sched_exit(void)
{
	kuramoto_sched_unregister();
}

module_init(kuramoto_sched_init);
module_exit(kuramoto_sched_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("[ANONYMIZED]");
MODULE_DESCRIPTION("Kuramoto OS continuous-time scheduler sched_class port (P0-1)");
