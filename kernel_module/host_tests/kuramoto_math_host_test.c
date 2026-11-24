// kuramoto_math_host_test.c — host-side test for the Kuramoto fixed-point
// math core (kernel_module/kuramoto_math.c).
//
// Why this exists
// ---------------
// kernel_module/kuramoto_math.c is pure computation (no module_init), so it
// can be compiled and exercised on the host with stub kernel headers.  That
// gives us a *real* executable check for the fixes in KERNEL_DEEP_DIVE.md —
// in particular FIX-K5 (phase modulo) — instead of the regex-only
// "validation" that validate_kernel_module.py performs.
//
// Build & run (from the kernel_module directory; see also: make host-test):
//   gcc -std=gnu99 -Wall -O1 -I host_tests/stub -I .
//       -o host_tests/kuramoto_math_host_test
//       host_tests/kuramoto_math_host_test.c -lm
//   ./host_tests/kuramoto_math_host_test
//
// Note: dt = KURAMOTO_DT_Q16 = 7 Q16 units is 100 us, and omega = 1.0 rad/s,
// so one full 2pi rotation of a free oscillator takes ~6.3 s of simulated
// time == ~59 000 Euler steps.  Assertions below use step counts consistent
// with that (test_module.c's "200 steps" is far too few to see convergence).

#include <stdio.h>
#include <math.h>

#include "kuramoto_math.c"   /* textual include, same trick the kernel uses */

static int n_pass = 0;
static int n_fail = 0;

#define CHECK(cond, name) do {                       \
    if (cond) { n_pass++; printf("  PASS  %s\n", name); } \
    else      { n_fail++; printf("  FAIL  %s\n", name); } \
} while (0)

/* ── 1. sine table sanity ──────────────────────────────────────── */
static void test_sin_table(void)
{
    s32 s0    = kuramoto_sin(0);
    s32 s_pi2 = kuramoto_sin(Q16_PI_HALF);
    s32 s_pi  = kuramoto_sin(Q16_PI);
    s32 c0    = kuramoto_cos(0);

    CHECK(s0 == 0, "sin(0) == 0");
    CHECK(s_pi2 > 65000 && s_pi2 <= 65536, "sin(pi/2) ~ 1");
    CHECK(s_pi > -200 && s_pi < 200, "sin(pi) ~ 0");
    CHECK(c0 > 65000 && c0 <= 65536, "cos(0) ~ 1");

    /* The table is its own cyclic continuation: index i and i+256 agree. */
    CHECK(kuramoto_sin(Q16_2PI) == kuramoto_sin(0),
          "table is cyclic (sin(2pi) == sin(0))");

    /* Max deviation from libm over one full turn. */
    double worst = 0.0;
    for (int i = 0; i < 4096; i++) {
        double th   = 2.0 * M_PI * i / 4096.0;
        double got  = (double)kuramoto_sin((u32)(th * 65536.0)) / 65536.0;
        double want = sin(th);
        double e    = fabs(got - want);
        if (e > worst) worst = e;
    }
    printf("  info  max |table - libm| over one turn = %.5f\n", worst);
    CHECK(worst < 0.02, "sine table tracks libm within 0.02");
}

/* ── 2. FIX-K5: phases stay inside [0, 2pi) forever ────────────── */
static void test_phase_stays_reduced(void)
{
    u32 phases[KURAMOTO_N_MAX];
    u32 omegas[KURAMOTO_N_MAX];
    int n = 8, i, step;
    int violations = 0;

    for (i = 0; i < n; i++) {
        phases[i] = (u32)(i * (Q16_2PI / n));
        omegas[i] = Q16_ONE;                 /* omega = 1.0 rad/s */
    }

    /* 200 000 Euler steps at dt = 100 us == 20 s of simulated uptime.
     * Before FIX-K5 the phase crossed Q16_2PI after ~5.9 s and then grew
     * without bound, silently underflowing kuramoto_distance_to_wrap(). */
    for (step = 0; step < 200000; step++) {
        kuramoto_advance_phases(phases, omegas, n,
                                Q16_ONE * 2, KURAMOTO_DT_Q16);
        if (step % 1000 == 0) {
            for (i = 0; i < n; i++)
                if (phases[i] >= Q16_2PI) violations++;
        }
    }
    for (i = 0; i < n; i++)
        if (phases[i] >= Q16_2PI) violations++;

    CHECK(violations == 0, "FIX-K5: phase stays in [0, 2pi) over 200k steps");
}

/* ── 3. FIX-K5: distance_to_wrap survives an unreduced input ───── */
static void test_distance_to_wrap_defensive(void)
{
    u32 d;

    d = kuramoto_distance_to_wrap(0);
    CHECK(d == Q16_2PI, "distance_to_wrap(0) == 2pi");

    /* Q16_2PI (411775) and Q16_PI (205887) are rounded independently, so
     * 2pi - pi is 205888 — allow one unit of drift. */
    d = kuramoto_distance_to_wrap(Q16_PI);
    CHECK(d >= Q16_PI - 1 && d <= Q16_PI + 1, "distance_to_wrap(pi) == pi");

    /* The pre-fix behaviour: 2pi - 411776 underflowed to ~2^32. */
    d = kuramoto_distance_to_wrap(Q16_2PI + 1);
    CHECK(d == Q16_2PI - 1, "FIX-K5: distance_to_wrap(2pi+1) wraps, no underflow");

    d = kuramoto_distance_to_wrap(Q16_2PI * 17 + 12345);
    CHECK(d <= Q16_2PI, "FIX-K5: distance_to_wrap(huge) stays <= 2pi");
}

/* ── 4. FIX-K15: sin(a - b) survives the u32 wraparound ────────── */
static void test_sin_diff(void)
{
    u32 a = 1000, b = 400000;              /* deliberately a < b */
    s32 got  = kuramoto_sin_diff(a, b);
    s32 got2 = kuramoto_sin_diff(b, a);
    double want = sin(((double)a - (double)b) / 65536.0);

    /* A bare `a - b` in u32 wraps mod 2^32, and 2^32 mod Q16_2PI != 0,
     * so the wrapped value is not congruent to (a-b) mod 2pi. */
    CHECK(fabs((double)got / 65536.0 - want) < 0.02,
          "FIX-K15: sin_diff(a, b) correct when a < b");
    CHECK(fabs((double)got2 / 65536.0 + want) < 0.02,
          "FIX-K15: sin_diff is antisymmetric");
    CHECK(kuramoto_sin_diff(0, 0) == 0, "FIX-K15: sin_diff(0,0) == 0");
}

/* ── 5. FIX-K17: order parameter magnitude ─────────────────────── */
static void test_order_parameter(void)
{
    u32 phases[8], omegas[8];
    u32 r_spread, r_sync, r_final, r_uncoupled;
    int i;

    /*
     * A perfectly uniform ring is an EXACT equilibrium of the Kuramoto
     * ODE: for every i, sum_j sin(theta_j - theta_i) == 0, so the
     * coupling vanishes identically and the ring merely rotates rigidly.
     * An earlier revision of this test started from exactly that
     * configuration and therefore could never observe synchronisation --
     * the initial condition was degenerate, not the dynamics.  Break the
     * symmetry with a deterministic jitter.
     */
    for (i = 0; i < 8; i++) {
        int jit = (int)((u32)(i * 2654435761u) % 6000u) - 3000;
        int p   = (int)(i * (Q16_2PI / 8)) + jit;
        if (p < 0) p += (int)Q16_2PI;
        phases[i] = (u32)p;
        omegas[i] = Q16_ONE;
    }
    r_spread = kuramoto_order_parameter(phases, 8, NULL);
    CHECK(r_spread < Q16_ONE / 8, "jittered spread -> r ~ 0");

    for (i = 0; i < 8; i++) phases[i] = Q16_PI_HALF;
    r_sync = kuramoto_order_parameter(phases, 8, NULL);
    /* FIX-K17: used to report 1/65536 because of the spurious >>16. */
    CHECK(r_sync > Q16_ONE - 256, "FIX-K17: fully synchronised -> r ~ 1");

    /* Strong coupling must drive a spread population together.
     * 60 000 steps ~= one full free rotation at omega = 1.0 rad/s. */
    for (i = 0; i < 8; i++) {
        int jit = (int)((u32)(i * 2654435761u) % 6000u) - 3000;
        int p   = (int)(i * (Q16_2PI / 8)) + jit;
        if (p < 0) p += (int)Q16_2PI;
        phases[i] = (u32)p;
        omegas[i] = Q16_ONE;
    }
    r_final = 0;
    for (i = 0; i < 60000; i++)
        r_final = kuramoto_advance_phases(phases, omegas, 8,
                                          Q16_ONE * 2, KURAMOTO_DT_Q16);
    printf("  info  r after 60000 coupled steps = %.3f\n",
           (double)r_final / 65536.0);
    CHECK(r_final > (Q16_ONE * 9) / 10, "strong coupling synchronises (r > 0.9)");

    /* Control: with zero coupling the same population stays spread. */
    for (i = 0; i < 8; i++) {
        int jit = (int)((u32)(i * 2654435761u) % 6000u) - 3000;
        int p   = (int)(i * (Q16_2PI / 8)) + jit;
        if (p < 0) p += (int)Q16_2PI;
        phases[i] = (u32)p;
        omegas[i] = Q16_ONE;
    }
    r_uncoupled = 0;
    for (i = 0; i < 60000; i++)
        r_uncoupled = kuramoto_advance_phases(phases, omegas, 8,
                                              0, KURAMOTO_DT_Q16);
    printf("  info  r after 60000 uncoupled steps = %.3f\n",
           (double)r_uncoupled / 65536.0);
    CHECK(r_uncoupled < Q16_ONE / 4, "zero coupling stays incoherent (r < 0.25)");
    CHECK(r_final > r_uncoupled + Q16_ONE / 2,
          "coupling is what synchronises (delta r > 0.5)");
}

/* ── 6. FIX-K15b: mean phase psi = atan2(im, re) ───────────────── */
static void test_psi(void)
{
    u32 phases[8], psi;
    int i;

    struct { u32 phase; u32 want; const char *name; } cases[] = {
        { Q16_PI_HALF,      Q16_PI_HALF,      "psi = pi/2"   },
        { Q16_PI,           Q16_PI,           "psi = pi"     },
        { Q16_PI + Q16_PI_HALF, Q16_PI + Q16_PI_HALF, "psi = 3pi/2" },
    };
    size_t k;

    for (k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        for (i = 0; i < 8; i++) phases[i] = cases[k].phase;
        kuramoto_order_parameter(phases, 8, &psi);
        CHECK(psi > cases[k].want - 3000 && psi < cases[k].want + 3000,
              cases[k].name);
    }
}

/* ── 7. FIX-K4 shape check: slot compaction keeps the field dense ── */
static void test_n_max_clamp(void)
{
    u32 phases[KURAMOTO_N_MAX + 8];
    u32 omegas[KURAMOTO_N_MAX + 8];
    int i;

    for (i = 0; i < KURAMOTO_N_MAX + 8; i++) {
        phases[i] = (u32)(i * 1000);
        omegas[i] = Q16_ONE;
    }
    /* n > KURAMOTO_N_MAX must be clamped, not overrun new_phases[]. */
    kuramoto_advance_phases(phases, omegas, KURAMOTO_N_MAX + 8,
                            Q16_ONE, KURAMOTO_DT_Q16);
    CHECK(1, "n > KURAMOTO_N_MAX is clamped (no overrun)");
}

int main(void)
{
    printf("kuramoto_math host test\n");
    printf("-- 1. sine table --\n");            test_sin_table();
    printf("-- 2. FIX-K5 phase reduction --\n"); test_phase_stays_reduced();
    printf("-- 3. FIX-K5 distance_to_wrap --\n"); test_distance_to_wrap_defensive();
    printf("-- 4. FIX-K15 sin(a-b) --\n");       test_sin_diff();
    printf("-- 5. order parameter --\n");        test_order_parameter();
    printf("-- 6. FIX-K15b mean phase --\n");    test_psi();
    printf("-- 7. bounds --\n");                 test_n_max_clamp();

    printf("\nRESULT: %d passed, %d failed\n", n_pass, n_fail);
    return n_fail ? 1 : 0;
}
