/* cpbl_kernel.h — Cognitive Pattern-Based Learning (kernel port).
 *
 * Implements the L3 meta-cognitive domain of P0-2: a pattern table that
 * learns from L2 cognitive decisions and injects refined patterns back
 * into the L1 reflexive domain.  Backed by an rbtree keyed by pattern hash.
 */
#ifndef _CPBL_KERNEL_H
#define _CPBL_KERNEL_H

#include <linux/rbtree.h>
#include <linux/spinlock.h>
#include <linux/types.h>

/* ── Pattern table entry ────────────────────────────────────── */
#define CPBL_PATTERN_MAX_LEN   64
#define CPBL_PATTERN_MAX       512

/* Domain an agent belongs to (mirrors P0-2 tridomain.py). */
/* U4: 逻辑域编号不再在本文件里硬写 —— 改为直接引用唯一权威产物
 * nostos/kernel/gen/kernel_state.h (由 nostos/kernel/state.yaml 生成)。
 * 此前本文件与 weave_summer_os/agent/tridomain.py 各写一套编号,
 * 且 tridomain 那套是 1-based, 跨语言传值会静默错位。 */
#include "../nostos/kernel/gen/kernel_state.h"

enum cpbl_domain {
	CPBL_DOM_L1_REFLEX    = KLD_L1_REFLEX,
	CPBL_DOM_L2_COGNITIVE = KLD_L2_COGNITIVE,
	CPBL_DOM_L3_META      = KLD_L3_META,
};

struct cpbl_pattern {
	struct rb_node		node;
	u32			hash;            /* pattern hash key */
	char			keyword[CPBL_PATTERN_MAX_LEN];
	enum cpbl_domain	domain;
	int			agent_type;       /* numeric agent id */
	u32			confidence;       /* Q16.16, 0..1 */
	u32			success_count;
	u32			fail_count;
	u32			last_used_ns;
	int			learned;          /* 1 = injected by L3 */
};

/* ── CPBL state ─────────────────────────────────────────────── */
struct cpbl_state {
	struct rb_root		patterns;        /* rbtree by hash */
	int			n_patterns;
	int			n_learned;       /* injected patterns */
	u32			lyapunov_V;      /* V = (1 - r)² (Q16.16) */
	u32			r_smoothed;      /* smoothed order param */
	raw_spinlock_t		lock;
};

/* ── API ────────────────────────────────────────────────────── */

/* Initialise / destroy the global CPBL state. */
void cpbl_init(struct cpbl_state *st);
void cpbl_destroy(struct cpbl_state *st);

/**
 * cpbl_lookup - L1 reflexive lookup: match a text blob against patterns.
 * @st:      CPBL state.
 * @text:    input text (kernel string).
 * @len:     text length.
 * @domain:  receives matched domain.
 * @agent:   receives matched agent type.
 *
 * Return: confidence (Q16.16) if matched, 0 if no pattern matches.
 */
u32 cpbl_lookup(struct cpbl_state *st, const char *text, int len,
		enum cpbl_domain *domain, int *agent);

/**
 * cpbl_inject - L2→L1 pattern injection: add a learned pattern.
 * @st:        CPBL state.
 * @keyword:   pattern keyword (copied, max CPBL_PATTERN_MAX_LEN).
 * @domain:    target domain.
 * @agent:     target agent type.
 * @confidence: initial confidence (Q16.16).
 *
 * Return: 0 on success, -ENOMEM if table full.
 */
int cpbl_inject(struct cpbl_state *st, const char *keyword,
		enum cpbl_domain domain, int agent, u32 confidence);

/**
 * cpbl_feedback - record execution outcome for a matched pattern.
 * @st:    CPBL state.
 * @hash:  pattern hash (from cpbl_lookup).
 * @success: 1 = succeeded, 0 = failed.
 *
 * Updates success/fail counts and adjusts confidence.  Patterns whose
 * confidence drops below a threshold are eligible for pruning.
 */
void cpbl_feedback(struct cpbl_state *st, u32 hash, int success);

/**
 * cpbl_update_lyapunov - recompute V = (1 - r)² from order parameter.
 * @st:  CPBL state.
 * @r:   current order parameter (Q16.16).
 *
 * Stores V in st->lyapunov_V; convergence is detected when V is small
 * and monotonically decreasing.
 */
void cpbl_update_lyapunov(struct cpbl_state *st, u32 r);

/* Hash helper (FNV-1a 32-bit, kernel-safe). */
u32 cpbl_hash_text(const char *text, int len);

#endif /* _CPBL_KERNEL_H */
