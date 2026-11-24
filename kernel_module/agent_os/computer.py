#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_os.computer — L1 电脑操作代理 (最高权限层)

原则: **模型输出不可直接执行**. 必须经过验证 → 权限 → 沙箱 → 审批 → 快照 → 审计.
四道闸: 沙箱 · 最小权限 · 审批 · 快照回滚

复用: agent_os.artifacts.ArtifactStore (内容寻址 → 真正的文件快照, 可回滚)
      weave_event.EventBus (审计事件)
诚实: weave_fs.VFS.snapshot() 只存 inode 元数据 (name/type/size/version/mtime), **不存数据块**,
      不可恢复. 因此本模块用内容寻址做真正的快照, 而不是复用 weave_fs.snapshot.
"""
from __future__ import annotations

import json
import os
import subprocess
import time
from dataclasses import dataclass, field, asdict
from enum import Enum
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

from .artifacts import ArtifactRef, ArtifactStore


# ══════════════════════════════════════════════════════════════════
# 动作: 模型唯一被允许提交的东西 (结构化, 非自由文本)
# ══════════════════════════════════════════════════════════════════

class ActionKind(str, Enum):
    FS_READ = "fs.read"
    FS_WRITE = "fs.write"
    FS_DELETE = "fs.delete"
    TERMINAL_EXEC = "terminal.exec"
    BROWSER_NAV = "browser.navigate"
    INPUT_TYPE = "input.type"
    #: v0.7 P11：**窗口掌管**（IDE 布局/面板操作）。它是一类**变更类**动作 ——
    #: 唯一的落盘对象是"布局状态文件"，所以 `Action.target` 应当是**那个文件的路径**，
    #: 让沙箱闸按路径围栏生效；具体的 op/target/args 放在 `payload` 里（JSON）。
    #: 本模块**不认识**任何具体 op —— 执行器由调用方通过 `executors` 注入，
    #: 这样内核不必知道 Nostos 的窗口模型（分层：内核给闸，应用给语义）。
    WINDOW_OP = "window.op"


#: 每种动作需要的最小权限
REQUIRED_PERM: Dict[ActionKind, str] = {
    ActionKind.FS_READ: "fs:read",
    ActionKind.FS_WRITE: "fs:write",
    ActionKind.FS_DELETE: "fs:delete",
    ActionKind.TERMINAL_EXEC: "terminal:exec",
    ActionKind.BROWSER_NAV: "browser:navigate",
    ActionKind.INPUT_TYPE: "input:type",
    ActionKind.WINDOW_OP: "window:op",
}

#: 需要人类审批的动作 (高权限)
#:
#: ⚠️ 这是**按动作种类**的粒度。窗口 op 的破坏性**因 op 而异**
#: （`open`/`focus`/`select`/`theme` 不是破坏性的；`close`/`layout`/`pin` 是），
#: 所以 `WINDOW_OP` 在这里**整体**登记为需审批，而"这一次到底要不要人批"
#: 交给 `ApprovalGate` 的 `auto_approve` **策略钩子**回答 —— 这是它本来的用途
#: （`policy` 决定，而不是调用方绕过）。反过来做（不进这个集合）会让
#: `ApprovalGate.request` 在 policy 之前就以"低权限动作免审批"放行，
#: 那样 `human_decision=False` 会被**静默忽略** —— 正是要避免的那种"闸看起来在、其实不在"。
NEEDS_APPROVAL = {ActionKind.FS_DELETE, ActionKind.TERMINAL_EXEC,
                  ActionKind.BROWSER_NAV, ActionKind.INPUT_TYPE,
                  ActionKind.WINDOW_OP}


@dataclass
class Action:
    kind: ActionKind
    target: str = ""              # 路径 / 命令 / URL
    payload: str = ""             # 写入内容 / 输入文本
    reason: str = ""

    def to_dict(self) -> Dict:
        return {"kind": self.kind.value, "target": self.target,
                "payload_len": len(self.payload), "reason": self.reason}


class ActionParseError(ValueError):
    """模型输出不是合法动作 — 拒绝执行，而不是猜."""


def parse_action(text: str) -> Action:
    """严格解析: 只接受 JSON 对象. 自由文本一律拒绝 (模型输出不可直接执行)."""
    if not isinstance(text, str):
        raise ActionParseError("非字符串输入")
    s, e = text.find("{"), text.rfind("}")
    if s < 0 or e <= s:
        raise ActionParseError("未找到 JSON 对象 — 拒绝从自由文本推断动作")
    try:
        d = json.loads(text[s:e + 1])
    except Exception as ex:
        raise ActionParseError(f"JSON 解析失败: {str(ex)[:60]}")
    if not isinstance(d, dict) or "kind" not in d:
        raise ActionParseError("缺 kind 字段")
    try:
        kind = ActionKind(d["kind"])
    except Exception:
        raise ActionParseError(f"未知动作类型: {d.get('kind')!r}")
    return Action(kind=kind, target=str(d.get("target", "")),
                  payload=str(d.get("payload", "")), reason=str(d.get("reason", "")))


# ══════════════════════════════════════════════════════════════════
# 闸 1: 沙箱 (路径围栏 + 模式)
# ══════════════════════════════════════════════════════════════════

class SandboxMode(str, Enum):
    READ_ONLY = "read-only"           # 禁一切变更
    WORKSPACE_WRITE = "workspace-write"  # 只能写 workspace + temp 根
    FULL = "full"


class SandboxDenied(PermissionError):
    pass


class Sandbox:
    """路径围栏. 对应 DSH 的 dsh-fs-sandbox 语义 (read-only 拒变更 / workspace-write 限定根)."""

    def __init__(self, roots: Sequence[str | Path], mode: SandboxMode = SandboxMode.WORKSPACE_WRITE):
        self.roots = [Path(r).resolve() for r in roots]
        self.mode = mode

    def _inside(self, p: Path) -> bool:
        for r in self.roots:
            try:
                p.relative_to(r)
                return True
            except ValueError:
                continue
        return False

    def check(self, action: Action) -> Tuple[bool, str]:
        if action.kind in (ActionKind.TERMINAL_EXEC, ActionKind.BROWSER_NAV, ActionKind.INPUT_TYPE):
            if self.mode == SandboxMode.READ_ONLY:
                return False, f"沙箱 {self.mode.value}: 禁执行"
            return True, "ok"
        if action.kind == ActionKind.FS_READ:
            return (True, "ok") if self._inside(Path(action.target).resolve()) else \
                   (False, f"沙箱: 读越界 {action.target}")
        # 变更类
        if self.mode == SandboxMode.READ_ONLY:
            return False, f"沙箱 {self.mode.value}: 禁变更"
        if not self._inside(Path(action.target).resolve()):
            return False, f"沙箱: 写越界 {action.target} (根={[str(r) for r in self.roots]})"
        return True, "ok"


# ══════════════════════════════════════════════════════════════════
# 闸 2: 审批 (阻塞式审批对象 + 超时; 差距 A4)
# ══════════════════════════════════════════════════════════════════

@dataclass
class ApprovalRequest:
    req_id: str
    action: Action
    created_ns: int
    timeout_s: float
    status: str = "PENDING"        # PENDING | APPROVED | DENIED | TIMEOUT
    decided_by: str = ""
    reason: str = ""

    @property
    def age_s(self) -> float:
        return (time.time_ns() - self.created_ns) / 1e9

    def decided(self) -> bool:
        return self.status != "PENDING"


class ApprovalGate:
    """策略: 自动批准 / 自动拒绝 / 需人类. 超时 = 拒绝 (fail-closed)."""

    def __init__(self, auto_approve: Optional[Callable[[Action], bool]] = None,
                 timeout_s: float = 5.0) -> None:
        self.auto_approve = auto_approve or (lambda a: False)
        self.timeout_s = timeout_s
        self.pending: Dict[str, ApprovalRequest] = {}
        self.log: List[ApprovalRequest] = []
        self._n = 0

    def request(self, action: Action, human_decision: Optional[bool] = None) -> ApprovalRequest:
        self._n += 1
        req = ApprovalRequest(f"appr-{self._n:04d}", action, time.time_ns(), self.timeout_s)
        self.pending[req.req_id] = req
        self.log.append(req)

        if action.kind not in NEEDS_APPROVAL:
            req.status, req.decided_by, req.reason = "APPROVED", "policy", "低权限动作免审批"
            return req
        if self.auto_approve(action):
            req.status, req.decided_by, req.reason = "APPROVED", "auto-policy", "命中自动批准策略"
            return req
        if human_decision is True:
            req.status, req.decided_by, req.reason = "APPROVED", "human", "人类批准"
            return req
        if human_decision is False:
            req.status, req.decided_by, req.reason = "DENIED", "human", "人类否决"
            return req
        req.status, req.decided_by, req.reason = "TIMEOUT", "system", f"超过 {self.timeout_s}s 无人决策 → 拒绝 (fail-closed)"
        return req

    def audit(self) -> List[Dict]:
        return [{"req": r.req_id, "action": r.action.kind.value, "target": r.action.target[:50],
                 "status": r.status, "by": r.decided_by, "reason": r.reason} for r in self.log]


# ══════════════════════════════════════════════════════════════════
# 闸 4: 内容快照 (真正的可回滚快照)
# ══════════════════════════════════════════════════════════════════

class SnapshotManager:
    """用内容寻址做文件快照 → 可选择性回滚.

    注意: 这不是 weave_fs.VFS.snapshot (那个只存元数据, 不可恢复).
    """

    def __init__(self, store: ArtifactStore) -> None:
        self.store = store
        self.by_path: Dict[str, List[ArtifactRef]] = {}

    def capture(self, path: Path) -> Optional[ArtifactRef]:
        if not path.exists():
            return None
        content = path.read_text(encoding="utf-8", errors="replace")
        ref = self.store.commit("fs.snapshot", {"path": str(path), "content": content},
                                meta={"op": "snapshot", "path": str(path)})
        self.by_path.setdefault(str(path), []).append(ref)
        return ref

    def latest(self, path: Path) -> Optional[ArtifactRef]:
        refs = self.by_path.get(str(path))
        return refs[-1] if refs else None

    def restore(self, path: Path) -> Optional[str]:
        ref = self.latest(path)
        if ref is None:
            return None
        content = self.store.payload(ref)["content"]
        path.write_text(content, encoding="utf-8")
        return ref.short()


# ══════════════════════════════════════════════════════════════════
# 闸 3 + 总闸: 电脑操作代理
# ══════════════════════════════════════════════════════════════════

@dataclass
class ActionResult:
    action: Action
    executed: bool
    stage: str                    # parse|permission|sandbox|approval|snapshot|exec|audit
    detail: str = ""
    snapshot: Optional[str] = None
    output: str = ""
    audit_id: int = -1

    def to_dict(self) -> Dict:
        return {"action": self.action.to_dict(), "executed": self.executed, "stage": self.stage,
                "detail": self.detail, "snapshot": self.snapshot,
                "output": self.output[:300], "audit_id": self.audit_id}


class ComputerProxy:
    """所有底层操作经此代理. 权限 → 沙箱 → 审批 → 快照 → 执行 → 审计.

    `executors`（v0.7 P11 新增）：`{ActionKind: callable(Action) -> str}`。
    默认空 ⇒ 行为与从前**完全一致**。存在的理由：本模块不认识"窗口布局"这类
    应用语义，但**四道闸**是通用的。调用方注入一个执行器，就能让新动作面走完
    **同一条**闸链，而不是各自复制一遍"权限→沙箱→审批→快照"的顺序
    （复制出来的那份迟早会和这份走偏）。
    """

    def __init__(self, sandbox: Sandbox, approvals: ApprovalGate, snapshots: SnapshotManager,
                 permissions: Sequence[str] = (), cmd_allowlist: Sequence[str] = ("echo",),
                 bus=None, executors: Optional[Dict[ActionKind, Callable[[Action], str]]] = None) -> None:
        self.sandbox = sandbox
        self.approvals = approvals
        self.snapshots = snapshots
        self.permissions = set(permissions)
        self.cmd_allowlist = set(cmd_allowlist)
        self.bus = bus
        self.executors: Dict[ActionKind, Callable[[Action], str]] = dict(executors or {})
        self.audit_log: List[Dict] = []
        #: 未实现的动作面 — 明确列出避免假装支持
        self.unimplemented = {ActionKind.BROWSER_NAV, ActionKind.INPUT_TYPE}

    def _audit(self, phase: str, action: Action, ok: bool, detail: str) -> int:
        entry = {"id": len(self.audit_log), "ts_ns": time.time_ns(), "phase": phase,
                 "action": action.kind.value, "target": action.target[:80],
                 "ok": ok, "detail": detail[:160]}
        self.audit_log.append(entry)
        if self.bus is not None:
            try:
                self.bus.publish("computer.op", entry)
            except Exception:
                pass
        return entry["id"]

    def execute(self, action: Action, human_decision: Optional[bool] = None) -> ActionResult:
        # ── 闸 0: 未实现面直接拒绝 (不假装) ──
        if action.kind in self.unimplemented:
            aid = self._audit("not-implemented", action, False, "该操作面未实现")
            return ActionResult(action, False, "not-implemented",
                                f"{action.kind.value} 未实现 (本原型只落地 fs.* 与 terminal.exec)", audit_id=aid)

        # ── 闸 1: 最小权限 ──
        need = REQUIRED_PERM[action.kind]
        if need not in self.permissions:
            aid = self._audit("permission", action, False, f"缺权限 {need}")
            return ActionResult(action, False, "permission", f"缺权限 {need} (持有 {sorted(self.permissions)})", audit_id=aid)

        # ── 闸 2: 沙箱 ──
        ok, why = self.sandbox.check(action)
        if not ok:
            aid = self._audit("sandbox", action, False, why)
            return ActionResult(action, False, "sandbox", why, audit_id=aid)

        # 命令白名单 (terminal.exec)
        if action.kind == ActionKind.TERMINAL_EXEC:
            head = action.target.strip().split()[0] if action.target.strip() else ""
            if head not in self.cmd_allowlist:
                aid = self._audit("allowlist", action, False, f"命令 {head!r} 不在白名单")
                return ActionResult(action, False, "allowlist",
                                    f"命令 {head!r} 不在白名单 {sorted(self.cmd_allowlist)}", audit_id=aid)

        # ── 闸 3: 审批 ──
        req = self.approvals.request(action, human_decision)
        if req.status != "APPROVED":
            aid = self._audit("approval", action, False, f"{req.status}: {req.reason}")
            return ActionResult(action, False, "approval", f"{req.status} — {req.reason}", audit_id=aid)

        # ── 闸 4: 快照 (变更类, 执行前) ──
        snap = None
        target = Path(action.target) if action.target else None
        if action.kind in (ActionKind.FS_WRITE, ActionKind.FS_DELETE,
                           ActionKind.WINDOW_OP) and target is not None:
            ref = self.snapshots.capture(target)
            snap = ref.short() if ref else None

        # ── 执行 ──
        try:
            if action.kind == ActionKind.FS_READ:
                out = target.read_text(encoding="utf-8", errors="replace") if target and target.exists() else ""
            elif action.kind == ActionKind.FS_WRITE:
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(action.payload, encoding="utf-8")
                out = f"wrote {len(action.payload)} bytes"
            elif action.kind == ActionKind.FS_DELETE:
                target.unlink(missing_ok=True)
                out = "deleted"
            elif action.kind in self.executors:
                # 调用方注入的执行器（v0.7 P11 起）—— 语义在应用侧，闸在这边。
                out = self.executors[action.kind](action) or ""
            elif action.kind == ActionKind.TERMINAL_EXEC:
                r = subprocess.run(action.target, shell=True, capture_output=True, text=True,
                                   timeout=20, cwd=str(self.sandbox.roots[0]))
                out = (r.stdout or "") + (r.stderr or "")
                if r.returncode != 0:
                    aid = self._audit("exec", action, False, f"exit={r.returncode}")
                    return ActionResult(action, False, "exec", f"命令退出码 {r.returncode}", snap, out, aid)
            else:
                # ⚠️ 曾经的写法是 `out = ""` —— 那会让"没实现的动作面"被报成
                # `executed=True`（**静默空转**，比报错难查得多）。现在明说。
                aid = self._audit("not-implemented", action, False,
                                  "该动作面没有执行器")
                return ActionResult(action, False, "not-implemented",
                                    "%s 没有注册执行器（executors 里缺 %s）"
                                    % (action.kind.value, action.kind.value),
                                    snap, "", aid)
        except Exception as ex:
            aid = self._audit("exec", action, False, f"{type(ex).__name__}: {ex}")
            return ActionResult(action, False, "exec", f"{type(ex).__name__}: {str(ex)[:120]}", snap, "", aid)

        aid = self._audit("exec", action, True, out.strip()[:120])
        return ActionResult(action, True, "exec", "ok", snap, out, aid)

    def audit_report(self) -> Dict:
        return {"entries": len(self.audit_log), "log": self.audit_log,
                "approvals": self.approvals.audit()}
