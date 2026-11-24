#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_os.harness — harness 流程适配

对应 DSH 的两个 waterfall 挂载点:
  system-prompt/assemble  → on_system_prompt_assemble
  agent/request           → on_agent_request
不改 agent-loop, 只加挂载点 (这是 installModelSelection 现在挂的位置).
"""
from __future__ import annotations

import json
import os
import time
import urllib.error
import urllib.request
from dataclasses import dataclass, field, asdict
from typing import Callable, Dict, List, Optional, Sequence

from .market import Execution, Market
from .taxonomy import (Constraints, EndpointDescriptor, Protocol, RouteRequest,
                       TaskClass)


# ══════════════════════════════════════════════════════════════════
# 选型与调用配置 (扩展 DSH 的 ModelSelection / LlmCallConfig)
# ══════════════════════════════════════════════════════════════════

@dataclass
class ModelSelection:
    """DSH 原型的超集: provider + model + effort 之外, 加任务定向与预算."""
    provider: Optional[str] = None
    model: Optional[str] = None
    reasoning_effort: Optional[str] = None
    # ── 扩展 ──
    endpoint_id: Optional[str] = None
    task_class: Optional[TaskClass] = None
    budget_usd: Optional[float] = None
    constraints: Constraints = field(default_factory=Constraints)


@dataclass
class CallConfig:
    """镜像 DSH LlmCallConfig 的字段, 再加成本/配额/合规字段 (H2)."""
    provider: str = ""
    model: str = ""
    reasoning_effort: Optional[str] = None
    temperature: Optional[float] = None
    max_tokens: Optional[int] = None
    stop: Optional[List[str]] = None
    # ── 扩展 ──
    endpoint_id: str = ""
    task_class: str = ""
    lease_id: str = ""
    budget_usd: float = 0.0
    compliance_local: bool = True

    def to_dict(self) -> Dict:
        return asdict(self)


@dataclass
class TraceEntry:
    step: str
    detail: Dict


# ══════════════════════════════════════════════════════════════════
# harness 适配器
# ══════════════════════════════════════════════════════════════════

class HarnessAdapter:
    """把市场选择接到 loop 的两个水位线上, 并执行真实 HTTP 调用."""

    def __init__(self, market: Market, local_workers: Optional[Dict[str, Callable]] = None) -> None:
        self.market = market
        #: 确定性 worker (无模型的本地执行体) — 由 endpoint_id 索引
        self.local_workers: Dict[str, Callable] = dict(local_workers or {})
        self.trace: List[TraceEntry] = []
        self._assembled: Optional[ModelSelection] = None
        self._last_config: Optional[CallConfig] = None
        self.config_snapshots: List[Dict] = []      # H2: 变更快照 = 审计账本

    # ── waterfall 1: system-prompt/assemble ──
    def on_system_prompt_assemble(self, prompt: str, selection: ModelSelection) -> str:
        """选择在当前 step 进入 prompt 组装时被快照 (与 DSH 语义一致)."""
        self._assembled = selection
        self.trace.append(TraceEntry("system-prompt/assemble",
                                     {"task_class": selection.task_class.value if selection.task_class else None,
                                      "endpoint": selection.endpoint_id, "prompt_len": len(prompt)}))
        return prompt

    # ── waterfall 2: agent/request ──
    def on_agent_request(self, resolved: CallConfig, selection: ModelSelection) -> CallConfig:
        """把选择写到已解析的 config 上; 变更记快照, 不允许静默漂移."""
        if selection.endpoint_id:
            desc = self.market.dir.get(selection.endpoint_id)
            resolved.provider = desc.provider
            resolved.model = resolved.model or desc.model
            resolved.endpoint_id = desc.id
            resolved.compliance_local = desc.compliance.local
        if selection.task_class:
            resolved.task_class = selection.task_class.value
        if selection.budget_usd is not None:
            resolved.budget_usd = selection.budget_usd
        if selection.reasoning_effort is not None:
            resolved.reasoning_effort = selection.reasoning_effort
        elif resolved.reasoning_effort is not None:
            resolved.reasoning_effort = None      # 清掉继承的 effort, 恢复端点默认

        snap = resolved.to_dict()
        if self._last_config != snap:
            self.config_snapshots.append({"ts_ns": time.time_ns(), "config": snap})
            self.trace.append(TraceEntry("agent/request.changed", snap))
            self._last_config = snap
        return resolved

    # ── 真实调用 (两种协议) ──
    @staticmethod
    def _call_openai(desc: EndpointDescriptor, model: str, messages: List[Dict],
                     temperature: float, max_tokens: int, timeout: float) -> Dict:
        body = json.dumps({"model": model, "messages": messages, "stream": False,
                           "temperature": temperature, "max_tokens": max_tokens}).encode()
        req = urllib.request.Request(desc.base_url.rstrip("/") + "/v1/chat/completions",
                                     data=body, headers={"Content-Type": "application/json"})
        if desc.auth_env and os.environ.get(desc.auth_env):
            req.add_header("Authorization", "Bearer " + os.environ[desc.auth_env])
        with urllib.request.urlopen(req, timeout=timeout) as r:
            data = json.loads(r.read().decode("utf-8", "replace"))
        u = data.get("usage", {})
        return {"text": data["choices"][0]["message"]["content"],
                "prompt_tokens": u.get("prompt_tokens", 0),
                "completion_tokens": u.get("completion_tokens", 0),
                "model": data.get("model", model)}

    @staticmethod
    def _call_ollama(desc: EndpointDescriptor, model: str, messages: List[Dict],
                     temperature: float, max_tokens: int, timeout: float) -> Dict:
        body = json.dumps({"model": model, "messages": messages, "stream": False,
                           "options": {"temperature": temperature, "num_predict": max_tokens}}).encode()
        req = urllib.request.Request(desc.base_url.rstrip("/") + "/api/chat", data=body,
                                     headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=timeout) as r:
            data = json.loads(r.read().decode("utf-8", "replace"))
        return {"text": data.get("message", {}).get("content", ""),
                "prompt_tokens": data.get("prompt_eval_count", 0),
                "completion_tokens": data.get("eval_count", 0),
                "model": data.get("model", model)}

    def _pick_model(self, desc: EndpointDescriptor) -> str:
        """端点探测得到的真实模型清单优先 (端点目录来自探测, 不来自猜测)."""
        h = self.market.dir.health(desc.id)
        if h and h.ok and h.models:
            for m in h.models:
                if desc.model and desc.model.split(":")[0] in m:
                    return m
            if desc.model in h.models:
                return desc.model
            return h.models[0]
        return desc.model

    def make_call_fn(self, messages: List[Dict], temperature: float = 0.2,
                     max_tokens: int = 256, timeout: float = 120.0):
        """产出一个符合 Market.execute 契约的 call_fn (带真实计量)."""
        def call(desc: EndpointDescriptor, lease) -> Dict:
            model = self._pick_model(desc)
            t0 = time.perf_counter()
            if desc.protocol == Protocol.OPENAI:
                out = self._call_openai(desc, model, messages, temperature, max_tokens, timeout)
            elif desc.protocol == Protocol.OLLAMA:
                out = self._call_ollama(desc, model, messages, temperature, max_tokens, timeout)
            elif desc.protocol == Protocol.DETERMINISTIC:
                fn = self.local_workers.get(desc.id)
                if fn is None:
                    raise RuntimeError(f"确定性端点 {desc.id} 未注册 worker")
                out = dict(fn(desc, lease, messages) or {})
                out.setdefault("text", "")
            else:
                raise RuntimeError(f"协议 {desc.protocol} 不支持模型调用")
            out["latency_ms"] = (time.perf_counter() - t0) * 1000
            out["model_used"] = out.pop("model", model)
            self.trace.append(TraceEntry("model.call",
                                         {"endpoint": desc.id, "model": out["model_used"],
                                          "tokens": out["prompt_tokens"] + out["completion_tokens"],
                                          "latency_ms": round(out["latency_ms"], 1)}))
            return out
        return call

    # ── 一次完整的 route→lease→call→meter→settle ──
    def invoke(self, task_class: TaskClass, messages: List[Dict],
               constraints: Optional[Constraints] = None, budget_usd: Optional[float] = 1.0,
               temperature: float = 0.2, max_tokens: int = 256) -> Execution:
        sel = ModelSelection(task_class=task_class, budget_usd=budget_usd,
                             constraints=constraints or Constraints())
        self.on_system_prompt_assemble(messages[0].get("content", "") if messages else "", sel)

        # 先解析决定哪个端点, 再把它写进 config (复刻 DSH 的两段水位线)
        decision = self.market.router.resolve(
            RouteRequest(task_class, sel.constraints, budget_usd))
        sel.endpoint_id = decision.ordered[0] if decision.ordered else None
        cfg = CallConfig(model="", temperature=temperature, max_tokens=max_tokens)
        self.on_agent_request(cfg, sel)

        return self.market.execute(RouteRequest(task_class, sel.constraints, budget_usd),
                                   self.make_call_fn(messages, temperature, max_tokens))

    def audit(self) -> Dict:
        return {"config_snapshots": len(self.config_snapshots),
                "snapshots": self.config_snapshots,
                "trace": [{"step": t.step, **t.detail} for t in self.trace]}
