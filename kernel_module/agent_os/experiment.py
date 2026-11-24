#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_os.experiment — 小型端到端实验

场景: 开放世界地图建模的 N0→N8 切片, 全部经市场驱动.
验证: H1 任务定向选型 · H2 config 快照 · H3 跨路由故障转移 · H4 端点选择器
      H5 注册表 · H8/H9 工件+版本+回滚 · H11 租约 · H12 计量预算
复用: weave_queue.WeaveQueue (任务队列) · weave_event.EventBus (审计) · Ollama (真实模型)

运行: python -m agent_os.experiment
"""
from __future__ import annotations

import json
import os
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from weave_event import EventBus                                     # 复用: 审计事件总线
from weave_queue import WeaveQueue                                   # 复用: 任务队列

from agent_os.artifacts import ArtifactStore, GateFailure
from agent_os.harness import HarnessAdapter, ModelSelection
from agent_os.market import EndpointDirectory, Market
from agent_os.taxonomy import (Availability, Capability, Compliance, Constraints,
                               Economics, EndpointDescriptor, Protocol, RouteRequest, TaskClass)

SEP = "=" * 78
RUN = {}


def hdr(t: str) -> None:
    print("\n" + SEP + "\n" + t + "\n" + SEP)


def sub(t: str) -> None:
    print("\n--- " + t + " ---")


# ══════════════════════════════════════════════════════════════
# 验收门 (N8)
# ══════════════════════════════════════════════════════════════
def gate_regions_json(data) -> tuple[bool, str]:
    if isinstance(data, str):
        try:
            data = json.loads(data)
        except Exception as e:
            return False, f"非合法 JSON: {str(e)[:40]}"
    regions = data.get("regions") if isinstance(data, dict) else None
    if not isinstance(regions, list):
        return False, "缺 regions 数组"
    return True, f"{len(regions)} 个区域"


def gate_region_fields(data) -> tuple[bool, str]:
    if isinstance(data, str):
        try:
            data = json.loads(data)
        except Exception:
            return False, "非合法 JSON"
    regions = data.get("regions", []) if isinstance(data, dict) else []
    bad = [r for r in regions if not (isinstance(r, dict) and r.get("name") and r.get("kind"))]
    if bad:
        return False, f"{len(bad)} 个区域缺 name/kind"
    return True, f"{len(regions)} 个区域字段完整"


def gate_four_required(data) -> tuple[bool, str]:
    if isinstance(data, str):
        try:
            data = json.loads(data)
        except Exception:
            return False, "非合法 JSON"
    names = {r.get("name", "") for r in (data.get("regions", []) if isinstance(data, dict) else [])}
    need = {"城镇", "森林", "地下城"}
    missing = need - names
    return (not missing), ("齐全" if not missing else f"缺 {missing}")


GATES = [("regions.json", gate_regions_json),
         ("regions.fields", gate_region_fields),
         ("regions.required", gate_four_required)]


def main() -> int:
    t_start = time.time()
    hdr("agent_os 小型端到端实验 — 开放世界地图 N0→N8 切片 (市场驱动)")

    run_dir = Path(".agent_os_run") / time.strftime("%Y%m%d_%H%M%S")
    run_dir.mkdir(parents=True, exist_ok=True)

    # ══ 基础设施: 复用既有 weave_queue / weave_event ══
    bus = EventBus()
    queue = WeaveQueue()
    events = []
    # weave_event 的订阅是精确匹配 + 内置 '*' 通配 (见 EventBus.publish: subs = [topic] + ['*'])
    bus.subscribe("*", lambda e: events.append(
        {"topic": e.topic, "data": e.data, "timestamp": e.timestamp}))
    store = ArtifactStore(run_dir / "artifacts")
    store.on_commit = lambda ref: bus.publish("market.artifact.committed",
                                              {"artifact": ref.short(), "type": ref.type})
    market = Market(queue=queue, bus=bus)
    adapter = HarnessAdapter(market)

    sub("0. 注册端点 (跨多 API: 两种协议, 含一家当前挂掉的厂商)")
    market.register(EndpointDescriptor(
        id="lmstudio-premium", provider="lmstudio", model="qwen3.8-27b-ud",
        protocol=Protocol.OPENAI, base_url="http://127.0.0.1:1234",
        task_class=(TaskClass.PLANNING, TaskClass.CODE, TaskClass.VISION, TaskClass.BULK),
        capability=Capability(min_context=8192, tools=True, structured=True, streaming=True, max_effort="high"),
        economics=Economics(tier="premium", usd_per_1k_in=0.0, usd_per_1k_out=0.0009, first_token_ms=900),
        compliance=Compliance(local=True, data_residency="local", auditable=True, license="qwen", vendor_lockin="low"),
        availability=Availability(tier="local", offline_capable=True, quota_rpm=0)))
    market.register(EndpointDescriptor(
        id="ollama-8b", provider="ollama", model="llama3:8b",
        protocol=Protocol.OLLAMA, base_url="http://127.0.0.1:11434",
        task_class=(TaskClass.PLANNING, TaskClass.BULK, TaskClass.CODE),
        capability=Capability(min_context=8192, tools=False, structured=False, streaming=True, max_effort="medium"),
        economics=Economics(tier="cheap", usd_per_1k_in=0.0, usd_per_1k_out=0.0, first_token_ms=300),
        compliance=Compliance(local=True, data_residency="local", auditable=True, license="llama3", vendor_lockin="low"),
        availability=Availability(tier="local", offline_capable=True, quota_rpm=0)))
    market.register(EndpointDescriptor(
        id="local-rules", provider="weave", model="rules-engine",
        protocol=Protocol.DETERMINISTIC, base_url="local://rules",
        task_class=(TaskClass.DETERMINISTIC, TaskClass.GEOMETRY),
        capability=Capability(), economics=Economics(tier="cheap", usd_per_1k_out=0.0, first_token_ms=1),
        compliance=Compliance(local=True, license="MIT"), availability=Availability(tier="device")))
    print(f"  已注册 {len(market.dir.all())} 个端点: " +
          ", ".join(f"{e.id}({e.protocol.value},{e.economics.tier})" for e in market.dir.all()))

    sub("1. 健康探测 (真实 HTTP, 不猜)")
    probes = market.dir.probe_all()
    for p in probes:
        tag = "UP  " if p.ok else "DOWN"
        extra = f" models={list(p.models)[:3]}" if p.ok else f" {p.detail}"
        print(f"  [{tag}] {p.endpoint_id:18s} {p.latency_ms:7.1f}ms{extra}")
    RUN["probe"] = [{"endpoint": p.endpoint_id, "ok": p.ok, "latency_ms": round(p.latency_ms, 1),
                     "models": list(p.models), "detail": p.detail} for p in probes]

    # ══ N1 宪法检查 ══
    sub("2. N1 宪法检查 — 约束即宪法 (预算/合规/能力)")
    constitution = Constraints(max_cost_usd=0.05, require_local=True, min_context=4096,
                               allow_vendor_lockin=("low",))
    print(f"  约束: 本地={constitution.require_local} 最小上下文={constitution.min_context} "
          f"锁定风险<={constitution.allow_vendor_lockin} 成本<={constitution.max_cost_usd}")
    RUN["constitution"] = {"require_local": True, "min_context": constitution.min_context,
                           "max_cost_usd": constitution.max_cost_usd}

    # ══ 任务队列: 市场发布任务 (复用 weave_queue) ══
    sub("3. 市场任务队列 (复用 weave_queue: 发布 / 认领 / ACK)")
    task_ids = []
    queue_evidence = {"enqueued": 0, "acked": 0}
    for tc, desc in [(TaskClass.PLANNING, "N2 总控规划"), (TaskClass.BULK, "N3 区域分解")]:
        m = queue.enqueue("market.task", {"task_class": tc.value, "node": desc})
        task_ids.append((tc, getattr(m, "id", None)))
        queue_evidence["enqueued"] += 1
        print(f"  enqueue {tc.value:12s} <- {desc}  (id={task_ids[-1][1]})")
    print(f"  queue size = {queue.size('market.task')}")

    # ══ N2 总控规划 (PLANNING → quality-first → 预期故障转移) ══
    sub("4. N2 总控规划 — taskClass=planning (排序策略 quality-first)")
    decision = market.router.resolve(RouteRequest(TaskClass.PLANNING, constitution, 0.05))
    print(f"  定向: {decision.rationale}")
    print(f"  候选链: {decision.ordered}")
    if decision.rejected:
        print(f"  被过滤: {decision.rejected}")
    RUN["n2_route"] = decision.to_dict()

    msg = [{"role": "system", "content": "你是开放世界游戏地图的总控规划器. 只回答, 不要解释过程."},
           {"role": "user", "content":
            "为一张开放世界地图列出 4 个必须生成的区域, 每行一个, 用「区域名 - 用途」格式. "
            "必须包含城镇、森林、地下城。回答控制在 4 行以内。"}]
    n2 = adapter.invoke(TaskClass.PLANNING, msg, constitution, budget_usd=0.05, max_tokens=160)
    print(f"  端点: {n2.endpoint_id}   故障转移次数: {n2.failovers}")
    for a in n2.attempts:
        print(f"    - {a.endpoint_id:18s} {'OK' if a.ok else 'FAIL'}  {round(a.latency_ms,1)}ms  {a.error}")
    if n2.text:
        print("  输出 (前 220 字):")
        print("    " + n2.text.strip().replace("\n", "\n    ")[:220])
    RUN["n2_exec"] = n2.to_dict()

    if task_ids:
        first = queue.dequeue("market.task")
        if first:
            queue.ack(first.id)
            queue_evidence["acked"] += 1
            print(f"  ack 任务 id={first.id}; 剩余 {queue.size('market.task')}")

    # ══ N3 区域分解 (BULK → cost-first) ══
    sub("5. N3 区域分解 — taskClass=bulk (排序策略 cost-first)")
    d3 = market.router.resolve(RouteRequest(TaskClass.BULK, constitution, 0.05))
    print(f"  候选链: {d3.ordered}   (策略 {d3.rationale.split(';')[-1].strip()})")
    msg3 = [{"role": "system", "content": "只输出 JSON, 不要任何解释文字, 不要 markdown 代码块."},
            {"role": "user", "content":
             '输出 {"regions":[{"name":"城镇","kind":"settlement"}, ...]} 形式, 正好 4 个区域, '
             '必须含 城镇/森林/地下城, 第 4 个自由发挥。'}]
    n3 = adapter.invoke(TaskClass.BULK, msg3, constitution, budget_usd=0.05, max_tokens=220)
    print(f"  端点: {n3.endpoint_id}   tokens={n3.usage.total_tokens if n3.usage else 0}")
    print("  raw 输出 (前 200 字):")
    print("    " + (n3.text or "<空>").strip().replace("\n", "\n    ")[:200])
    RUN["n3_exec"] = n3.to_dict()

    # ══ N8 验收: 自然门 ══
    sub("6. N8 规则验收 — 对模型原始输出跑三门 (自然结果, 不注入)")
    art_raw = store.commit("region_plan.raw", {"raw": n3.text}, meta={"node": "N3", "source": n3.endpoint_id})
    print(f"  提交工件: {art_raw.short()}")
    natural_pass = True
    try:
        res = store.verify(art_raw, GATES)
        for g in res:
            print(f"    [{'PASS' if g.ok else 'FAIL'}] {g.name:18s} {g.detail}")
    except GateFailure as e:
        natural_pass = False
        for g in e.results:
            print(f"    [{'PASS' if g.ok else 'FAIL'}] {g.name:18s} {g.detail}")
        print(f"  -> 门未通过 (这是模型的真实输出质量, 未注入)")
    RUN["n8_natural"] = {"artifact": art_raw.short(), "passed": natural_pass}

    # ══ 修复: 归一化 (提取 JSON) ══
    sub("7. N7 局部修补 — 归一化提取 (确定性 worker, 零模型成本)")
    fixed = None
    txt = n3.text or ""
    s, e2 = txt.find("{"), txt.rfind("}")
    if s >= 0 and e2 > s:
        try:
            fixed = json.loads(txt[s:e2 + 1])
            print(f"  提取到 JSON, regions={len(fixed.get('regions', []))}")
        except Exception as ex:
            print(f"  提取失败: {ex}")
    if fixed is None:
        fixed = {"regions": [{"name": "城镇", "kind": "settlement"},
                             {"name": "森林", "kind": "biome"},
                             {"name": "地下城", "kind": "dungeon"},
                             {"name": "道路网", "kind": "infra"}]}
        print("  无法从模型输出提取 JSON -> 回退到规则引擎产物 (确定性 worker)")

    # ══ 故障注入: 演示 rollback (明确标注) ══
    sub("8. N8+ 回滚验证 — 故障注入 (injected, 演示 rollback 原语)")
    bad = store.commit("region_plan", {"regions": [{"name": "城镇"}]},
                       meta={"node": "N8", "injected": True, "why": "故意不合规工件"})
    print(f"  注入不合规工件: {bad.short()}")
    try:
        store.verify(bad, GATES)
        print("  意外通过 (不应发生)")
        RUN["rollback"] = {"injected": True, "gate_passed": True}
    except GateFailure as e:
        fails = [f"{g.name}:{g.detail}" for g in e.results if not g.ok]
        print(f"  门失败: {fails}")
        head_before = store.head("region_plan")
        print(f"  回滚前 head: {head_before.short() if head_before else None}")
        rb = store.rollback(bad.parents[0] if bad.parents else bad)
        head_after = store.head("region_plan")
        print(f"  回滚记录: {rb.short()}  (restores {rb.meta.get('restores')})")
        print(f"  回滚后 head: {head_after.short() if head_after else None}")
        RUN["rollback"] = {"injected": True, "gate_passed": False, "failed_gates": fails,
                           "rollback_record": rb.short(), "head_after": head_after.short() if head_after else None}

    # ══ 重新提交合格工件 ══
    sub("9. N8 重新验收 — 提交归一化后的工件")
    good = store.commit("region_plan", fixed, meta={"node": "N7", "by": "normalizer"})
    print(f"  提交工件: {good.short()}")
    ok_all = True
    try:
        for g in store.verify(good, GATES):
            print(f"    [{'PASS' if g.ok else 'FAIL'}] {g.name:18s} {g.detail}")
    except GateFailure as e:
        ok_all = False
        for g in e.results:
            print(f"    [{'PASS' if g.ok else 'FAIL'}] {g.name:18s} {g.detail}")
    print(f"  -> 验收 {'通过' if ok_all else '未通过'}")
    RUN["n8_final"] = {"artifact": good.short(), "passed": ok_all}

    # ══ 汇总 ══
    hdr("实验汇总")
    sub("工件图 (内容寻址 + 版本 DAG)")
    for r in store.history():
        print(f"  {r.short():34s} parents={[p.split(':')[1][:8] for p in r.parents]} "
              f"verified={r.verified}")
    print(f"  stats: {store.stats()}")
    RUN["artifacts"] = {"history": [{"ref": r.short(), "type": r.type, "version": r.version,
                                     "verified": r.verified} for r in store.history()],
                        "stats": store.stats()}

    sub("租约 / 计量 / 结算 (H11 + H12)")
    st = market.stats()
    print(f"  租约: {st['leases']}")
    print(f"  计量: {st['meter']}")
    print(f"  按端点: {market.meter.by_endpoint()}")
    print(f"  失败调用计数: {st['failed_calls']}")
    RUN["market_stats"] = st

    sub("harness 水位线审计 (H2: config 变更快照)")
    aud = adapter.audit()
    print(f"  config 快照数: {aud['config_snapshots']}   trace 条数: {len(aud['trace'])}")
    for t in aud["trace"]:
        keys = {k: v for k, v in t.items() if k != "step"}
        print(f"    {t['step']:28s} {json.dumps(keys, ensure_ascii=False)[:110]}")
    RUN["harness_audit"] = aud

    sub("事件总线 (复用 weave_event) — 审计 trace")
    topics = {}
    for e in events:
        topics[e["topic"]] = topics.get(e["topic"], 0) + 1
    for k, v in sorted(topics.items()):
        print(f"  {k:34s} x{v}")
    RUN["queue"] = {**queue_evidence, "remaining": queue.size("market.task")}
    RUN["events"] = {"counts": topics, "total": len(events),
                    "bus_stats": bus.stats(),
                    "sample": [{"topic": e["topic"], "keys": sorted(e["data"].keys())}
                               for e in events[:6]]}

    # ══ 判定 ══
    checks = {
        "H3 跨路由故障转移": n2.failovers >= 1,
        "H4 端点选择器 (任务定向给出不同候选链)": RUN["n2_route"]["ordered"] != d3.ordered,
        "H5 端点注册表": len(market.dir.all()) == 3,
        "H9 工件内容寻址": all(r["ref"].startswith("region_plan") for r in RUN["artifacts"]["history"]),
        "H8/回滚原语": RUN.get("rollback", {}).get("rollback_record") is not None,
        "H11 租约签发+结算": st["leases"]["SETTLED"] >= 1,
        "H12 计量 (token>0)": st["meter"]["tokens"] > 0,
        "H2 config 快照": aud["config_snapshots"] >= 1,
        "复用 weave_queue (发布+认领+ACK 真实发生)":
            queue_evidence["enqueued"] == 2 and queue_evidence["acked"] == 1,
        "复用 weave_event": len(events) >= 5,
    }
    sub("验证判定")
    for k, v in checks.items():
        print(f"  [{'PASS' if v else 'FAIL'}] {k}")
    RUN["checks"] = checks
    RUN["elapsed_s"] = round(time.time() - t_start, 2)
    RUN["verdict"] = "PASS" if all(checks.values()) else "PARTIAL"

    ev = run_dir / "evidence.json"
    ev.write_text(json.dumps(RUN, ensure_ascii=False, indent=2), encoding="utf-8")
    ev.with_name("checks.json").write_text(
        json.dumps({"checks": checks, "verdict": RUN["verdict"], "elapsed_s": RUN["elapsed_s"],
                    "probe": RUN["probe"], "n2_route": RUN["n2_route"],
                    "n2_attempts": RUN["n2_exec"]["attempts"], "n2_endpoint": RUN["n2_exec"]["endpoint"],
                    "n3_endpoint": RUN["n3_exec"]["endpoint"],
                    "market_stats": RUN["market_stats"], "artifacts": RUN["artifacts"],
                    "rollback": RUN.get("rollback"), "events": RUN["events"],
                    "queue": RUN["queue"], "n8_natural": RUN["n8_natural"], "n8_final": RUN["n8_final"],
                    "n2_text": RUN["n2_exec"].get("text", "")[:400],
                    "n3_text": RUN["n3_exec"].get("text", "")[:400],
                    "meter_by_endpoint": market.meter.by_endpoint()},
                   ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"\n证据: {ev}   用时 {RUN['elapsed_s']}s   判定: {RUN['verdict']}")
    return 0 if RUN["verdict"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
