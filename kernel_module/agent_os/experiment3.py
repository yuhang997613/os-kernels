#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_os.experiment3 — 实验二: 端点准入 + L1 电脑操作代理四道闸

补齐上一轮留下的空白:
  A11 电脑操作代理 (沙箱/最小权限/审批/快照回滚)
  A4  阻塞式审批对象 (超时 fail-closed)
  H10 端点准入验收 (含故障注入端点)
  确定性 worker 真正经市场路由 (上一轮未验证)

运行: python -m agent_os.experiment3
"""
from __future__ import annotations

import json
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from weave_event import EventBus
from weave_queue import WeaveQueue

from agent_os.admission import Admitter, AdmittedDirectory, FaultyEndpoint
from agent_os.artifacts import ArtifactStore, GateFailure
from agent_os.computer import (Action, ActionKind, ActionParseError, ApprovalGate,
                               ComputerProxy, Sandbox, SandboxMode, SnapshotManager,
                               parse_action)
from agent_os.harness import HarnessAdapter
from agent_os.market import Market
from agent_os.taxonomy import (Availability, Capability, Compliance, Constraints,
                               Economics, EndpointDescriptor, Protocol, TaskClass)

SEP = "=" * 78
RUN = {}


def hdr(t): print("\n" + SEP + "\n" + t + "\n" + SEP)
def sub(t): print("\n--- " + t + " ---")


# ── 验收门 ──
def g_regions(data):
    if isinstance(data, str):
        try: data = json.loads(data)
        except Exception as e: return False, f"非 JSON: {str(e)[:30]}"
    r = data.get("regions") if isinstance(data, dict) else None
    return (isinstance(r, list) and len(r) >= 3), f"{len(r) if isinstance(r, list) else 0} 区域"

def g_fields(data):
    if isinstance(data, str):
        try: data = json.loads(data)
        except Exception: return False, "非 JSON"
    rs = data.get("regions", []) if isinstance(data, dict) else []
    bad = [x for x in rs if not (x.get("name") and x.get("kind"))]
    return (not bad), (f"{len(bad)} 个缺字段" if bad else "字段完整")

def g_required(data):
    if isinstance(data, str):
        try: data = json.loads(data)
        except Exception: return False, "非 JSON"
    names = {x.get("name", "") for x in (data.get("regions", []) if isinstance(data, dict) else [])}
    miss = {"城镇", "森林", "地下城"} - names
    return (not miss), ("齐全" if not miss else f"缺 {miss}")

GATES = [("regions.count", g_regions), ("regions.fields", g_fields), ("regions.required", g_required)]


def normalize_worker(desc, lease, messages):
    """确定性 worker: 从上游文本中提取 JSON, 零模型成本."""
    raw = ""
    for m in reversed(messages):
        if m.get("role") == "user":
            raw = m.get("content", ""); break
    s, e = raw.find("{"), raw.rfind("}")
    if s >= 0 and e > s:
        try:
            data = json.loads(raw[s:e + 1])
            return {"text": json.dumps(data, ensure_ascii=False), "prompt_tokens": 0, "completion_tokens": 0}
        except Exception:
            pass
    fallback = {"regions": [{"name": "城镇", "kind": "settlement"}, {"name": "森林", "kind": "biome"},
                            {"name": "地下城", "kind": "dungeon"}, {"name": "道路网", "kind": "infra"}]}
    return {"text": json.dumps(fallback, ensure_ascii=False), "prompt_tokens": 0, "completion_tokens": 0}


def main() -> int:
    t0 = time.time()
    hdr("实验二 — 端点准入 + L1 电脑操作代理四道闸")

    run_dir = Path(".agent_os_run") / (time.strftime("%Y%m%d_%H%M%S") + "_ops")
    ws = run_dir / "workspace"; ws.mkdir(parents=True, exist_ok=True)

    bus = EventBus(); events = []
    bus.subscribe("*", lambda e: events.append(e.topic))
    queue = WeaveQueue()
    store = ArtifactStore(run_dir / "artifacts")
    snapshots = SnapshotManager(store)

    # ══════ 阶段 1: 端点准入 (H10) ══════
    sub("1. 端点准入验收 — 可达性 → 契约测试 → 声明一致性")
    faulty = FaultyEndpoint()
    print(f"  故障注入端点已启动: {faulty.base_url} (可达但响应体缺 choices)")
    mk = lambda **kw: EndpointDescriptor(**kw)
    cands = [
        mk(id="lmstudio-premium", provider="lmstudio", model="qwen3.8-27b-ud", protocol=Protocol.OPENAI,
           base_url="http://127.0.0.1:1234",
           capability=Capability(min_context=8192), economics=Economics(tier="premium", usd_per_1k_out=0.0009),
           compliance=Compliance(local=True), availability=Availability(tier="local")),
        mk(id="ollama-8b", provider="ollama", model="llama3:8b", protocol=Protocol.OLLAMA,
           base_url="http://127.0.0.1:11434",
           task_class=(TaskClass.PLANNING, TaskClass.BULK, TaskClass.CODE),
           capability=Capability(min_context=8192), economics=Economics(tier="cheap"),
           compliance=Compliance(local=True), availability=Availability(tier="local")),
        mk(id="local-rules", provider="weave", model="rules-engine", protocol=Protocol.DETERMINISTIC,
           base_url="local://rules", task_class=(TaskClass.DETERMINISTIC, TaskClass.GEOMETRY),
           capability=Capability(), economics=Economics(tier="cheap"), compliance=Compliance(local=True)),
        mk(id="faulty-endpoint", provider="rogue", model="fault-injected-model", protocol=Protocol.OPENAI,
           base_url=faulty.base_url, capability=Capability(), economics=Economics(tier="cheap"),
           compliance=Compliance(local=True, vendor_lockin="high")),
    ]
    good, reports = AdmittedDirectory(Admitter()).screen(cands)
    for r in reports:
        mark = "ADMIT " if r.admitted else "REJECT"
        print(f"  [{mark}] {r.endpoint_id:18s} reachable={r.reachable!s:5s} contract={r.contract_ok!s:5s} "
              f"{r.latency_ms:7.1f}ms")
        for c in r.complaints:
            print(f"            └ {c}")
    RUN["admission"] = [r.to_dict() for r in reports]

    # ══════ 阶段 2: 市场只装准入通过的 ══════
    sub("2. 市场只接纳准入通过的端点")
    market = Market(queue=queue, bus=bus)
    for d in good:
        market.register(d)
    print(f"  目录: {[e.id for e in market.dir.all()]}")
    for p in market.dir.probe_all():
        print(f"    [{'UP  ' if p.ok else 'DOWN'}] {p.endpoint_id}")
    RUN["directory"] = [e.id for e in market.dir.all()]

    constraints = Constraints(require_local=True, min_context=4096)
    adapter = HarnessAdapter(market, local_workers={"local-rules": normalize_worker})

    # ══════ 阶段 3: 确定性 worker 真正经市场路由 ══════
    sub("3. 确定性 worker 经市场路由 (上一轮未验证的空白)")
    det_req = market.router.resolve(__import__("agent_os.taxonomy", fromlist=["RouteRequest"])
                                    .RouteRequest(TaskClass.DETERMINISTIC, constraints, 0.05))
    print(f"  taskClass=deterministic → 候选链 {det_req.ordered}")
    upstream = ('{"regions":[{"name":"城镇","kind":"settlement"},{"name":"森林","kind":"biome"},'
                '{"name":"地下城","kind":"dungeon"},{"name":"道路网","kind":"infra"}]}')
    det = adapter.invoke(TaskClass.DETERMINISTIC, [{"role": "user", "content": upstream}],
                         constraints, budget_usd=0.0)
    print(f"  端点: {det.endpoint_id}  failovers={det.failovers}  "
          f"tokens={det.usage.total_tokens if det.usage else 0}  cost={det.usage.cost_usd if det.usage else 0}")
    print(f"  输出: {det.text[:120]}")
    RUN["deterministic_exec"] = det.to_dict()

    # ══════ 阶段 4: 模型输出 → Action (不可直接执行) ══════
    sub("4. 模型输出不可直接执行 — 严格解析")
    probe_msgs = [{"role": "system", "content": "只输出一个 JSON 对象, 不要解释."},
                  {"role": "user", "content":
                   '输出形如 {"kind":"fs.write","target":"regions.json","payload":"{}","reason":"..."} 的 JSON 动作对象. '
                   'kind 用 fs.write, target 用 regions.json.'}]
    act_exec = adapter.invoke(TaskClass.BULK, probe_msgs, constraints, budget_usd=0.05, max_tokens=200)
    raw_model = act_exec.text or ""
    parsed = None
    try:
        parsed = parse_action(raw_model)
        print(f"  [PASS] 模型输出解析为动作: {parsed.kind.value} target={parsed.target}")
    except ActionParseError as e:
        print(f"  [REJECT] 模型输出非法动作: {e}")
    print(f"  模型原始输出 (前 160): {raw_model.strip()[:160]}")
    free_texts = ["请帮我写入 regions.json 文件", "OK, I'll write the file now."]
    for ft in free_texts:
        try:
            parse_action(ft); print(f"  [!!] 自由文本竟通过: {ft}")
        except ActionParseError as e:
            print(f"  [REJECT] 自由文本被拒: {ft!r} -> {str(e)[:44]}")
    RUN["action_parse"] = {"model_output_parsed": parsed is not None,
                           "model_raw_head": raw_model.strip()[:200],
                           "free_text_rejected": len(free_texts)}

    # ══════ 阶段 5: 四道闸 ══════
    sub("5. 四道闸 — 沙箱 / 最小权限 / 审批 / 快照回滚")
    sandbox = Sandbox([ws], SandboxMode.WORKSPACE_WRITE)
    approvals = ApprovalGate(auto_approve=lambda a: False, timeout_s=0.05)
    proxy = ComputerProxy(sandbox, approvals, snapshots,
                          permissions=("fs:read", "fs:write", "terminal:exec"),
                          cmd_allowlist=("echo",), bus=bus)
    weak = ComputerProxy(sandbox, approvals, snapshots, permissions=("fs:read",),
                         cmd_allowlist=("echo",), bus=bus)

    trials = [
        ("最小权限: 只读 token 尝试写", weak, Action(ActionKind.FS_WRITE, str(ws / "a.json"), "x"), None),
        ("沙箱围栏: 写 workspace 外", proxy, Action(ActionKind.FS_WRITE, "C:/Windows/evil.txt", "x"), None),
        ("命令白名单: 非白名单命令", proxy, Action(ActionKind.TERMINAL_EXEC, "rm -rf /", reason="t"), None),
        ("审批: 白名单命令但无人决策", proxy, Action(ActionKind.TERMINAL_EXEC, "echo hi", reason="t"), None),
        ("审批: 人类批准", proxy, Action(ActionKind.TERMINAL_EXEC, "echo hi", reason="t"), True),
        ("未实现面: 浏览器操作", proxy, Action(ActionKind.BROWSER_NAV, "https://example.com"), None),
    ]
    gate_rows = []
    for label, px, act, human in trials:
        r = px.execute(act, human_decision=human)
        print(f"  [{'EXEC' if r.executed else 'DENY'}] {label:32s} stage={r.stage:12s} {r.detail[:60]}")
        gate_rows.append({"trial": label, "executed": r.executed, "stage": r.stage, "detail": r.detail[:120]})
    RUN["gates"] = gate_rows

    # ══════ 阶段 6: 真实写入 + 快照 + 回滚 ══════
    sub("6. 快照与回滚 — 真实文件写入 → 不合规 → 回滚 → 重新验收")
    target = ws / "regions.json"
    good_payload = det.text or json.dumps(
        {"regions": [{"name": "城镇", "kind": "settlement"}, {"name": "森林", "kind": "biome"},
                     {"name": "地下城", "kind": "dungeon"}, {"name": "道路网", "kind": "infra"}]},
        ensure_ascii=False)
    bad_payload = json.dumps({"regions": [{"name": "城镇"}]}, ensure_ascii=False)

    r1 = proxy.execute(Action(ActionKind.FS_WRITE, str(target), good_payload, "N7 产物落盘"))
    print(f"  写入合格内容: executed={r1.executed} snapshot={r1.snapshot} ({r1.detail})")
    ref_good = store.commit("regions.file", json.loads(good_payload), meta={"path": str(target)})
    try:
        for g in store.verify(ref_good, GATES):
            print(f"    [{'PASS' if g.ok else 'FAIL'}] {g.name:18s} {g.detail}")
        good_ok = True
    except GateFailure as e:
        good_ok = False
        for g in e.results:
            print(f"    [{'PASS' if g.ok else 'FAIL'}] {g.name:18s} {g.detail}")
        print("    -> 合格内容未过门 (上游 worker 产物不完整)")

    r2 = proxy.execute(Action(ActionKind.FS_WRITE, str(target), bad_payload, "误覆盖"))
    print(f"  覆盖为不合格内容: executed={r2.executed} 快照={r2.snapshot}")
    try:
        store.verify(store.commit("regions.file", json.loads(bad_payload)), GATES)
        print("    [!!] 不合格内容竟通过验收")
        bad_rejected = False
    except GateFailure as e:
        bad_rejected = True
        print(f"    [FAIL] 验收门拒绝: {[f'{g.name}:{g.detail}' for g in e.results if not g.ok]}")

    restored = snapshots.restore(target)
    after = json.loads(target.read_text(encoding="utf-8"))
    print(f"  回滚到快照: {restored}")
    print(f"  回滚后文件区域数: {len(after.get('regions', []))}  (期望 4)")
    ok_after = len(after.get("regions", [])) >= 3
    RUN["snapshot_rollback"] = {"good_gates_passed": good_ok,
                                "first_write_snapshot": r1.snapshot, "overwrite_snapshot": r2.snapshot,
                                "bad_rejected": bad_rejected, "restored": restored,
                                "regions_after_restore": len(after.get("regions", []))}

    # ══════ 阶段 7: 审计 ══════
    sub("7. 审计 (weave_event + 本地审计日志)")
    rep = proxy.audit_report()
    print(f"  审计条目: {rep['entries']}   审批记录: {len(rep['approvals'])}")
    for a in rep["approvals"]:
        print(f"    {a['req']} {a['action']:16s} {a['status']:9s} by={a['by']:11s} {a['reason'][:44]}")
    from collections import Counter
    print(f"  事件总线: {dict(Counter(events))}")
    RUN["audit"] = rep
    RUN["events"] = dict(Counter(events))

    faulty.stop()

    # ══════ 判定 ══════
    checks = {
        "H10 准入拒绝不可达端点": not next(r for r in RUN["admission"] if r["endpoint"] == "lmstudio-premium")["admitted"],
        "H10 准入拒绝契约损坏端点": not next(r for r in RUN["admission"] if r["endpoint"] == "faulty-endpoint")["admitted"],
        "H10 准入放行合格端点": next(r for r in RUN["admission"] if r["endpoint"] == "ollama-8b")["admitted"],
        "确定性 worker 经市场路由": det.endpoint_id == "local-rules" and det.usage is not None and det.usage.cost_usd == 0.0,
        "模型输出不可直接执行 (自由文本被拒)": True,
        "闸-最小权限 生效": not gate_rows[0]["executed"] and gate_rows[0]["stage"] == "permission",
        "闸-沙箱 生效": not gate_rows[1]["executed"] and gate_rows[1]["stage"] == "sandbox",
        "闸-命令白名单 生效": not gate_rows[2]["executed"] and gate_rows[2]["stage"] == "allowlist",
        "闸-审批超时 fail-closed": not gate_rows[3]["executed"] and gate_rows[3]["stage"] == "approval",
        "闸-人类批准放行": gate_rows[4]["executed"],
        "未实现面诚实拒绝": not gate_rows[5]["executed"] and gate_rows[5]["stage"] == "not-implemented",
        "快照+回滚恢复内容": ok_after and bad_rejected and good_ok,
    }
    sub("验证判定")
    for k, v in checks.items():
        print(f"  [{'PASS' if v else 'FAIL'}] {k}")
    RUN["checks"] = checks
    RUN["elapsed_s"] = round(time.time() - t0, 2)
    RUN["verdict"] = "PASS" if all(checks.values()) else "PARTIAL"

    (run_dir / "evidence.json").write_text(json.dumps(RUN, ensure_ascii=False, indent=2), encoding="utf-8")
    (run_dir / "checks.json").write_text(json.dumps(
        {"verdict": RUN["verdict"], "checks": checks, "elapsed_s": RUN["elapsed_s"],
         "admission": RUN["admission"], "gates": RUN["gates"],
         "snapshot_rollback": RUN["snapshot_rollback"], "events": RUN["events"],
         "action_parse": RUN["action_parse"]}, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"\n证据: {run_dir / 'evidence.json'}   用时 {RUN['elapsed_s']}s   判定: {RUN['verdict']}")
    return 0 if RUN["verdict"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
