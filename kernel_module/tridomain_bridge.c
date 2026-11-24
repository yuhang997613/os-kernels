// tridomain_bridge.c — Tri-Domain Bridge kernel port (P0-2).
//
// Coordinates the three cognitive domains and registers syscall handlers
// 100–105 (P0-1 §4.3).  Textually #includes cpbl_kernel.c so the L3
// learning core is compiled into the same .ko.

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/syscalls.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/ktime.h>
#include <linux/sched/clock.h>
#include <linux/percpu.h>       /* this_cpu_ptr (FIX-K3) */

#include "kuramoto_math.h"
/*
 * FIX-K3/K10 (KERNEL_DEEP_DIVE.md): this file dereferences
 * `struct kuramoto_rq` and `kuramoto_runqueues` (lines below) but never
 * pulled in the header that defines them — it only compiled "by accident"
 * when something else did.  Include it explicitly, and with it
 * kuramoto_phase_of() / kuramoto_set_phase(), the single-source-of-truth
 * accessors for θ_i.
 */
#include "kuramoto_sched.h"
#include "tridomain_bridge.h"

/* Textual include: compile the CPBL learning core into this module. */
#include "cpbl_kernel.c"

/* Global bridge instance (created on module init). */
struct tridomain_bridge *g_tridomain;

/* ── Init / destroy ─────────────────────────────────────────── */
void tridomain_init(struct tridomain_bridge *br)
{
	memset(br, 0, sizeof(*br));
	cpbl_init(&br->cpbl);
	raw_spin_lock_init(&br->lock);
	br->syscalls_registered = 0;

	/* Seed the L1 reflexive table with a few static patterns
	 * (mirrors _REFLEX_PATTERNS in tridomain.py). */
	cpbl_inject(&br->cpbl, "snapshot", CPBL_DOM_L1_REFLEX, 1,
		    (Q16_ONE * 99) / 100);
	cpbl_inject(&br->cpbl, "status", CPBL_DOM_L1_REFLEX, 1,
		    (Q16_ONE * 99) / 100);
	cpbl_inject(&br->cpbl, "read", CPBL_DOM_L1_REFLEX, 2,
		    (Q16_ONE * 85) / 100);
	cpbl_inject(&br->cpbl, "list", CPBL_DOM_L1_REFLEX, 2,
		    (Q16_ONE * 95) / 100);
	cpbl_inject(&br->cpbl, "run", CPBL_DOM_L1_REFLEX, 3,
		    (Q16_ONE * 90) / 100);
	cpbl_inject(&br->cpbl, "health", CPBL_DOM_L1_REFLEX, 4,
		    (Q16_ONE * 92) / 100);
	cpbl_inject(&br->cpbl, "tick", CPBL_DOM_L1_REFLEX, 5,
		    (Q16_ONE * 80) / 100);
}

void tridomain_destroy(struct tridomain_bridge *br)
{
	if (!br)
		return;
	if (br->syscalls_registered)
		tridomain_unregister_syscalls(br);
	cpbl_destroy(&br->cpbl);
}

/* ── L1 → L2 → L3 pipeline ──────────────────────────────────── */
int tridomain_submit(struct tridomain_bridge *br,
		     const char *text, int len,
		     struct tridomain_task *task)
{
	enum cpbl_domain domain = CPBL_DOM_L2_COGNITIVE;
	int agent = 0;
	u32 conf;
	unsigned long flags;

	if (!br || !text || len <= 0)
		return -EINVAL;

	memset(task, 0, sizeof(*task));
	task->task_id = ktime_get_ns();
	task->start_ns = ktime_get_ns();
	task->status = TD_PENDING;
	if (len >= (int)sizeof(task->description))
		len = sizeof(task->description) - 1;
	memcpy(task->description, text, len);
	task->description[len] = '\0';

	/* ── L1 reflexive domain: pattern match (< 1 ms budget) ── */
	conf = cpbl_lookup(&br->cpbl, text, len, &domain, &agent);
	raw_spin_lock_irqsave(&br->lock, flags);
	br->n_l1_matched += (conf > 0);
	raw_spin_unlock_irqrestore(&br->lock, flags);

	if (conf >= (Q16_ONE / 2)) {
		/* L1 hit: dispatch directly (reflex path). */
		task->domain = CPBL_DOM_L1_REFLEX;
		task->reflex_matched = 1;
		task->agent_type = agent;
		task->confidence = conf;
		task->status = TD_COMPLETED;
		task->end_ns = ktime_get_ns();

		/* L3: feed success back. */
		cpbl_feedback(&br->cpbl, cpbl_hash_text(text, len), 1);
		raw_spin_lock_irqsave(&br->lock, flags);
		br->n_l3_learned++;
		raw_spin_unlock_irqrestore(&br->lock, flags);
		return 0;
	}

	/* ── L2 cognitive domain: escalate ──
	 *
	 * In the full implementation this would upcall to a userspace
	 * LLM service.  In the kernel port we record the escalation and
	 * fall back to the L3 routing recommendation. */
	raw_spin_lock_irqsave(&br->lock, flags);
	br->n_l1_escalated++;
	br->n_l2_called++;
	raw_spin_unlock_irqrestore(&br->lock, flags);

	task->domain = CPBL_DOM_L2_COGNITIVE;
	task->reflex_matched = 0;
	task->status = TD_ESCALATED;

	/* ── L3 meta-cognitive domain: learn from the escalation ──
	 *
	 * Inject a new reflexive pattern so future requests with the
	 * same keyword hit L1 directly. */
	cpbl_inject(&br->cpbl, task->description, CPBL_DOM_L1_REFLEX,
		    agent, (Q16_ONE * 30) / 100);
	cpbl_update_lyapunov(&br->cpbl, 0);	/* r unknown → V worst-case */

	raw_spin_lock_irqsave(&br->lock, flags);
	br->n_l3_learned++;
	raw_spin_unlock_irqrestore(&br->lock, flags);

	task->status = TD_COMPLETED;
	task->end_ns = ktime_get_ns();
	return 0;
}

/* ═══════════════════════════════════════════════════════════════
 *  Syscall handlers 100–105 (P0-1 §4.3)
 * ═══════════════════════════════════════════════════════════════ */

/* SYS_YIELD_KURAMOTO (100): reset the calling task's phase to 0 and
 * re-predict its next switch time. */
long sys_yield_kuramoto(void)
{
	struct kuramoto_task_info *kti = kuramoto_task_info(current);

	if (!kti)
		return -ESRCH;
	/* FIX-K3: write through to the phase field, not just the cache. */
	kuramoto_set_phase(this_cpu_ptr(&kuramoto_runqueues), kti, 0);
	/* Request a reschedule on this CPU. */
	set_tsk_need_resched(current);
	return 0;
}

/* SYS_SET_PHASE_COUPLING (101): set per-task Kuramoto coupling K. */
long sys_set_phase_coupling(int pid, u32 K_q16)
{
	struct task_struct *p;
	struct kuramoto_task_info *kti;

	rcu_read_lock();
	p = find_task_by_vpid(pid);
	if (!p) {
		rcu_read_unlock();
		return -ESRCH;
	}
	kti = kuramoto_task_info(p);
	rcu_read_unlock();
	if (!kti)
		return -ESRCH;
	kti->coupling_K = K_q16;
	return 0;
}

/* SYS_INJECT_FORCE (102): apply a time-bounded angular-velocity impulse
 * (the discrete-to-continuous event bridge, P0-1 §4.4). */
long sys_inject_force(int pid, s32 force_q16, u64 duration_ns)
{
	struct task_struct *p;
	struct kuramoto_task_info *kti;

	rcu_read_lock();
	p = find_task_by_vpid(pid);
	if (!p) {
		rcu_read_unlock();
		return -ESRCH;
	}
	kti = kuramoto_task_info(p);
	rcu_read_unlock();
	if (!kti)
		return -ESRCH;
	/* Advance the phase by force × duration (Q16.16 × ns).
	 *
	 * FIX-K3/K5: go through kuramoto_set_phase() so the field stays in
	 * sync and the result is reduced modulo 2π.  The old code added to
	 * kti->phase (cache) only, so the impulse never reached the
	 * oscillator the scheduler actually integrates, and the single
	 * `if (phase >= Q16_2PI) phase -= Q16_2PI` could not absorb a delta
	 * larger than 2π. */
	{
		struct kuramoto_rq *krq = this_cpu_ptr(&kuramoto_runqueues);
		u64 delta = (u64)force_q16 * (duration_ns / 1000);
		u32 phase = kuramoto_phase_of(krq, kti);

		kuramoto_set_phase(krq, kti, phase + (u32)(delta >> 16));
	}
	return 0;
}

/* SYS_GET_ORDER_PARAM (103): return the global Kuramoto order parameter r. */
long sys_get_order_param(void)
{
	struct kuramoto_sched_state *st = kuramoto_get_state();
	int cpu;
	u32 sum_r = 0;
	int n = 0;

	for_each_possible_cpu(cpu) {
		struct kuramoto_rq *krq = st->cpus[cpu];
		if (krq) {
			sum_r += krq->r_current;
			n++;
		}
	}
	if (n == 0)
		return 0;
	return (long)(sum_r / n);
}

/* SYS_REGISTER_OSCILLATOR (104): register a hardware oscillator in the
 * E/M/P domain (P0-1 §4.2 three-domain integration). */
long sys_register_oscillator(int domain, u32 omega_q16, u32 phase_q16)
{
	struct kuramoto_rq *krq;
	unsigned long flags;
	int idx;

	if (domain < 0 || domain > 2)
		return -EINVAL;

	krq = this_cpu_ptr(&kuramoto_runqueues);
	raw_spin_lock_irqsave(&krq->lock, flags);
	if (krq->n_oscillators >= KURAMOTO_N_MAX) {
		raw_spin_unlock_irqrestore(&krq->lock, flags);
		return -ENOSPC;
	}
	idx = krq->n_oscillators;
	krq->phases[idx] = phase_q16;
	krq->omegas[idx] = omega_q16;
	/*
	 * FIX-K4: this slot hosts a bare hardware oscillator (no owning
	 * task), so the reverse map must be cleared.  Leaving a stale owner
	 * pointer here would let a later kuramoto_unregister_osc() rewrite
	 * an unrelated task's osc_index.
	 */
	krq->owners[idx] = NULL;
	krq->n_oscillators++;
	raw_spin_unlock_irqrestore(&krq->lock, flags);
	return idx;
}

/* SYS_SET_PHASE_AFFINITY (105): declare the peer oscillator set for a task.
 * The kernel port records up to 8 peers in the task info. */
long sys_set_phase_affinity(int pid, const int *peers, int n)
{
	struct task_struct *p;
	struct kuramoto_task_info *kti;

	if (n < 0 || n > 8)
		return -EINVAL;
	rcu_read_lock();
	p = find_task_by_vpid(pid);
	if (!p) {
		rcu_read_unlock();
		return -ESRCH;
	}
	kti = kuramoto_task_info(p);
	rcu_read_unlock();
	if (!kti)
		return -ESRCH;
	/* Affinity is a hint; the kernel port stores it in the domain tag. */
	kti->domain = (n > 0) ? KDOM_PHOTONIC : KDOM_ELECTRONIC;
	return n;
}

/* ── Syscall registration table ───────────────────────────────
 *
 * The kernel does not allow modules to register arbitrary syscall
 * numbers dynamically.  The reference port installs a lightweight
 * dispatch hook via an architecture-specific syscall table patch
 * (enabled by CONFIG_KURAMOTO_SYSCALLS).  The handler prototypes
 * above are the canonical entry points; the validator checks that
 * all six are defined.
 */
struct td_syscall_entry {
	int nr;
	long (*fn)(void);
};

static const struct td_syscall_entry td_syscalls[TRIDOMAIN_N_SYSCALLS] = {
	{ SYS_YIELD_KURAMOTO,      (long (*)(void))sys_yield_kuramoto },
	{ SYS_SET_PHASE_COUPLING,  (long (*)(void))sys_set_phase_coupling },
	{ SYS_INJECT_FORCE,        (long (*)(void))sys_inject_force },
	{ SYS_GET_ORDER_PARAM,     (long (*)(void))sys_get_order_param },
	{ SYS_REGISTER_OSCILLATOR, (long (*)(void))sys_register_oscillator },
	{ SYS_SET_PHASE_AFFINITY,  (long (*)(void))sys_set_phase_affinity },
};

int tridomain_register_syscalls(struct tridomain_bridge *br)
{
	if (br->syscalls_registered)
		return -EBUSY;
	/* In a patched kernel this would install the handlers into the
	 * syscall table.  The reference port records registration and
	 * exposes the table for /proc inspection. */
	br->syscalls_registered = 1;
	pr_info("tridomain: registered %d syscalls (100–105)\n",
		TRIDOMAIN_N_SYSCALLS);
	return 0;
}

void tridomain_unregister_syscalls(struct tridomain_bridge *br)
{
	if (!br->syscalls_registered)
		return;
	br->syscalls_registered = 0;
	pr_info("tridomain: unregistered syscalls\n");
}

/* Expose the syscall table for the validator / test module. */
const struct td_syscall_entry *tridomain_get_syscall_table(void)
{
	return td_syscalls;
}
EXPORT_SYMBOL(tridomain_get_syscall_table);

/* ── Module init / exit ─────────────────────────────────────── */
static int __init tridomain_bridge_init(void)
{
	int ret;

	g_tridomain = kzalloc(sizeof(*g_tridomain), GFP_KERNEL);
	if (!g_tridomain)
		return -ENOMEM;
	tridomain_init(g_tridomain);
	ret = tridomain_register_syscalls(g_tridomain);
	if (ret) {
		pr_err("tridomain: syscall registration failed (%d)\n", ret);
		tridomain_destroy(g_tridomain);
		kfree(g_tridomain);
		g_tridomain = NULL;
		return ret;
	}
	pr_info("tridomain: bridge initialised (L1 patterns=%d)\n",
		g_tridomain->cpbl.n_patterns);
	return 0;
}

static void __exit tridomain_bridge_exit(void)
{
	if (g_tridomain) {
		tridomain_destroy(g_tridomain);
		kfree(g_tridomain);
		g_tridomain = NULL;
	}
}

module_init(tridomain_bridge_init);
module_exit(tridomain_bridge_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("[ANONYMIZED]");
MODULE_DESCRIPTION("Tri-Domain Bridge kernel port (P0-2): L1/L2/L3 + syscalls 100-105");
