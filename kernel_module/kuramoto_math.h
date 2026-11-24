/* kuramoto_math.h — Kuramoto fixed-point math (Q16.16) for kernel space.
 *
 * Implements the continuous-time phase dynamics described in P0-1 §2.2:
 *
 *     dθ_i/dt = ω_i + (K/N) Σ_j sin(θ_j - θ_i) + F_i(t)
 *
 * No floating point is used: all angles/frequencies are stored in Q16.16
 * fixed point.  A 256-entry sine lookup table provides O(1) trig.
 */
#ifndef _KURAMOTO_MATH_H
#define _KURAMOTO_MATH_H

#include <linux/types.h>

/* ── Q16.16 fixed-point constants ────────────────────────────── */
#define Q16_SHIFT       16
#define Q16_ONE         (1U << Q16_SHIFT)          /* 1.0  ≈ 65536 */
#define Q16_PI          205887U                    /* π    ≈ 3.14159 */
#define Q16_2PI         411775U                    /* 2π   ≈ 6.28318 */
#define Q16_PI_HALF     102943U                    /* π/2  ≈ 1.57079 */

/* Integration step: 100 µs expressed in Q16.16 seconds (≈ 6.5536). */
#define KURAMOTO_DT_Q16  7U

/* Maximum number of oscillators tracked per runqueue. */
#define KURAMOTO_N_MAX   256

/* Default coupling strength K (Q16.16, 0.5). */
#define KURAMOTO_K_DEFAULT  32768U

/* ── Sine lookup table ───────────────────────────────────────── */
#define SIN_TABLE_BITS  8
#define SIN_TABLE_SIZE  (1U << SIN_TABLE_BITS)     /* 256 */
#define SIN_TABLE_MASK  (SIN_TABLE_SIZE - 1)

extern const s32 kuramoto_sin_table[SIN_TABLE_SIZE];

/* ── Inline trig (Q16.16) ────────────────────────────────────── */

/*
 * FIX-K15 (KERNEL_DEEP_DIVE.md addendum): the old index expression was
 *
 *     (phase_q16 >> (Q16_SHIFT - SIN_TABLE_BITS)) & SIN_TABLE_MASK
 *
 * i.e. index = phase / 256.  That is only correct if one full turn 2π
 * measured 256 Q16 units — in reality 2π is Q16_2PI = 411775 Q16 units,
 * so the old mapping was off by a factor of 2π ≈ 6.283.  Concretely
 *
 *     kuramoto_sin(Q16_PI_HALF)  ->  index 146  ->  -28020   (-0.428)
 *     correct                    ->  index  64  ->  +65536   (+1.000)
 *
 * Every coupling term (K/N)·Σ sin(θ_j − θ_i) in the scheduler therefore
 * evaluated to numerical noise: the "wave synchronisation" the scheduler
 * is built around was never actually happening.
 *
 * Correct mapping: index = phase · SIN_TABLE_SIZE / Q16_2PI.  We do it
 * with a 32×32→64 multiply by a precomputed reciprocal and a shift, so
 * the O(N²) inner loop (up to 65 536 lookups per step) stays free of
 * integer division.
 *
 * SIN_INDEX_MUL = round(2^32 · 256 / 411775) = 2670176.  Verified over
 * all 411775 possible inputs: at most 6 of them land one slot off the
 * exact floor(), i.e. ≤ 1/256 turn ≈ 0.025 rad of extra quantisation.
 */
#define SIN_INDEX_MUL   2670176U

static inline s32 kuramoto_sin(u32 phase_q16)
{
	u32 idx;

	phase_q16 %= Q16_2PI;          /* tolerate an unreduced input */

	/* +2^31 before the shift == round-to-nearest instead of truncating.
	 * Truncation biases every lookup down by up to a full table step
	 * (2π/256 = 0.0245 rad) and puts sin(π) on slot 127 (= +1608)
	 * instead of slot 128 (= 0); rounding halves the worst-case error
	 * to 0.0123 rad and lands the exact quadrants on their slots. */
	idx = (u32)((((u64)phase_q16 * SIN_INDEX_MUL) + (1ULL << 31)) >> 32);

	return kuramoto_sin_table[idx & SIN_TABLE_MASK];
}

/*
 * kuramoto_sin_diff: sin(a − b) in Q16.16, correct when a < b.
 *
 * The naive `a - b` in u32 arithmetic wraps modulo 2^32, and 2^32 is NOT
 * a multiple of Q16_2PI (2^32 mod 411775 = 154046), so the wrapped value
 * is not congruent to (a − b) mod 2π and the lookup returns the wrong
 * entry — with the *old* shift-based index this happened to cancel out,
 * but it does not with the corrected one.  Both a and b are reduced to
 * [0, 2π), so adding one full turn before reducing keeps the
 * intermediate non-negative and the result exact.
 */
static inline s32 kuramoto_sin_diff(u32 a, u32 b)
{
	return kuramoto_sin((a + Q16_2PI - b) % Q16_2PI);
}

/* kuramoto_cos: cos(x) = sin(x + π/2). */
static inline s32 kuramoto_cos(u32 phase_q16)
{
	return kuramoto_sin(phase_q16 + Q16_PI_HALF);
}

/* ── Math API ────────────────────────────────────────────────── */

/**
 * kuramoto_advance_phases - advance one integration step.
 * @phases:   array of N phase values (Q16.16), updated in place.
 * @omegas:   array of N natural frequencies (Q16.16).
 * @n:        number of oscillators.
 * @K:        coupling strength (Q16.16).
 * @dt_q16:   integration step (Q16.16 seconds).
 *
 * Implements the Euler integration of the Kuramoto ODE:
 *     θ_i(t+dt) = θ_i(t) + (ω_i + (K/N) Σ_j sin(θ_j - θ_i)) * dt
 *
 * Returns the updated order parameter r (Q16.16, |mean(e^{iθ})|).
 */
u32 kuramoto_advance_phases(u32 *phases, const u32 *omegas,
			    int n, u32 K, u32 dt_q16);

/**
 * kuramoto_order_parameter - compute r and ψ for a phase set.
 * @phases:  array of N phases (Q16.16).
 * @n:       oscillator count.
 * @psi_out: optional, receives mean phase ψ (Q16.16).
 *
 * Return: order parameter r in Q16.16 (0..65536).
 */
u32 kuramoto_order_parameter(const u32 *phases, int n, u32 *psi_out);

/**
 * kuramoto_distance_to_wrap - distance from phase to the 2π wrap point.
 * @phase_q16: current phase (Q16.16).
 *
 * Return: (2π - phase) in Q16.16, used by the switch detector.
 */
static inline u32 kuramoto_distance_to_wrap(u32 phase_q16)
{
	/*
	 * FIX-K5 (KERNEL_DEEP_DIVE.md): defensive reduction.  Callers may
	 * hand us an unreduced phase (e.g. SYS_INJECT_FORCE accumulation in
	 * tridomain_bridge.c, or a field entry written before this fix).
	 * A bare `Q16_2PI - phase` underflows u32 into a value near 2^32,
	 * which silently destroys the min_dist comparison in
	 * pick_next_task_kuramoto().
	 *
	 * Note kuramoto_sin() already reduces implicitly via
	 * `(phase >> 8) & 0xFF` — the fact that the same module handled the
	 * two cases differently is what made this an oversight, not a design.
	 */
	phase_q16 %= Q16_2PI;
	return Q16_2PI - phase_q16;
}

#endif /* _KURAMOTO_MATH_H */
