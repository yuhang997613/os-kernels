#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""agent_os.taxonomy — API / 模型六维定向分类

方法论: 按「这个端点被指向什么」打标签, 让选型成为查表 + 约束过滤。
维度: 任务定向 / 能力定向 / 经济定向 / 合规定向 / 可用性定向 / 协议定向
"""
from __future__ import annotations

from dataclasses import dataclass, field
from enum import Enum
from typing import Dict, List, Optional, Tuple


class TaskClass(str, Enum):
    """任务定向 — 决定候选端点集."""
    PLANNING = "planning"            # 规划 / 难例 / 复杂冲突
    CODE = "code"                    # 代码生成 / 重构 / 补丁
    BULK = "bulk"                    # 批量分类 / 标签 / 局部修补
    VISION = "vision"                # 视觉验收 (VLM)
    IMAGE_GEN = "image_gen"          # 生图 / 材质 / 概念图
    GEOMETRY = "geometry"            # 3D / 几何 / 部件精修
    EMBED = "embed"                  # 嵌入 / 检索 / 记忆
    SEARCH = "search"                # 搜索 / 抓取
    DETERMINISTIC = "deterministic"  # 无模型: worker / 脚本 / 规则
    AUDIO = "audio"                  # 语音 / 音频


class Protocol(str, Enum):
    """协议定向 — 决定接入方式."""
    OPENAI = "openai"        # /v1/chat/completions
    OLLAMA = "ollama"        # /api/chat
    NATIVE = "native"
    DETERMINISTIC = "deterministic"


@dataclass(frozen=True)
class Capability:
    """能力定向 — 决定能否胜任."""
    min_context: int = 0
    tools: bool = False
    structured: bool = False
    streaming: bool = False
    vision: bool = False
    max_effort: str = "low"          # low | medium | high


@dataclass(frozen=True)
class Economics:
    """经济定向 — 决定排序."""
    tier: str = "standard"           # cheap | standard | premium
    usd_per_1k_in: float = 0.0
    usd_per_1k_out: float = 0.0
    first_token_ms: int = 0
    batch_discount: float = 0.0


@dataclass(frozen=True)
class Compliance:
    """合规定向 — 决定一票否决."""
    local: bool = True
    data_residency: str = "local"    # local | region | global
    auditable: bool = True
    license: str = "unknown"
    vendor_lockin: str = "low"       # low | medium | high


@dataclass(frozen=True)
class Availability:
    """可用性定向 — 决定故障转移."""
    tier: str = "local"              # local | cloud | edge | device
    offline_capable: bool = True
    quota_rpm: int = 0               # 0 = 不限
    rate_limited: bool = False


@dataclass
class EndpointDescriptor:
    """端点描述符 = 六维定向的载体. 扩展而非替换 {provider, model, effort}."""
    id: str
    provider: str
    model: str
    protocol: Protocol
    base_url: str
    task_class: Tuple[TaskClass, ...] = ()
    capability: Capability = field(default_factory=Capability)
    economics: Economics = field(default_factory=Economics)
    compliance: Compliance = field(default_factory=Compliance)
    availability: Availability = field(default_factory=Availability)
    reasoning_effort: Optional[str] = None
    auth_env: Optional[str] = None

    def routes(self) -> List[str]:
        return [t.value for t in self.task_class]


@dataclass(frozen=True)
class Constraints:
    """约束过滤条件 — 不合则一票否决."""
    max_cost_usd: Optional[float] = None
    max_latency_ms: Optional[int] = None
    require_local: bool = False
    min_context: int = 0
    require_tools: bool = False
    require_vision: bool = False
    allow_vendor_lockin: Tuple[str, ...] = ("low", "medium", "high")


@dataclass
class RouteRequest:
    task_class: TaskClass
    constraints: Constraints = field(default_factory=Constraints)
    budget_usd: Optional[float] = None


# ── 任务定向分类表 (路由查表: 任务 → 端点类别 / 硬约束 / 回退) ──
ROUTE_TABLE: Dict[str, Dict[str, str]] = {
    TaskClass.PLANNING.value: dict(orientation="高推理深度 + 云端尖端", endpoint="大模型推理端点",
                                   hard="成本上限; 需 reasoningEffort", fallback="降档中模型 + 人工抽检"),
    TaskClass.CODE.value: dict(orientation="代码定向 + 大上下文 + 工具调用", endpoint="代码端点 (或 codex/claude-code 子代理)",
                               hard="工具调用必需; 需沙箱", fallback="本地代码小模型"),
    TaskClass.BULK.value: dict(orientation="低延迟 + 低成本 + 高吞吐", endpoint="本地小模型 (2-8B)",
                               hard="吞吐优先; 可批处理", fallback="规则引擎"),
    TaskClass.VISION.value: dict(orientation="多模态输入", endpoint="视觉端点",
                                 hard="图像输入必需; 与执行模型不同源", fallback="人工抽检"),
    TaskClass.IMAGE_GEN.value: dict(orientation="多模态输出", endpoint="扩散 / 生图端点",
                                    hard="尺寸 · 风格 · 版权", fallback="已有资产复用"),
    TaskClass.GEOMETRY.value: dict(orientation="结构化输出 + 确定性", endpoint="几何工具 + schema 校验",
                                   hard="schema 门; 可回滚", fallback="重灰盒"),
    TaskClass.EMBED.value: dict(orientation="向量定向 + 可缓存", endpoint="嵌入端点",
                                hard="确定性 (同输入同输出)", fallback="本地嵌入"),
    TaskClass.SEARCH.value: dict(orientation="检索定向", endpoint="Web provider",
                                 hard="网络白名单", fallback="本地索引"),
    TaskClass.DETERMINISTIC.value: dict(orientation="无模型", endpoint="本地 worker / 脚本 / 规则引擎",
                                        hard="幂等 · 可重试 · 零成本", fallback="—"),
    TaskClass.AUDIO.value: dict(orientation="音频定向", endpoint="ASR / TTS 端点",
                                hard="流式", fallback="—"),
}


def passes(desc: EndpointDescriptor, c: Constraints) -> Tuple[bool, str]:
    """约束过滤 — 返回 (是否通过, 原因). 合规定向在此一票否决."""
    if c.require_local and not desc.compliance.local:
        return False, "合规: 要求本地"
    if desc.compliance.vendor_lockin not in c.allow_vendor_lockin:
        return False, f"合规: 锁定风险 {desc.compliance.vendor_lockin}"
    if desc.protocol == Protocol.DETERMINISTIC:
        # 确定性执行体 (worker/脚本/规则引擎) 不是模型:
        # 上下文窗口 / 工具调用 / 视觉 / 首token 延迟这些模型形状的约束对它不适用.
        return True, "ok (deterministic: 免模型形状约束)"
    if c.require_tools and not desc.capability.tools:
        return False, "能力: 缺工具调用"
    if c.require_vision and not desc.capability.vision:
        return False, "能力: 缺视觉输入"
    if desc.capability.min_context < c.min_context:
        return False, f"能力: 上下文不足 {desc.capability.min_context}<{c.min_context}"
    if c.max_latency_ms and desc.economics.first_token_ms > c.max_latency_ms:
        return False, f"经济: 首token {desc.economics.first_token_ms}ms 超限"
    return True, "ok"


_TIER_RANK = {"cheap": 0, "standard": 1, "premium": 2}

#: 质量优先的任务定向 — 高stakes 任务先要好模型, 再谈钱
QUALITY_FIRST = {TaskClass.PLANNING, TaskClass.CODE, TaskClass.VISION}


def rank_policy(task_class: TaskClass) -> str:
    return "quality-first" if task_class in QUALITY_FIRST else "cost-first"


def rank_key(desc: EndpointDescriptor, req: RouteRequest) -> Tuple:
    """排序策略随任务定向变化.

    quality-first (规划/代码/视觉): 本地优先 → 模型档位 → 成本 → 延迟
    cost-first    (批量/嵌入等):   本地优先 → 成本 → 延迟 → 模型档位
    """
    local_pref = 0 if desc.compliance.local else 1
    tier = -_TIER_RANK.get(desc.economics.tier, 1)
    if req.task_class in QUALITY_FIRST:
        return (local_pref, tier, desc.economics.usd_per_1k_out, desc.economics.first_token_ms)
    return (local_pref, desc.economics.usd_per_1k_out, desc.economics.first_token_ms, tier)
