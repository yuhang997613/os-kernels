/* tridomain_bridge.h — Tri-Domain Bridge kernel port (P0-2).
 *
 * Coordinates the three cognitive domains:
 *   L1 reflexive   — fast pattern matching (< 1 ms)
 *   L2 cognitive   — defer to userspace via upcall (100–500 ms)
 *   L3 meta-cog    — CPBL learning loop (1–10 ms routing)
 *
 * Registers syscall numbers 100–105 (P0-1 §4.3 / P0-2 §4.4).
 */
#ifndef _TRIDOMAIN_BRIDGE_H
#define _TRIDOMAIN_BRIDGE_H

#include <linux/types.h>
#include "cpbl_kernel.h"
#include "kuramoto_math.h"

/* ── Syscall numbers (P0-1 §4.3) ────────────────────────────── */
#define SYS_YIELD_KURAMOTO       100
#define SYS_SET_PHASE_COUPLING   101
#define SYS_INJECT_FORCE         102
#define SYS_GET_ORDER_PARAM      103
#define SYS_REGISTER_OSCILLATOR  104
#define SYS_SET_PHASE_AFFINITY   105

#define TRIDOMAIN_N_SYSCALLS     6

/* ── Tri-Domain task record ─────────────────────────────────── */
enum td_status {
	TD_PENDING   = 0,
	TD_RUNNING   = 1,
	TD_COMPLETED = 2,
	TD_ESCALATED = 3,
	TD_FAILED    = 4,
};

struct tridomain_task {
	u64			 task_id;
	char			 description[128];
	enum cpbl_domain	 domain;
	enum td_status		 status;
	u64			 start_ns;
	u64			 end_ns;
	int			 reflex_matched;   /* L1 hit */
	int			 agent_type;
	u32			 confidence;       /* Q16.16 */
};

/* ── Bridge state ───────────────────────────────────────────── */
struct tridomain_bridge {
	struct cpbl_state	 cpbl;            /* L3 learning core */
	int			 syscalls_registered;
	int			 n_l1_matched;
	int			 n_l1_escalated;
	int			 n_l2_called;
	int			 n_l3_learned;
	raw_spinlock_t		 lock;
};

/* ── API ────────────────────────────────────────────────────── */

/* Init/destroy the bridge (and embedded CPBL state). */
void tridomain_init(struct tridomain_bridge *br);
void tridomain_destroy(struct tridomain_bridge *br);

/**
 * tridomain_submit - run the L1→L2→L3 pipeline on a request.
 * @br:    bridge state.
 * @text:  request description.
 * @len:   length of text.
 * @task:  receives the resulting task record.
 *
 * L1: pattern-match via CPBL.  If confidence > threshold, dispatch
 *     directly (reflex path).
 * L2: on L1 miss, escalate (in kernel we record the escalation; real
 *     LLM inference would happen via userspace upcall).
 * L3: feed outcome back into CPBL and update Lyapunov.
 *
 * Return: 0 on success, negative errno on failure.
 */
int tridomain_submit(struct tridomain_bridge *br,
		     const char *text, int len,
		     struct tridomain_task *task);

/* Register/unregister syscall handlers 100–105. */
int  tridomain_register_syscalls(struct tridomain_bridge *br);
void tridomain_unregister_syscalls(struct tridomain_bridge *br);

/* Global bridge instance (created in module init). */
extern struct tridomain_bridge *g_tridomain;

/* Syscall handler prototypes (used by validator + test). */
long sys_yield_kuramoto(void);
long sys_set_phase_coupling(int pid, u32 K_q16);
long sys_inject_force(int pid, s32 force_q16, u64 duration_ns);
long sys_get_order_param(void);
long sys_register_oscillator(int domain, u32 omega_q16, u32 phase_q16);
long sys_set_phase_affinity(int pid, const int *peers, int n);

#endif /* _TRIDOMAIN_BRIDGE_H */
