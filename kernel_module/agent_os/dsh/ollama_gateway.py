#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_os/dsh/ollama_gateway.py — 本地端点网关 (统一网端的最小实现)

两个作用:
  1. 取证: 记录 DSH 真实发出的请求体 (证明请求确实经过我们的路由)
  2. 归一化: --strip-tools 剥掉 tools 字段, 让不支持工具调用的本地模型
     (llama3:8b) 也能被 DSH 的 agent 循环驱动

这正是 L2 统一网端存在的理由: 吸收厂商之间的能力差异, 而不是要求每个
调用方自己适配.

用法:
    python agent_os/dsh/ollama_gateway.py --port 11500 --strip-tools [--log FILE]
"""
from __future__ import annotations

import argparse
import http.client
import json
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

UPSTREAM_HOST = "127.0.0.1"
UPSTREAM_PORT = 11434
LOG_PATH = None
STRIP_TOOLS = False
STATS = {"requests": 0, "stripped": 0, "errors": 0}


def log_entry(entry: dict) -> None:
    if LOG_PATH is None:
        return
    with open(LOG_PATH, "a", encoding="utf-8") as f:
        f.write(json.dumps(entry, ensure_ascii=False) + "\n")


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        return

    def _relay(self, method: str) -> None:
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length else b""
        STATS["requests"] += 1

        if body and STRIP_TOOLS:
            try:
                data = json.loads(body.decode("utf-8"))
                if data.pop("tools", None) is not None:
                    STATS["stripped"] += 1
                data.pop("tool_choice", None)
                body = json.dumps(data).encode("utf-8")
            except Exception:
                pass
            log_entry({"ts": time.time(), "path": self.path, "stage": "stripped",
                       "tools_present": STATS["stripped"] > 0})

        headers = {k: v for k, v in self.headers.items()
                   if k.lower() not in ("host", "content-length", "connection", "accept-encoding")}
        headers["Content-Length"] = str(len(body))

        try:
            conn = http.client.HTTPConnection(UPSTREAM_HOST, UPSTREAM_PORT, timeout=600)
            conn.request(method, self.path, body=body, headers=headers)
            resp = conn.getresponse()
        except Exception as e:
            STATS["errors"] += 1
            log_entry({"ts": time.time(), "path": self.path, "error": f"{type(e).__name__}: {e}"})
            self.send_response(502)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        try:
            req_summary = {}
            if body:
                try:
                    d = json.loads(body.decode("utf-8"))
                    req_summary = {"model": d.get("model"), "stream": d.get("stream"),
                                   "messages": len(d.get("messages", [])),
                                   "tools_stripped": STRIP_TOOLS and "tools" not in d}
                except Exception:
                    pass
            log_entry({"ts": time.time(), "method": method, "path": self.path,
                       "status": resp.status, **req_summary})
        except Exception:
            pass

        self.send_response(resp.status)
        passthru = ("Content-Type", "Cache-Control", "X-Request-Id")
        for h in passthru:
            v = resp.getheader(h)
            if v:
                self.send_header(h, v)
        streaming = "text/event-stream" in (resp.getheader("Content-Type") or "")
        if streaming:
            self.send_header("Connection", "close")
            self.end_headers()
            try:
                while True:
                    chunk = resp.read(1)
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                    self.wfile.flush()
            except Exception:
                pass
            self.close_connection = True
        else:
            payload = resp.read()
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
        conn.close()

    def do_GET(self):
        self._relay("GET")

    def do_POST(self):
        self._relay("POST")


def main() -> int:
    global LOG_PATH, STRIP_TOOLS
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=11500)
    ap.add_argument("--strip-tools", action="store_true")
    ap.add_argument("--log", default=None)
    a = ap.parse_args()
    LOG_PATH, STRIP_TOOLS = a.log, a.strip_tools

    srv = ThreadingHTTPServer(("127.0.0.1", a.port), Handler)
    print(f"[gateway] 127.0.0.1:{a.port} -> {UPSTREAM_HOST}:{UPSTREAM_PORT}  "
          f"strip_tools={STRIP_TOOLS}  log={LOG_PATH}", flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        print(f"[gateway] stats={STATS}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
