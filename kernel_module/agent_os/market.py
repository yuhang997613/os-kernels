#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_os.market — Agent 市场 / 算力市场 (跨多 API 调用的实现)

组成: 端点目录 + 选择器 + 报价 + 租约 + 计量 + 结算 + 跨路由故障转移
复用: weave_queue.WeaveQueue (任务队列 / 死信) · weave_event.EventBus (审计事件)
"""
from __future__ import annotations

import json
import os
import time
import urllib.request
import uuid
from dataclasses import dataclass, field, asdict
from typing import Callable, Dict, List, Optional, Sequence, Tuple

from .taxonomy import (Constraints, EndpointDescriptor, Protocol, RouteRequest,
                       TaskClass, passes, rank_key, ROUTE_TABLE)


# ══════════════════════════════════════════════════════════════════
# 端点目录 (H5: named-provider 注册表 → 市场目录)
# ══════════════════════════════════════════════════════════════════

@dataclass
class ProbeResult:
    endpoint_id: str
    ok: bool
    latency_ms: float
    detail: str = ""
    models: Tuple[str, ...] = ()


class EndpointDirectory:
    def __init__(self) -> None:
        self._eps: Dict[str, EndpointDescriptor] = {}
        self._probe: Dict[str, ProbeResult] = {}

    def register(self, desc: EndpointDescriptor) -> EndpointDescriptor:
        self._eps[desc.id] = desc
        return desc

    def get(self, eid: str) -> EndpointDescriptor:
        return self._eps[eid]

    def all(self) -> List[EndpointDescriptor]:
        return list(self._eps.values())

    def discover(self, task_class: TaskClass) -> List[EndpointDescriptor]:
        """任务定向 → 候选端点集"""
        return [e for e in self._eps.values() if task_class in e.task_class]

    def probe(self, eid: str, timeout: float = 2.5) -> ProbeResult:
        """真实探测端点健康 (不猜)."""
        d = self._eps[eid]
        if d.protocol == Protocol.DETERMINISTIC:
            res = ProbeResult(eid, True, 0.1, "deterministic (no network)", ())
            self._probe[eid] = res
            return res
        url = d.base_url.rstrip("/") + ("/v1/models" if d.protocol == Protocol.OPENAI else "/api/tags")
        t0 = time.perf_counter()
        try:
            with urllib.request.urlopen(url, timeout=timeout) as r:
                body = json.loads(r.read().decode("utf-8", "replace"))
            ms = (time.perf_counter() - t0) * 1000
            if d.protocol == Protocol.OPENAI:
                models = tuple(m.get("id", "?") for m in body.get("data", []))
            else:
                models = tuple(m.get("name", "?") for m in body.get("models", []))
            res = ProbeResult(eid, True, ms, "reachable", models)
        except Exception as e:
            ms = (time.perf_counter() - t0) * 1000
            res = ProbeResult(eid, False, ms, f"{type(e).__name__}: {str(e)[:60]}")
        self._probe[eid] = res
        return res

    def probe_all(self, timeout: float = 2.5) -> List[ProbeResult]:
        return [self.probe(e.id, timeout) for e in self._eps.values()]

    def health(self, eid: str) -> Optional[ProbeResult]:
        return self._probe.get(eid)


# ══════════════════════════════════════════════════════════════════
# 选择器 (H4: 把 dsh-web 的「注册序无关选择」泛化为端点选择器)
# ══════════════════════════════════════════════════════════════════

@dataclass
class RouteDecision:
    task_class: TaskClass
    ordered: List[str]                      # 候选端点 id, 已排序
    rejected: List[Tuple[str, str]]         # (endpoint_id, 原因)
    rationale: str
    table: Dict[str, str] = field(default_factory=dict)

    def to_dict(self) -> Dict:
        return {"task_class": self.task_class.value, "ordered": self.ordered,
                "rejected": self.rejected, "rationale": self.rationale,
                "route_table": self.table}


class Router:
    """约束过滤 → 排序 → 候选链. 合规定向一票否决."""

    def __init__(self, directory: EndpointDirectory) -> None:
        self.dir = directory

    def resolve(self, req: RouteRequest) -> RouteDecision:
        cands = self.dir.discover(req.task_class)
        ok, bad = [], []
        for e in cands:
            good, why = passes(e, req.constraints)
            (ok if good else bad).append(e if good else (e.id, why))
        ok.sort(key=lambda e: rank_key(e, req))

        # 预算过滤: 买得起才进候选 (按 1k out tokens 粗估)
        if req.budget_usd is not None:
            affordable = [e for e in ok if e.economics.usd_per_1k_out <= req.budget_usd]
            for e in ok:
                if e not in affordable:
                    bad.append((e.id, f"预算: 单价 {e.economics.usd_per_1k_out}/1k > {req.budget_usd}"))
            ok = affordable

        tbl = ROUTE_TABLE.get(req.task_class.value, {})
        why = (f"候选 {len(ok)}/{len(cands)}; 定向={tbl.get('orientation','-')}; "
               f"排序=本地优先→成本→延迟→质量")
        return RouteDecision(req.task_class, [e.id for e in ok], bad, why, tbl)


# ══════════════════════════════════════════════════════════════════
# 租约 (H11: 复用 dsh-goal 的生命周期语义)
# ══════════════════════════════════════════════════════════════════

@dataclass
class Lease:
    lease_id: str
    endpoint_id: str
    task_class: str
    budget_usd: float
    permissions: Tuple[str, ...]
    issued_ns: int
    ttl_s: float
    state: str = "ACTIVE"          # ACTIVE | SETTLED | ROLLED_BACK | EXPIRED

    def expired(self, now_ns: Optional[int] = None) -> bool:
        now = now_ns or time.time_ns()
        return (now - self.issued_ns) / 1e9 > self.ttl_s


class LeaseManager:
    def __init__(self) -> None:
        self._leases: Dict[str, Lease] = {}

    def issue(self, endpoint_id: str, task_class: str, budget_usd: float = 1.0,
              permissions: Sequence[str] = ("model:call",), ttl_s: float = 300.0) -> Lease:
        lease = Lease(f"lease-{uuid.uuid4().hex[:10]}", endpoint_id, task_class,
                      budget_usd, tuple(permissions), time.time_ns(), ttl_s)
        self._leases[lease.lease_id] = lease
        return lease

    def settle(self, lease: Lease, outcome: str) -> Lease:
        lease.state = {"accept": "SETTLED", "rollback": "ROLLED_BACK"}.get(outcome, "ROLLED_BACK")
        return lease

    def get(self, lid: str) -> Lease:
        return self._leases[lid]

    def all(self) -> List[Lease]:
        return list(self._leases.values())


# ══════════════════════════════════════════════════════════════════
# 计量 (H12: 复用 dsh-compaction 的 token 计量 → 预算账本)
# ══════════════════════════════════════════════════════════════════

@dataclass
class Usage:
    lease_id: str
    endpoint_id: str
    prompt_tokens: int = 0
    completion_tokens: int = 0
    latency_ms: float = 0.0
    cost_usd: float = 0.0

    @property
    def total_tokens(self) -> int:
        return self.prompt_tokens + self.completion_tokens


class Meter:
    def __init__(self) -> None:
        self.records: List[Usage] = []

    def record(self, lease: Lease, desc: EndpointDescriptor, prompt_tokens: int,
               completion_tokens: int, latency_ms: float) -> Usage:
        cost = (prompt_tokens / 1000.0) * desc.economics.usd_per_1k_in + \
               (completion_tokens / 1000.0) * desc.economics.usd_per_1k_out
        u = Usage(lease.lease_id, lease.endpoint_id, prompt_tokens, completion_tokens,
                  latency_ms, round(cost, 8))
        self.records.append(u)
        return u

    def totals(self) -> Dict:
        return {"calls": len(self.records),
                "prompt_tokens": sum(r.prompt_tokens for r in self.records),
                "completion_tokens": sum(r.completion_tokens for r in self.records),
                "tokens": sum(r.total_tokens for r in self.records),
                "cost_usd": round(sum(r.cost_usd for r in self.records), 8),
                "latency_ms_avg": round(sum(r.latency_ms for r in self.records) / len(self.records), 1)
                                  if self.records else 0.0}

    def by_endpoint(self) -> Dict[str, Dict]:
        out: Dict[str, Dict] = {}
        for r in self.records:
            d = out.setdefault(r.endpoint_id, {"calls": 0, "tokens": 0, "cost_usd": 0.0})
            d["calls"] += 1; d["tokens"] += r.total_tokens; d["cost_usd"] = round(d["cost_usd"] + r.cost_usd, 8)
        return out


# ══════════════════════════════════════════════════════════════════
# 市场门面
# ══════════════════════════════════════════════════════════════════

@dataclass
class Attempt:
    endpoint_id: str
    lease_id: str
    ok: bool
    error: str = ""
    latency_ms: float = 0.0
    usage: Optional[Usage] = None


@dataclass
class Execution:
    task_class: TaskClass
    decision: RouteDecision
    endpoint_id: Optional[str]
    text: str
    attempts: List[Attempt]
    failovers: int
    usage: Optional[Usage]

    def to_dict(self) -> Dict:
        return {"task_class": self.task_class.value, "endpoint": self.endpoint_id,
                "failovers": self.failovers, "text": self.text,
                "attempts": [{"endpoint": a.endpoint_id, "ok": a.ok, "error": a.error,
                              "latency_ms": round(a.latency_ms, 1)} for a in self.attempts],
                "usage": asdict(self.usage) if self.usage else None,
                "decision": self.decision.to_dict()}


class Market:
    """端点目录 + 选择器 + 租约 + 计量, 带跨路由故障转移 (H3)."""

    def __init__(self, directory: Optional[EndpointDirectory] = None,
                 queue=None, bus=None) -> None:
        self.dir = directory or EndpointDirectory()
        self.router = Router(self.dir)
        self.leases = LeaseManager()
        self.meter = Meter()
        self.queue = queue
        self.bus = bus
        self._failed: Dict[str, int] = {}

    # ── 事件 (复用现有 EventBus) ──
    def _emit(self, topic: str, data: Dict) -> None:
        if self.bus is not None:
            try:
                self.bus.publish(topic, data)
            except Exception:
                pass

    def register(self, desc: EndpointDescriptor) -> EndpointDescriptor:
        self.dir.register(desc)
        self._emit("market.endpoint.registered",
                   {"endpoint": desc.id, "provider": desc.provider,
                    "routes": desc.routes(), "tier": desc.economics.tier})
        return desc

    def execute(self, req: RouteRequest, call_fn: Callable[[EndpointDescriptor, Lease], Dict],
                max_failover: int = 3) -> Execution:
        """按候选链执行; 单个端点失败即故障转移到下一个 (H3)."""
        decision = self.router.resolve(req)
        self._emit("market.route.resolved", decision.to_dict())

        attempts: List[Attempt] = []
        for i, eid in enumerate(decision.ordered[:max_failover]):
            desc = self.dir.get(eid)
            lease = self.leases.issue(eid, req.task_class.value,
                                      budget_usd=req.budget_usd or 1.0)
            self._emit("market.lease.issued", {"lease": lease.lease_id, "endpoint": eid,
                                               "task_class": req.task_class.value})
            t0 = time.perf_counter()
            try:
                out = call_fn(desc, lease)
                latency = (time.perf_counter() - t0) * 1000
                usage = self.meter.record(lease, desc,
                                          out.get("prompt_tokens", 0), out.get("completion_tokens", 0),
                                          out.get("latency_ms", latency))
                self.leases.settle(lease, "accept")
                attempts.append(Attempt(eid, lease.lease_id, True, usage=usage, latency_ms=latency))
                self._emit("market.lease.settled", {"lease": lease.lease_id, "outcome": "accept",
                                                    "tokens": usage.total_tokens, "cost_usd": usage.cost_usd})
                return Execution(req.task_class, decision, eid, out.get("text", ""),
                                 attempts, len(attempts) - 1, usage)
            except Exception as e:
                latency = (time.perf_counter() - t0) * 1000
                err = f"{type(e).__name__}: {str(e)[:90]}"
                self.leases.settle(lease, "rollback")
                self._failed[eid] = self._failed.get(eid, 0) + 1
                attempts.append(Attempt(eid, lease.lease_id, False, err, latency))
                self._emit("market.lease.settled", {"lease": lease.lease_id, "outcome": "rollback",
                                                    "endpoint": eid, "error": err})

        self._emit("market.execute.failed", {"task_class": req.task_class.value,
                                             "tried": [a.endpoint_id for a in attempts]})
        return Execution(req.task_class, decision, None, "", attempts, len(attempts), None)

    def stats(self) -> Dict:
        return {"endpoints": len(self.dir.all()),
                "health": {e.id: (self.dir.health(e.id).ok if self.dir.health(e.id) else None)
                           for e in self.dir.all()},
                "leases": {s: sum(1 for l in self.leases.all() if l.state == s)
                           for s in ("ACTIVE", "SETTLED", "ROLLED_BACK")},
                "meter": self.meter.totals(),
                "failed_calls": dict(self._failed),
                "queue_size": (self.queue.size() if self.queue is not None else None)}
