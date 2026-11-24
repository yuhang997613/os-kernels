#!/usr/bin/env python3
"""validate_kernel_module.py — static validator for the kernel_module directory.

Checks that the Kuramoto OS / Tri-Domain OS kernel port contains:
  1. A sched_class struct with all required hooks.
  2. All 6 syscalls (numbers 100–105).
  3. CPBL learning implementation (rbtree + inject + feedback + Lyapunov).
  4. Kuramoto phase advance (the ODE integrator).

Usage:
    python3 validate_kernel_module.py
"""
from __future__ import annotations

import os
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent

# ── Expected sched_class hooks ────────────────────────────────────────
REQUIRED_SCHED_HOOKS = [
    "enqueue_task",
    "dequeue_task",
    "pick_next_task",
    "task_tick",
    "task_fork",
    "switched_to",
    "switched_from",
    "prio_changed",
    "get_rr_interval",
    "update_curr",
    "select_task_rq",
    "set_next_task",
    "put_prev_task",
    "balance",
]

# ── Expected syscalls (100–105) ───────────────────────────────────────
REQUIRED_SYSCALLS = {
    100: ("yield_kuramoto", "sys_yield_kuramoto"),
    101: ("set_phase_coupling", "sys_set_phase_coupling"),
    102: ("inject_force", "sys_inject_force"),
    103: ("get_order_param", "sys_get_order_param"),
    104: ("register_oscillator", "sys_register_oscillator"),
    105: ("set_phase_affinity", "sys_set_phase_affinity"),
}

# ── Required CPBL features ────────────────────────────────────────────
REQUIRED_CPBL = [
    ("rbtree usage", r"rb_tree|rb_root|rb_node|rb_insert|rb_erase"),
    ("pattern inject", r"cpbl_inject"),
    ("pattern feedback", r"cpbl_feedback"),
    ("lyapunov function", r"lyapunov|cpbl_update_lyapunov"),
    ("pattern lookup", r"cpbl_lookup"),
]

# ── Required Kuramoto features ────────────────────────────────────────
REQUIRED_KURAMOTO = [
    ("phase advance (ODE)", r"kuramoto_advance"),
    ("order parameter", r"order_parameter|kuramoto_order_parameter"),
    ("sin table", r"sin_table|kuramoto_sin_table"),
    ("fixed-point Q16", r"Q16_|q16|Q16_SHIFT"),
]


def read_source(name: str) -> str:
    p = HERE / name
    if not p.exists():
        return ""
    return p.read_text(encoding="utf-8", errors="replace")


def strip_c_comments(text: str) -> str:
    """Remove C comments so regexes don't match commented-out code."""
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def find_sched_class_struct(text: str) -> str | None:
    """Extract the sched_class struct body (between { and the matching })."""
    m = re.search(r"struct\s+sched_class\s+\w+\s*=\s*\{", text)
    if not m:
        m = re.search(r"sched_class\s+\w+\s*=\s*\{", text)
    if not m:
        return None
    start = m.end()
    depth = 1
    i = start
    while i < len(text) and depth > 0:
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
        i += 1
    return text[start:i]


def check_sched_hooks(sched_c: str) -> list[tuple[str, bool, str]]:
    """Verify each required hook appears in the sched_class struct body."""
    results = []
    body = find_sched_class_struct(sched_c)
    if not body:
        results.append(("sched_class struct", False,
                        "struct sched_class definition not found"))
        for hook in REQUIRED_SCHED_HOOKS:
            results.append((f"  .{hook}", False, "struct missing"))
        return results

    results.append(("sched_class struct found", True,
                    f"{len(body)} chars in struct body"))

    for hook in REQUIRED_SCHED_HOOKS:
        # Match ".enqueue_task" or ".enqueue_task = ..."
        pat = re.compile(r"\.\s*" + re.escape(hook) + r"\b")
        found = bool(pat.search(body))
        detail = "present in struct" if found else "MISSING from struct"
        results.append((f"  .{hook}", found, detail))
    return results


def check_syscalls(bridge_c: str, bridge_h: str) -> list[tuple[str, bool, str]]:
    """Verify all 6 syscalls (100–105) are defined."""
    combined = bridge_c + "\n" + bridge_h
    results = []
    for nr, (name, func) in REQUIRED_SYSCALLS.items():
        # Check function definition: "long sys_yield_kuramoto(" or "long sys_yield_kuramoto ("
        func_pat = re.compile(
            r"\blong\s+" + re.escape(func) + r"\s*\(", re.MULTILINE)
        nr_pat = re.compile(r"\b" + str(nr) + r"\b")
        has_func = bool(func_pat.search(combined))
        has_nr = bool(nr_pat.search(combined))
        ok = has_func and has_nr
        detail = f"func={'yes' if has_func else 'no'} nr={'yes' if has_nr else 'no'}"
        results.append((f"  syscall {nr} ({name})", ok, detail))
    return results


def check_cpbl(cpbl_c: str) -> list[tuple[str, bool, str]]:
    results = []
    for label, pattern in REQUIRED_CPBL:
        pat = re.compile(pattern, re.IGNORECASE)
        found = bool(pat.search(cpbl_c))
        detail = "found" if found else "MISSING"
        results.append((f"  CPBL: {label}", found, detail))
    return results


def check_kuramoto(math_c: str, sched_c: str) -> list[tuple[str, bool, str]]:
    combined = math_c + "\n" + sched_c
    results = []
    for label, pattern in REQUIRED_KURAMOTO:
        pat = re.compile(pattern, re.IGNORECASE)
        found = bool(pat.search(combined))
        detail = "found" if found else "MISSING"
        results.append((f"  Kuramoto: {label}", found, detail))
    return results


def check_module_metadata(text: str, fname: str) -> list[tuple[str, bool, str]]:
    results = []
    has_license = "MODULE_LICENSE" in text
    has_author = "MODULE_AUTHOR" in text
    results.append((f"  {fname}: MODULE_LICENSE", has_license,
                    "present" if has_license else "MISSING"))
    results.append((f"  {fname}: MODULE_AUTHOR", has_author,
                    "present" if has_author else "MISSING"))
    return results


def main() -> int:
    print("=" * 70)
    print("  kernel_module validator — Kuramoto OS / Tri-Domain OS port")
    print("=" * 70)
    #
    # FIX-K11 (KERNEL_DEEP_DIVE.md): this script is TEXTUAL inspection
    # only — regex over the sources plus Path.exists().  No compiler is
    # invoked, nothing is linked, nothing is executed.  It therefore
    # cannot detect a numeric defect: both K15 (sine table indexed with
    # the wrong scale, off by a factor of 2*pi) and K17 (order parameter
    # shifted 16 bits too far) sat behind a "48/48 PASS" from this
    # script.  Say so explicitly whenever it runs, so nobody cites it as
    # build or functional evidence again.
    print("  NOTE: textual/regex inspection ONLY — no compiler, no linker,")
    print("        no execution.  For real verification run: make host-test")
    print("        (compiles and executes the fixed-point math core).")
    print("=" * 70)

    # Read all sources
    math_c = strip_c_comments(read_source("kuramoto_math.c"))
    sched_c = strip_c_comments(read_source("kuramoto_sched.c"))
    cpbl_c = strip_c_comments(read_source("cpbl_kernel.c"))
    bridge_c = strip_c_comments(read_source("tridomain_bridge.c"))
    bridge_h = strip_c_comments(read_source("tridomain_bridge.h"))
    test_c = strip_c_comments(read_source("test_module.c"))

    all_results: list[tuple[str, bool, str]] = []
    n_pass = 0
    n_fail = 0

    def section(title: str, results: list[tuple[str, bool, str]]):
        nonlocal n_pass, n_fail
        print(f"\n── {title} ──")
        for name, ok, detail in results:
            mark = "PASS" if ok else "FAIL"
            print(f"  [{mark}] {name:42s} {detail}")
            if ok:
                n_pass += 1
            else:
                n_fail += 1
        all_results.extend(results)

    section("1. sched_class hooks", check_sched_hooks(sched_c))
    section("2. syscalls 100–105", check_syscalls(bridge_c, bridge_h))
    section("3. CPBL learning", check_cpbl(cpbl_c))
    section("4. Kuramoto advance + math", check_kuramoto(math_c, sched_c))

    section("5. module metadata", (
        check_module_metadata(read_source("kuramoto_sched.c"), "kuramoto_sched.c") +
        check_module_metadata(read_source("tridomain_bridge.c"), "tridomain_bridge.c") +
        check_module_metadata(read_source("test_module.c"), "test_module.c")
    ))

    # File inventory
    print("\n── 6. file inventory ──")
    expected = [
        "kuramoto_math.h", "kuramoto_math.c",
        "kuramoto_sched.h", "kuramoto_sched.c",
        "cpbl_kernel.h", "cpbl_kernel.c",
        "tridomain_bridge.h", "tridomain_bridge.c",
        "test_module.c", "Makefile", "README.md",
        "validate_kernel_module.py",
    ]
    for f in expected:
        p = HERE / f
        exists = p.exists()
        size = p.stat().st_size if exists else 0
        mark = "OK" if exists else "MISSING"
        print(f"  [{mark}] {f:30s} {size:6d} bytes")
        if exists:
            n_pass += 1
        else:
            n_fail += 1

    # Line counts for .c/.h files
    print("\n── 7. source line counts ──")
    for f in sorted(HERE.glob("*.[ch]")):
        lines = len(read_source(f.name).splitlines())
        print(f"  {f.name:30s} {lines:5d} lines")

    # Summary
    print("\n" + "=" * 70)
    print(f"  RESULT: {n_pass} passed, {n_fail} failed")
    print("=" * 70)
    return 1 if n_fail > 0 else 0


if __name__ == "__main__":
    sys.exit(main())
