#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_os.artifacts — 工件图: 内容寻址 + 版本 DAG + 回滚 + 验收门

替代对话历史成为系统状态:
  commit_artifact(type, payload, parents) -> ArtifactRef(sha256, version)
  rollback(version)                       -> 选择性回滚 (差距 A3)
  verify(ref, gates)                      -> 多级门 (差距 A7)
"""
from __future__ import annotations

import hashlib
import json
import time
from dataclasses import dataclass, field, asdict
from pathlib import Path
from typing import Callable, Dict, List, Optional, Sequence, Tuple


def canon(payload) -> str:
    """规范 JSON — 保证同内容同哈希."""
    return json.dumps(payload, ensure_ascii=False, sort_keys=True, separators=(",", ":"))


def content_id(payload) -> str:
    return "sha256:" + hashlib.sha256(canon(payload).encode("utf-8")).hexdigest()


@dataclass
class ArtifactRef:
    """一次提交的不可变引用."""
    art_id: str            # 内容寻址
    type: str
    version: int           # 每 type 单调递增
    parents: List[str]
    created_ns: int
    meta: Dict = field(default_factory=dict)
    # 验收状态由 verify 写入, 不参与内容寻址
    verified: Optional[str] = None      # None | "pass" | "fail"
    gate_report: Optional[Dict] = None

    def short(self) -> str:
        return f"{self.type}@v{self.version}#{self.art_id.split(':')[1][:8]}"


@dataclass
class GateResult:
    name: str
    ok: bool
    detail: str = ""


class GateFailure(RuntimeError):
    def __init__(self, ref: "ArtifactRef", results: List[GateResult]):
        self.ref, self.results = ref, results
        bad = ", ".join(f"{r.name}:{r.detail}" for r in results if not r.ok)
        super().__init__(f"工件 {ref.short()} 未通过验收门 -> {bad}")


class ArtifactStore:
    """文件后端的工件图. 内容寻址存储 + 版本 DAG + 回滚."""

    def __init__(self, root: str | Path = ".agent_os_artifacts"):
        self.root = Path(root)
        (self.root / "objects").mkdir(parents=True, exist_ok=True)
        self.index_path = self.root / "index.json"
        self._index: Dict[str, dict] = self._load()
        # 事件钩子 (由 Market/EventBus 注入)
        self.on_commit: Optional[Callable[[ArtifactRef], None]] = None

    # ── 持久化 ──
    def _load(self) -> Dict[str, dict]:
        if self.index_path.exists():
            return json.loads(self.index_path.read_text(encoding="utf-8"))
        return {"refs": {}, "heads": {}, "versions": {}}

    def _flush(self) -> None:
        self.index_path.write_text(json.dumps(self._index, ensure_ascii=False, indent=1), encoding="utf-8")

    # ── 核心操作 ──
    def commit(self, type: str, payload, parents: Sequence[str] = (), meta: Optional[Dict] = None) -> ArtifactRef:
        """提交工件. 同内容重复提交返回既有引用 (幂等)."""
        art_id = content_id(payload)
        (self.root / "objects" / (art_id.split(":")[1] + ".json")).write_text(canon(payload), encoding="utf-8")
        if art_id in self._index["refs"]:
            return self.get(art_id)

        ver = self._index["versions"].get(type, 0) + 1
        self._index["versions"][type] = ver
        head = self._index["heads"].get(type)
        par = list(parents) if parents else ([head] if head else [])

        ref = ArtifactRef(art_id=art_id, type=type, version=ver, parents=par,
                          created_ns=time.time_ns(), meta=meta or {})
        self._index["refs"][art_id] = {**asdict(ref)}
        self._index["heads"][type] = art_id
        self._flush()
        if self.on_commit:
            self.on_commit(ref)
        return ref

    def get(self, art_id: str) -> ArtifactRef:
        d = self._index["refs"][art_id]
        return ArtifactRef(**d)

    def payload(self, ref: ArtifactRef | str):
        aid = ref.art_id if isinstance(ref, ArtifactRef) else ref
        p = self.root / "objects" / (aid.split(":")[1] + ".json")
        return json.loads(p.read_text(encoding="utf-8"))

    def head(self, type: str) -> Optional[ArtifactRef]:
        h = self._index["heads"].get(type)
        return self.get(h) if h else None

    def history(self, type: Optional[str] = None) -> List[ArtifactRef]:
        refs = [self.get(a) for a in self._index["refs"]]
        if type:
            refs = [r for r in refs if r.type == type]
        return sorted(refs, key=lambda r: (r.type, r.version))

    def ancestors(self, ref: ArtifactRef) -> List[ArtifactRef]:
        """版本 DAG 祖先遍历 (用于审计链)."""
        seen, stack, out = set(), [ref.art_id], []
        while stack:
            cur = stack.pop()
            if cur in seen:
                continue
            seen.add(cur)
            r = self.get(cur)
            out.append(r)
            stack.extend(r.parents)
        return sorted(out, key=lambda r: (r.type, r.version))

    def rollback(self, ref: ArtifactRef | str) -> ArtifactRef:
        """选择性回滚: 把 head 指回历史版本, 并记录一条 ROLLBACK 提交 (可追溯)."""
        target = self.get(ref) if isinstance(ref, str) else ref
        rb = self.commit(f"{target.type}.rollback",
                         {"rolled_back_to": target.art_id, "type": target.type,
                          "version": target.version, "ts": time.time_ns()},
                         parents=[target.art_id, self._index["heads"].get(target.type, target.art_id)],
                         meta={"op": "rollback", "restores": target.short()})
        self._index["heads"][target.type] = target.art_id
        self._flush()
        return rb

    def verify(self, ref: ArtifactRef, gates: Sequence[Tuple[str, Callable[[object], Tuple[bool, str]]]],
               raise_on_fail: bool = True) -> List[GateResult]:
        """多级门 (规则 / 结构 / 语义 ...). 结果回写引用, 不参与寻址."""
        data = self.payload(ref)
        results = []
        for name, fn in gates:
            try:
                ok, detail = fn(data)
            except Exception as e:                      # 门自身异常 = 失败
                ok, detail = False, f"gate error: {type(e).__name__}: {e}"
            results.append(GateResult(name, ok, detail))
        passed = all(r.ok for r in results)
        self._index["refs"][ref.art_id]["verified"] = "pass" if passed else "fail"
        self._index["refs"][ref.art_id]["gate_report"] = {
            "passed": passed, "gates": [asdict(r) for r in results]}
        self._flush()
        if not passed and raise_on_fail:
            raise GateFailure(ref, results)
        return results

    def stats(self) -> Dict:
        return {"objects": len(self._index["refs"]), "types": dict(self._index["versions"]),
                "heads": {k: v.split(":")[1][:8] for k, v in self._index["heads"].items()}}
