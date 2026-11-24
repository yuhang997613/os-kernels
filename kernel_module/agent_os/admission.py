#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_os.admission — 端点准入验收 (H10)

端点进入市场前必须过: 可达性 → 契约测试 → 声明一致性.
FaultyEndpoint 是一个刻意损坏的 OpenAI 兼容端点, 用来证明准入器真的会拒绝
(对应 DSH 的 dsh-llm-mock-server 故障注入思路).
"""
from __future__ import annotations

import json
import threading
import time
import urllib.request
from dataclasses import dataclass, field
from http.server import BaseHTTPRequestHandler, HTTPServer
from typing import Dict, List, Optional, Tuple

from .taxonomy import EndpointDescriptor, Protocol


# ══════════════════════════════════════════════════════════════════
# 故障注入端点 (证明准入器有效)
# ══════════════════════════════════════════════════════════════════

class _BadHandler(BaseHTTPRequestHandler):
    def log_message(self, *a):        # 静音
        return

    def do_GET(self):
        if self.path.endswith("/v1/models"):
            body = json.dumps({"data": [{"id": "fault-injected-model"}]}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_response(404); self.end_headers()

    def do_POST(self):
        # 契约破坏: 200 但响应体缺 choices
        body = json.dumps({"error": "malformed", "note": "no choices field"}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class FaultyEndpoint:
    """一个可达但契约损坏的端点 — 用来验证准入器不是只看端口开不开."""

    def __init__(self, port: int = 0) -> None:
        self.httpd = HTTPServer(("127.0.0.1", port), _BadHandler)
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    @property
    def base_url(self) -> str:
        return f"http://127.0.0.1:{self.port}"

    def stop(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()


# ══════════════════════════════════════════════════════════════════
# 准入报告
# ══════════════════════════════════════════════════════════════════

@dataclass
class AdmissionReport:
    endpoint_id: str
    reachable: bool
    contract_ok: bool
    admitted: bool
    latency_ms: float = 0.0
    complaints: List[str] = field(default_factory=list)
    observed_model: str = ""

    def to_dict(self) -> Dict:
        return {"endpoint": self.endpoint_id, "reachable": self.reachable,
                "contract_ok": self.contract_ok, "admitted": self.admitted,
                "latency_ms": round(self.latency_ms, 1),
                "complaints": self.complaints, "observed_model": self.observed_model}


class Admitter:
    """端点准入: 不只看端口, 看契约."""

    def __init__(self, timeout: float = 15.0) -> None:
        self.timeout = timeout

    # ── 可达性 ──
    def reach(self, desc: EndpointDescriptor) -> Tuple[bool, List[str], List[str]]:
        if desc.protocol == Protocol.DETERMINISTIC:
            return True, [], []          # 确定性端点是本地执行体, 无网络面, 不算投诉
        url = desc.base_url.rstrip("/") + ("/v1/models" if desc.protocol == Protocol.OPENAI else "/api/tags")
        try:
            with urllib.request.urlopen(url, timeout=4) as r:
                body = json.loads(r.read().decode("utf-8", "replace"))
            models = ([m.get("id", "") for m in body.get("data", [])]
                      if desc.protocol == Protocol.OPENAI
                      else [m.get("name", "") for m in body.get("models", [])])
            return True, [], [m for m in models if m]
        except Exception as e:
            return False, [f"不可达: {type(e).__name__}: {str(e)[:50]}"], []

    # ── 契约测试 (真实最小调用) ──
    def contract(self, desc: EndpointDescriptor, model: str) -> Tuple[bool, List[str], str]:
        if desc.protocol == Protocol.DETERMINISTIC:
            return True, [], "n/a"
        errors: List[str] = []
        if desc.protocol == Protocol.OPENAI:
            url = desc.base_url.rstrip("/") + "/v1/chat/completions"
            payload = {"model": model, "messages": [{"role": "user", "content": "ping"}],
                       "max_tokens": 4, "stream": False}
        else:
            url = desc.base_url.rstrip("/") + "/api/chat"
            payload = {"model": model, "messages": [{"role": "user", "content": "ping"}],
                       "stream": False, "options": {"num_predict": 4}}
        try:
            req = urllib.request.Request(url, data=json.dumps(payload).encode(),
                                         headers={"Content-Type": "application/json"})
            with urllib.request.urlopen(req, timeout=self.timeout) as r:
                body = json.loads(r.read().decode("utf-8", "replace"))
        except Exception as e:
            return False, [f"契约调用失败: {type(e).__name__}: {str(e)[:50]}"], ""

        observed = ""
        if desc.protocol == Protocol.OPENAI:
            ch = body.get("choices")
            if not isinstance(ch, list) or not ch:
                errors.append("契约: 响应缺 choices 数组")
            elif not isinstance(ch[0].get("message", {}).get("content"), str):
                errors.append("契约: choices[0].message.content 非字符串")
            if not isinstance(body.get("usage"), dict):
                errors.append("契约: 缺 usage (无法计量 → 无法结算)")
            observed = body.get("model", "")
        else:
            if not isinstance(body.get("message", {}).get("content"), str):
                errors.append("契约: 响应缺 message.content")
            if "eval_count" not in body:
                errors.append("契约: 缺 eval_count (无法计量)")
            observed = body.get("model", "")
        return (not errors), errors, observed

    # ── 声明一致性 ──
    def declared(self, desc: EndpointDescriptor, observed: str, available: List[str]) -> List[str]:
        out: List[str] = []
        if available and desc.model and not any(desc.model.split(":")[0] in m for m in available):
            out.append(f"声明不一致: 配置模型 {desc.model!r} 不在端点清单 {available[:3]}")
        return out

    def admit(self, desc: EndpointDescriptor) -> AdmissionReport:
        t0 = time.perf_counter()
        ok, errs, avail = self.reach(desc)
        if not ok:
            return AdmissionReport(desc.id, False, False, False,
                                   (time.perf_counter() - t0) * 1000, errs)
        model = desc.model
        if avail:
            model = next((m for m in avail if desc.model and desc.model.split(":")[0] in m), avail[0])
        cok, cerrs, observed = self.contract(desc, model)
        complaints = errs + cerrs + self.declared(desc, observed, avail)
        return AdmissionReport(desc.id, True, cok, cok and not complaints,
                               (time.perf_counter() - t0) * 1000, complaints, observed)


class AdmittedDirectory:
    """只装准入通过的端点 — 市场目录的前置闸."""

    def __init__(self, admitter: Optional[Admitter] = None) -> None:
        self.admitter = admitter or Admitter()
        self.reports: List[AdmissionReport] = []

    def screen(self, descs: List[EndpointDescriptor]) -> Tuple[List[EndpointDescriptor], List[AdmissionReport]]:
        good = []
        for d in descs:
            rep = self.admitter.admit(d)
            self.reports.append(rep)
            if rep.admitted:
                good.append(d)
        return good, self.reports
