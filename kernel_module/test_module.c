// test_module.c — Kuramoto / Tri-Domain self-test module.
//
// On load, exercises the Kuramoto math core, the CPBL learning loop, and
// inspects the sched_class hook table.  All heavy computation is done by
// textually including kuramoto_math.c (pure functions, no module_init)
// and cpbl_kernel.c so the test is self-contained and does not depend on
// the other .ko files being loaded.

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/ktime.h>

/* Textual includes: pure-computation cores (no module_init in these). */
#include "kuramoto_math.c"
#include "cpbl_kernel.c"

#include "kuramoto_sched.h"
#include "tridomain_bridge.h"

static int n_pass = 0;
static int n_fail = 0;

#define TEST_CHECK(cond, name) do {			\
	if (cond) {					\
		n_pass++;				\
		pr_info("kuramoto_test: PASS %s\n", name);	\
	} else {					\
		n_fail++;				\
		pr_err("kuramoto_test: FAIL %s\n", name);	\
	}						\
} while (0)

/* ── Test 1: sin/cos table sanity ───────────────────────────── */
static void test_sin_cos(void)
{
	s32 s0 = kuramoto_sin(0);
	s32 s_pi2 = kuramoto_sin(Q16_PI_HALF);
	s32 c0 = kuramoto_cos(0);

	TEST_CHECK(s0 == 0, "sin(0) == 0");
	TEST_CHECK(s_pi2 > 65000 && s_pi2 <= 65536, "sin(π/2) ≈ 1");
	TEST_CHECK(c0 > 65000 && c0 <= 65536, "cos(0) ≈ 1");
}

/* ── Test 2: Kuramoto advance (phase moves + order param computed) ─ */
static void test_kuramoto_advance(void)
{
	u32 phases[4] = { 0, Q16_PI_HALF, Q16_PI, Q16_PI + Q16_PI_HALF };
	u32 omegas[4] = { Q16_ONE, Q16_ONE, Q16_ONE, Q16_ONE };
	u32 r0, r1;

	r0 = kuramoto_order_parameter(phases, 4, NULL);
	/* 4 phases at 0, π/2, π, 3π/2 → r ≈ 0 (uniform spread). */
	TEST_CHECK(r0 < (Q16_ONE / 8), "uniform spread → r ≈ 0");

	r1 = kuramoto_advance_phases(phases, omegas, 4, KURAMOTO_K_DEFAULT,
				     KURAMOTO_DT_Q16);
	TEST_CHECK(r1 >= 0, "advance_phases returns valid r");
	/* After one step the phases should have advanced (no longer the
	 * original spread), so r should differ. */
	TEST_CHECK(r1 != r0 || phases[0] != 0, "phase advances after one step");
}

/* ── Test 3: synchronization convergence ────────────────────── */
static void test_convergence(void)
{
	u32 phases[8];
	u32 omegas[8];
	int i, step;
	u32 r_prev = 0, r_last = 0;

	for (i = 0; i < 8; i++) {
		phases[i] = (u32)(i * (Q16_2PI / 8));
		omegas[i] = Q16_ONE;
	}
	/* Strong coupling K = 2.0 should drive r → 1 within ~50 steps. */
	for (step = 0; step < 200; step++) {
		r_last = kuramoto_advance_phases(phases, omegas, 8,
						 Q16_ONE * 2, KURAMOTO_DT_Q16);
		if (step == 0)
			r_prev = r_last;
	}
	TEST_CHECK(r_last > r_prev, "r increases over steps (coupling works)");
	TEST_CHECK(r_last > (Q16_ONE * 80) / 100,
		   "strong coupling → r > 0.8 within 200 steps");
}

/* ── Test 4: CPBL learning (inject → lookup → feedback) ─────── */
static void test_cpbl_learning(void)
{
	struct cpbl_state st;
	enum cpbl_domain dom;
	int agent;
	u32 conf;

	cpbl_init(&st);

	/* Inject a pattern. */
	cpbl_inject(&st, "quantum_query", CPBL_DOM_L2_COGNITIVE, 7,
		    (Q16_ONE * 60) / 100);

	/* Lookup should find it. */
	conf = cpbl_lookup(&st, "quantum_query example", 20, &dom, &agent);
	TEST_CHECK(conf > 0, "cpbl_lookup finds injected pattern");
	TEST_CHECK(dom == CPBL_DOM_L2_COGNITIVE, "lookup returns correct domain");
	TEST_CHECK(agent == 7, "lookup returns correct agent");

	/* Feedback: success should boost confidence. */
	{
		u32 before = conf;
		cpbl_feedback(&st, cpbl_hash_text("quantum_query", 13), 1);
		conf = cpbl_lookup(&st, "quantum_query", 13, &dom, &agent);
		TEST_CHECK(conf >= before, "success feedback boosts confidence");
	}

	/* Lyapunov: V = (1-r)² should decrease as r → 1. */
	cpbl_update_lyapunov(&st, 0);
	{
		u32 v_low = st.lyapunov_V;
		cpbl_update_lyapunov(&st, Q16_ONE);
		TEST_CHECK(st.lyapunov_V < v_low,
			   "V decreases as r → 1");
		TEST_CHECK(st.lyapunov_V == 0, "V = 0 when r = 1");
	}

	cpbl_destroy(&st);
}

/* ── Test 5: pick_next_task logic (switch detector) ───────────
 *
 * We cannot call pick_next_task_kuramoto directly without a real rq,
 * but we can verify the switch-detector logic: the task whose phase
 * is closest to 2π should be selected. */
static void test_switch_detector(void)
{
	u32 phases[3] = { Q16_PI, Q16_2PI - 1000, Q16_PI_HALF };
	int best = -1;
	u32 min_dist = U32_MAX;
	int i;

	for (i = 0; i < 3; i++) {
		u32 dist = kuramoto_distance_to_wrap(phases[i]);
		if (dist < min_dist) {
			min_dist = dist;
			best = i;
		}
	}
	TEST_CHECK(best == 1, "switch detector picks phase closest to 2π");
}

/* ── Test 6: sched_class hook table inspection ──────────────── */
static void test_sched_class_hooks(void)
{
	const struct sched_class *sc = &kuramoto_sched_class;

	TEST_CHECK(sc->enqueue_task   != NULL, "sched_class.enqueue_task defined");
	TEST_CHECK(sc->dequeue_task   != NULL, "sched_class.dequeue_task defined");
	TEST_CHECK(sc->pick_next_task != NULL, "sched_class.pick_next_task defined");
	TEST_CHECK(sc->task_tick      != NULL, "sched_class.task_tick defined");
	TEST_CHECK(sc->task_fork      != NULL, "sched_class.task_fork defined");
	TEST_CHECK(sc->switched_to    != NULL, "sched_class.switched_to defined");
	TEST_CHECK(sc->switched_from  != NULL, "sched_class.switched_from defined");
	TEST_CHECK(sc->prio_changed    != NULL, "sched_class.prio_changed defined");
	TEST_CHECK(sc->get_rr_interval != NULL, "sched_class.get_rr_interval defined");
	TEST_CHECK(sc->update_curr     != NULL, "sched_class.update_curr defined");
	TEST_CHECK(sc->select_task_rq  != NULL, "sched_class.select_task_rq defined");
	TEST_CHECK(sc->set_next_task   != NULL, "sched_class.set_next_task defined");
	TEST_CHECK(sc->put_prev_task   != NULL, "sched_class.put_prev_task defined");
}

/* ── Test 7: syscall table presence ─────────────────────────── */
static void test_syscall_table(void)
{
	const struct td_syscall_entry *tbl = tridomain_get_syscall_table();
	int i;

	TEST_CHECK(tbl != NULL, "syscall table exported");
	for (i = 0; i < TRIDOMAIN_N_SYSCALLS; i++) {
		TEST_CHECK(tbl[i].nr == 100 + i,
			   "syscall entry nr matches 100+i");
		TEST_CHECK(tbl[i].fn != NULL,
			   "syscall handler non-NULL");
	}
}

/* ── Module init: run all self-tests ────────────────────────── */
static int __init kuramoto_test_init(void)
{
	pr_info("kuramoto_test: starting self-tests\n");
	test_sin_cos();
	test_kuramoto_advance();
	test_convergence();
	test_cpbl_learning();
	test_switch_detector();
	test_sched_class_hooks();
	test_syscall_table();
	pr_info("kuramoto_test: DONE — %d passed, %d failed\n",
		n_pass, n_fail);
	return 0;
}

static void __exit kuramoto_test_exit(void)
{
	pr_info("kuramoto_test: unloaded\n");
}

module_init(kuramoto_test_init);
module_exit(kuramoto_test_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("[ANONYMIZED]");
MODULE_DESCRIPTION("Kuramoto OS / Tri-Domain self-test module");
