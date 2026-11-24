// kuramoto_math.c — Kuramoto fixed-point math (Q16.16) for kernel space.
//
// Pure computation module: no module_init / no module_exit.  Linked into
// the kuramoto_sched.ko module via textual #include from kuramoto_sched.c
// (see Makefile).  All functions are intentionally non-static so the test
// module can also exercise them.

#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/bug.h>
#include <linux/string.h>
#include "kuramoto_math.h"

/* ── Sine lookup table ─────────────────────────────────────────
 * sin(2π·i/256) × 65536 for i ∈ [0, 256).  Generated offline so the
 * kernel never needs floating point.  The table is its own cyclic
 * continuation: index i and i+256 map to the same value.
 */
const s32 kuramoto_sin_table[SIN_TABLE_SIZE] = {
    0,1608,3216,4821,6424,8022,9616,11204,12785,14359,15924,17479,19024,20557,22078,23586,
    25080,26558,28020,29466,30893,32303,33692,35062,36410,37736,39040,40320,41576,42806,44011,45190,
    46341,47464,48559,49624,50660,51665,52639,53581,54491,55368,56212,57022,57798,58538,59244,59914,
    60547,61145,61705,62228,62714,63162,63572,63944,64277,64571,64827,65043,65220,65358,65457,65516,
    65536,65516,65457,65358,65220,65043,64827,64571,64277,63944,63572,63162,62714,62228,61705,61145,
    60547,59914,59244,58538,57798,57022,56212,55368,54491,53581,52639,51665,50660,49624,48559,47464,
    46341,45190,44011,42806,41576,40320,39040,37736,36410,35062,33692,32303,30893,29466,28020,26558,
    25080,23586,22078,20557,19024,17479,15924,14359,12785,11204,9616,8022,6424,4821,3216,1608,
    0,-1608,-3216,-4821,-6424,-8022,-9616,-11204,-12785,-14359,-15924,-17479,-19024,-20557,-22078,-23586,
    -25080,-26558,-28020,-29466,-30893,-32303,-33692,-35062,-36410,-37736,-39040,-40320,-41576,-42806,-44011,-45190,
    -46341,-47464,-48559,-49624,-50660,-51665,-52639,-53581,-54491,-55368,-56212,-57022,-57798,-58538,-59244,-59914,
    -60547,-61145,-61705,-62228,-62714,-63162,-63572,-63944,-64277,-64571,-64827,-65043,-65220,-65358,-65457,-65516,
    -65536,-65516,-65457,-65358,-65220,-65043,-64827,-64571,-64277,-63944,-63572,-63162,-62714,-62228,-61705,-61145,
    -60547,-59914,-59244,-58538,-57798,-57022,-56212,-55368,-54491,-53581,-52639,-51665,-50660,-49624,-48559,-47464,
    -46341,-45190,-44011,-42806,-41576,-40320,-39040,-37736,-36410,-35062,-33692,-32303,-30893,-29466,-28020,-26558,
    -25080,-23586,-22078,-20557,-19024,-17479,-15924,-14359,-12785,-11204,-9616,-8022,-6424,-4821,-3216,-1608,
};

/* ── Integer square root (avoid libgcc dependency in module) ── */
static u32 kuramoto_isqrt(u64 x)
{
	u64 res = 0;
	u64 bit = (u64)1 << 62;

	while (bit > x)
		bit >>= 2;
	while (bit) {
		if (x >= res + bit) {
			x -= res + bit;
			res = (res >> 1) + bit;
		} else {
			res >>= 1;
		}
		bit >>= 2;
	}
	return (u32)res;
}

/* ── atan on [0, 1] (Q16.16 in, Q16.16 radians out) ────────────
 *
 * Hastings-style one-parameter fit:
 *     atan(x) ≈ (π/4)·x − x·(x−1)·(0.2447 + 0.0663·x),   x ∈ [0,1]
 *
 * Exact at the endpoints (x=0 → 0, x=1 → π/4); worst error ≈ 1.5e-3 rad
 * (0.09°) around x ≈ 0.5.  Ample for the monitoring-only mean phase ψ,
 * and it keeps the kernel free of floating point and of libgcc.
 *
 * FIX-K15b: replaces the previous `ratio >> 1` linear estimate.
 */
static u32 kuramoto_atan_unit(u32 x_q16)
{
	s64 t = (s64)x_q16;                  /* Q16.16, 0 .. Q16_ONE */
	s64 v;                               /* (π/4)·x */
	s64 k;                               /* 0.2447 + 0.0663·x    */
	s64 corr;

	if (t <= 0)
		return 0;
	if (t > Q16_ONE)
		t = Q16_ONE;

	v = ((s64)(Q16_PI_HALF / 2) * t) >> Q16_SHIFT;
	k  = 16034 + (((s64)4345 * t) >> Q16_SHIFT);          /* 0.2447, 0.0663 */
	corr = (((t - (s64)Q16_ONE) * t) >> Q16_SHIFT);
	corr = (corr * k) >> Q16_SHIFT;

	return (u32)(v - corr);
}

/* ── Order parameter: r·e^{iψ} = (1/N) Σ e^{iθ_j} ─────────────── */
u32 kuramoto_order_parameter(const u32 *phases, int n, u32 *psi_out)
{
	s64 sum_real = 0;
	s64 sum_imag = 0;
	int i;

	if (n <= 0)
		return 0;

	for (i = 0; i < n; i++) {
		sum_real += kuramoto_cos(phases[i]);
		sum_imag += kuramoto_sin(phases[i]);
	}

	/* Divide by N to get the mean vector (still in Q16.16). */
	sum_real = div_s64(sum_real, n);
	sum_imag = div_s64(sum_imag, n);

	/* r = sqrt(real² + imag²).
	 *
	 * FIX-K17: the old expression was `kuramoto_isqrt(r_sq) >> Q16_SHIFT`
	 * with the comment "operands are Q16.16, their squares are Q32.32, so
	 * we shift the result back to Q16.16".  That reasoning double-counts:
	 * sqrt() already halves the number of fractional bits, so isqrt() of a
	 * Q32.32 value IS the Q16.16 result.  The extra >>16 divided r by
	 * 65536, so a perfectly synchronised population reported r = 1/65536
	 * = 0.000015 instead of 1.000 — i.e. the scheduler's own coherence
	 * metric could never exceed ~0, and every threshold comparison
	 * against it (including /proc exposure and the self-tests) was
	 * comparing against numerical dust.
	 */
	{
		u64 r_sq = (u64)(sum_real * sum_real) + (u64)(sum_imag * sum_imag);
		u32 r = kuramoto_isqrt(r_sq);

		if (r > Q16_ONE)
			r = Q16_ONE;

		if (psi_out) {
			/*
			 * ψ = atan2(imag, real).
			 *
			 * FIX-K15b: the old code added Q16_PI when b < 0 and
			 * Q16_PI_HALF when a < 0, then added a *linear* (not
			 * arctangent) estimate of the ratio.  That is not a valid
			 * quadrant decomposition — e.g. (a,b) = (1,-1) gave
			 * π + 0.5 instead of 7π/4 — and the linear term
			 * `ratio >> 1` is only right for tiny angles.
			 *
			 * Proper octant method: fold into [0, π/2] using the
			 * larger of |a|,|b| as the denominator (so the argument
			 * to atan stays in [0,1]), then unfold by quadrant.
			 */
			if (sum_real == 0 && sum_imag == 0) {
				*psi_out = 0;
			} else {
				s64 a = sum_real, b = sum_imag;
				int neg_a = (a < 0), neg_b = (b < 0);
				u64 A = neg_a ? (u64)(-a) : (u64)a;
				u64 B = neg_b ? (u64)(-b) : (u64)b;
				u32 ang;       /* magnitude, in [0, π/2] */
				u32 psi;

				if (A >= B) {
					/* angle measured from the ±real axis */
					u32 t = A ? (u32)div_s64((s64)B << Q16_SHIFT,
								 (s64)A) : 0;
					ang = kuramoto_atan_unit(t);
				} else {
					/* angle measured from the ±imag axis */
					u32 t = (u32)div_s64((s64)A << Q16_SHIFT, (s64)B);
					ang = Q16_PI_HALF - kuramoto_atan_unit(t);
				}

				if (!neg_b)
					psi = neg_a ? (Q16_PI - ang) : ang;        /* Q1 / Q2 */
				else
					psi = neg_a ? (Q16_PI + ang)               /* Q3 */
						    : (Q16_2PI - ang);             /* Q4 */

				*psi_out = psi % Q16_2PI;
			}
		}
		return r;
	}
}

/* ── Advance phases one Euler step ─────────────────────────────
 *
 *   dθ_i/dt = ω_i + (K/N) Σ_j sin(θ_j - θ_i)
 *   θ_i(t+dt) = θ_i + (ω_i + coupling) * dt
 *
 * The coupling sum is O(N²) per step; for N ≤ 256 this is 65k sin
 * lookups, well under the 100 µs budget on modern CPUs.
 */
u32 kuramoto_advance_phases(u32 *phases, const u32 *omegas,
			    int n, u32 K, u32 dt_q16)
{
	s32 coupling[KURAMOTO_N_MAX];
	int i, j;

	if (n <= 0)
		return 0;
	if (n > KURAMOTO_N_MAX)
		n = KURAMOTO_N_MAX;

	/* Step 1: compute coupling term for each oscillator. */
	for (i = 0; i < n; i++) {
		s32 sum = 0;

		for (j = 0; j < n; j++) {
			if (i == j)
				continue;
			/* sin(θ_j - θ_i) in Q16.16.
			 *
			 * FIX-K15: must go through kuramoto_sin_diff().  A bare
			 * u32 `phases[j] - phases[i]` wraps mod 2^32 when
			 * θ_j < θ_i, and 2^32 is not a multiple of Q16_2PI, so
			 * the reduction inside kuramoto_sin() would return a
			 * value that is not congruent to (θ_j - θ_i) mod 2π. */
			sum += kuramoto_sin_diff(phases[j], phases[i]);
		}
		/* (1/N) Σ sin(...). */
		sum = div_s64((s64)sum, n);
		/* K * coupling  (both Q16.16 → shift). */
		coupling[i] = (s32)(((s64)sum * K) >> Q16_SHIFT);
	}

	/* Step 2+3: integrate θ_i += (ω_i + coupling) * dt, then commit with
	 * a proper modulo-2π reduction.
	 *
	 * FIX-K5 (KERNEL_DEEP_DIVE.md): the old code did a bare
	 * `phases[i] = new_phases[i]`, letting phases grow without bound.
	 * With ω = 1.0 (Q16 = 65536), dt = 7 and one advance per 100 µs the
	 * phase grows by ~70 000 per second, so it crosses Q16_2PI = 411775
	 * after roughly 5.9 seconds of uptime.  From that moment
	 * kuramoto_distance_to_wrap() (Q16_2PI - phase, u32) underflows and
	 * the switch detector silently degrades to "pick the largest phase".
	 *
	 * FIX-K18: the naive reduction `phases[i] = (phases[i] + (u32)step) %
	 * Q16_2PI` is wrong whenever the increment is negative — which the
	 * coupling term makes common: an oscillator that runs ahead of the
	 * population gets a negative Σ sin(θ_j − θ_i) and is pulled back.
	 * A negative increment wraps the u32 sum modulo 2^32, and 2^32 is
	 * not a multiple of Q16_2PI (2^32 mod 411775 = 154046), so reducing
	 * the wrapped value mod 2π yields an angle unrelated to the true
	 * one.  Doing the whole update in s64 and normalising the sign
	 * afterwards is exact.
	 */
	for (i = 0; i < n; i++) {
		s64 dtheta = (s64)omegas[i] + (s64)coupling[i];
		s64 step = dtheta * (s64)dt_q16;
		s64 np;

		/* Q16.16 × Q16.16 = Q32.32 → shift back to Q16.16. */
		np = (s64)phases[i] + (step >> Q16_SHIFT);

		np %= (s64)Q16_2PI;
		if (np < 0)
			np += Q16_2PI;

		phases[i] = (u32)np;
	}

	/* Return updated order parameter. */
	return kuramoto_order_parameter(phases, n, NULL);
}
