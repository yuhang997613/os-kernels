// cpbl_kernel.c — Cognitive Pattern-Based Learning (kernel port).
//
// P0-2 §3 L3 meta-cognitive domain: a pattern table backed by an rbtree
// that learns from L2 cognitive outcomes and injects refined patterns
// back into the L1 reflexive classifier.  Lyapunov V = (1 - r)² is
// tracked to monitor convergence of the Kuramoto order parameter.
//
// Pure computation: no module_init.  Compiled into tridomain_bridge.ko
// via textual #include.

#include <linux/slab.h>
#include <linux/string.h>
#include <linux/kernel.h>
#include <linux/rbtree.h>
#include <linux/spinlock.h>
#include "cpbl_kernel.h"

/* Confidence threshold for L1 reflex dispatch. */
#define CPBL_CONFIDENCE_THRESHOLD  (Q16_ONE / 2)   /* 0.5 */
/* Prune patterns whose confidence drops below this. */
#define CPBL_PRUNE_THRESHOLD       (Q16_ONE / 8)   /* 0.125 */

/* ── FNV-1a 32-bit hash (kernel-safe, no external deps) ─────── */
u32 cpbl_hash_text(const char *text, int len)
{
	u32 hash = 0x811c9dc5u;
	int i;

	for (i = 0; i < len && text[i]; i++)
		hash = (hash ^ (u8)text[i]) * 0x01000193u;
	return hash;
}

/* ── rbtree helpers ─────────────────────────────────────────── */
static struct cpbl_pattern *cpbl_search(struct rb_root *root, u32 hash)
{
	struct rb_node *node = root->rb_node;

	while (node) {
		struct cpbl_pattern *p = rb_entry(node, struct cpbl_pattern,
						  node);

		if (hash < p->hash)
			node = node->rb_left;
		else if (hash > p->hash)
			node = node->rb_right;
		else
			return p;
	}
	return NULL;
}

static int cpbl_insert(struct rb_root *root, struct cpbl_pattern *p)
{
	struct rb_node **link = &root->rb_node;
	struct rb_node *parent = NULL;
	u32 hash = p->hash;

	while (*link) {
		struct cpbl_pattern *cur = rb_entry(*link,
						    struct cpbl_pattern,
						    node);

		parent = *link;
		if (hash < cur->hash)
			link = &(*link)->rb_left;
		else if (hash > cur->hash)
			link = &(*link)->rb_right;
		else
			return -EEXIST;
	}
	rb_link_node(&p->node, parent, link);
	rb_insert_color(&p->node, root);
	return 0;
}

/* ── Init / destroy ─────────────────────────────────────────── */
void cpbl_init(struct cpbl_state *st)
{
	memset(st, 0, sizeof(*st));
	st->patterns = RB_ROOT;
	st->lyapunov_V = Q16_ONE;	/* V = (1-0)² = 1 */
	st->r_smoothed = 0;
	raw_spin_lock_init(&st->lock);
}

void cpbl_destroy(struct cpbl_state *st)
{
	struct rb_node *node, *next;
	unsigned long flags;

	raw_spin_lock_irqsave(&st->lock, flags);
	for (node = rb_first(&st->patterns); node; node = next) {
		struct cpbl_pattern *p = rb_entry(node, struct cpbl_pattern,
						  node);
		next = rb_next(node);
		rb_erase(&p->node, &st->patterns);
		kfree(p);
	}
	st->n_patterns = 0;
	st->n_learned = 0;
	raw_spin_unlock_irqrestore(&st->lock, flags);
}

/* ── L1 reflexive lookup ────────────────────────────────────── */
u32 cpbl_lookup(struct cpbl_state *st, const char *text, int len,
		enum cpbl_domain *domain, int *agent)
{
	struct cpbl_pattern *p;
	u32 hash;
	unsigned long flags;

	if (!text || len <= 0)
		return 0;
	if (len > CPBL_PATTERN_MAX_LEN - 1)
		len = CPBL_PATTERN_MAX_LEN - 1;

	hash = cpbl_hash_text(text, len);

	raw_spin_lock_irqsave(&st->lock, flags);
	p = cpbl_search(&st->patterns, hash);
	if (p) {
		/* Keyword sub-match: verify the keyword actually appears. */
		if (strstr(text, p->keyword)) {
			p->last_used_ns = ktime_get_ns();
			if (domain)
				*domain = p->domain;
			if (agent)
				*agent = p->agent_type;
			raw_spin_unlock_irqrestore(&st->lock, flags);
			return p->confidence;
		}
	}
	raw_spin_unlock_irqrestore(&st->lock, flags);
	return 0;
}

/* ── L2 → L1 pattern injection ──────────────────────────────── */
int cpbl_inject(struct cpbl_state *st, const char *keyword,
		enum cpbl_domain domain, int agent, u32 confidence)
{
	struct cpbl_pattern *p;
	u32 hash;
	int klen, ret;
	unsigned long flags;

	if (!keyword)
		return -EINVAL;
	klen = strnlen(keyword, CPBL_PATTERN_MAX_LEN);
	if (klen >= CPBL_PATTERN_MAX_LEN)
		klen = CPBL_PATTERN_MAX_LEN - 1;
	hash = cpbl_hash_text(keyword, klen);

	raw_spin_lock_irqsave(&st->lock, flags);
	/* If the pattern already exists, just boost its confidence. */
	p = cpbl_search(&st->patterns, hash);
	if (p) {
		/* EMA update: new = 0.7·old + 0.3·injected. */
		p->confidence = (u32)(((u64)p->confidence * 7 +
				       (u64)confidence * 3) >> 3);
		p->success_count++;
		raw_spin_unlock_irqrestore(&st->lock, flags);
		return 0;
	}
	if (st->n_patterns >= CPBL_PATTERN_MAX) {
		raw_spin_unlock_irqrestore(&st->lock, flags);
		return -ENOMEM;
	}
	raw_spin_unlock_irqrestore(&st->lock, flags);

	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->hash = hash;
	memcpy(p->keyword, keyword, klen);
	p->keyword[klen] = '\0';
	p->domain = domain;
	p->agent_type = agent;
	p->confidence = confidence;
	p->success_count = 1;
	p->fail_count = 0;
	p->last_used_ns = ktime_get_ns();
	p->learned = 1;

	raw_spin_lock_irqsave(&st->lock, flags);
	ret = cpbl_insert(&st->patterns, p);
	if (ret) {
		raw_spin_unlock_irqrestore(&st->lock, flags);
		kfree(p);
		return ret;
	}
	st->n_patterns++;
	st->n_learned++;
	raw_spin_unlock_irqrestore(&st->lock, flags);
	return 0;
}

/* ── Feedback: record execution outcome ─────────────────────── */
void cpbl_feedback(struct cpbl_state *st, u32 hash, int success)
{
	struct cpbl_pattern *p;
	unsigned long flags;

	raw_spin_lock_irqsave(&st->lock, flags);
	p = cpbl_search(&st->patterns, hash);
	if (!p) {
		raw_spin_unlock_irqrestore(&st->lock, flags);
		return;
	}
	if (success) {
		p->success_count++;
		/* Boost confidence by 5 %, capped at 1.0. */
		p->confidence += (Q16_ONE - p->confidence) >> 4;
	} else {
		p->fail_count++;
		/* Decay confidence by 10 %. */
		p->confidence -= p->confidence >> 3;
	}

	/* Prune low-confidence learned patterns. */
	if (p->learned && p->confidence < CPBL_PRUNE_THRESHOLD) {
		rb_erase(&p->node, &st->patterns);
		st->n_patterns--;
		st->n_learned--;
		kfree(p);
	}
	raw_spin_unlock_irqrestore(&st->lock, flags);
}

/* ── Lyapunov monitoring ──────────────────────────────────────
 *
 * V = (1 - r)² is a Lyapunov function for the Kuramoto mean-field:
 * it decreases monotonically as r → 1 (synchronisation).  The CPBL
 * learning loop uses V to decide when to relax coupling K.
 */
void cpbl_update_lyapunov(struct cpbl_state *st, u32 r)
{
	s64 diff;
	unsigned long flags;

	/* Smooth r with an EMA to filter integration noise. */
	st->r_smoothed = (u32)(((u64)st->r_smoothed * 7 + (u64)r * 1) >> 3);

	/* V = (1 - r)² in Q16.16. */
	diff = (s64)Q16_ONE - (s64)st->r_smoothed;
	st->lyapunov_V = (u32)((diff * diff) >> Q16_SHIFT);
}
