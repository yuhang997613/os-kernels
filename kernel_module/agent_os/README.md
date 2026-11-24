# agent_os — Agent 市场 / 工件图 / harness 适配 (可运行原型)

> 这不是设计文档, 是**跑得起来的代码**。把 `HARNESS_ADAPTER.md` 里的 H1-H12 落成可执行件,
> 并复用 WeaveSummer 已有的 `weave_queue` / `weave_event`, 用真实模型跑通一条端到端切片。

```bash
python -m agent_os.experiment          # 跑小型端到端实验, 输出证据
```

产物: `.agent_os_run/<时间戳>/evidence.json` · `checks.json` · `artifacts/`

---

## 1. 模块

| 文件 | 职责 | 对应适配点 |
|---|---|---|
| `taxonomy.py` | API/模型**六维定向分类**: 任务/能力/经济/合规/可用性/协议 + 约束过滤 + 任务感知排序 | H1 H4 |
| `artifacts.py` | **工件图**: 内容寻址 (sha256) + 版本 DAG + `rollback` + 多级验收门 | H8 H9 |
| `market.py` | **市场**: 端点目录 + 选择器 + 租约 + 计量 + 结算 + **跨路由故障转移** | H3 H5 H11 H12 |
| `harness.py` | **harness 适配**: 镜像 DSH 两个 waterfall (`system-prompt/assemble` / `agent/request`) + 两种协议真实调用 | H1 H2 |
| `experiment.py` | 小型端到端实验 (开放世界地图 N0→N8 切片) | 全部 |

**设计原则**: 扩展而非替换 DSH 类型 —— `ModelSelection{provider, model, effort}` 在外层包成
`EndpointDescriptor` (六维), 解析器挂在 DSH 已有的两个水位线上, **不改 agent-loop**。

---

## 2. 实验做了什么

场景: 开放世界地图建模的 N0→N8 切片, 全部经市场驱动。

| 阶段 | 动作 | 验证点 |
|---|---|---|
| 0 | 注册 3 个端点 (OpenAI 协议 / Ollama 协议 / 确定性 worker) | H5 注册表 |
| 1 | **真实 HTTP 健康探测** (不猜) | 端点目录来自探测 |
| 2 | N1 宪法: 预算 / 合规 / 上下文约束 | 合规定向一票否决 |
| 3 | 市场任务队列 (复用 `weave_queue`: 发布/认领/ACK) | 复用 |
| 4 | **N2 总控规划** taskClass=planning → quality-first 排序 | H1 H4 |
| 5 | **N3 区域分解** taskClass=bulk → cost-first 排序 | H4 |
| 6 | N8 对**模型原始输出**跑三门 (自然结果) | 多级门 |
| 7 | N7 归一化修补 (确定性 worker) | 局部修补 |
| 8 | **回滚验证** (故障注入, 明确标注) | H8 回滚原语 |
| 9 | N8 重新验收归一化工件 | 门通过 |
| — | 汇总: 工件 DAG / 租约 / 计量 / config 快照 / 事件审计 | H2 H11 H12 |

---

## 3. 实测结果 (2026-09-14, 一次真实运行)

```
[DOWN] lmstudio-premium    2032.0ms  URLError: WinError 10061 目标计算机积极拒绝
[UP  ] ollama-8b             17.7ms  models=['llama3:8b']
[UP  ] local-rules            0.1ms  deterministic (no network)

N2 候选链: ['lmstudio-premium', 'ollama-8b']      <- quality-first: premium 排第一
  - lmstudio-premium  FAIL  2026.8ms             <- 真实故障
  - ollama-8b         OK    1281.1ms             <- 真实故障转移 (failovers=1)

工件 DAG:
  region_plan.raw@v1#76a4eda3   verified=fail    <- 模型原始输出 (含散文) 没过门, 自然失败
  region_plan@v1#90d3295b       verified=fail    <- 注入的不合规工件
  region_plan.rollback@v1       (rollback 记录)
  region_plan@v2#ecdfef90       verified=pass    <- 归一化后通过

租约: {ACTIVE: 0, SETTLED: 2, ROLLED_BACK: 1}
计量: {calls: 2, prompt_tokens: 169, completion_tokens: 93, tokens: 262, latency_avg: 722ms}
config 快照: 2   (每个 taskClass 一次, waterfall 捕获变更)
事件总线: 15 条, 5 类 topic, 0 error
用时 5.54s   判定 PASS (10/10 checks)
```

**关键点**: 故障转移不是模拟的 —— LM Studio 恰好没运行, 于是市场真的从 premium 端点
跌到了 cheap 端点, 并且两次调用都被计量、两个租约都被结算。

---

## 4. 验证判定 (experiment.py 自检, 全绿)

| 检查 | 结果 |
|---|---|
| H3 跨路由故障转移 | PASS (failovers=1) |
| H4 端点选择器 (任务定向给出不同候选链) | PASS (planning≠bulk) |
| H5 端点注册表 | PASS (3 端点) |
| H9 工件内容寻址 | PASS |
| H8 回滚原语 | PASS (head 回到 v1) |
| H11 租约签发+结算 | PASS |
| H12 计量 (token>0) | PASS |
| H2 config 快照 | PASS |
| 复用 weave_queue | PASS |
| 复用 weave_event | PASS |

---

## 5. 诚实的边界

1. **三个端点里只有一个是活的模型** (`ollama-8b` / llama3:8b)。LM Studio 未运行 —— 这既是
   故障转移的真实来源, 也意味着"跨厂商"目前只演示了 2 家中的 1 家。
2. **N7 归一化没有走市场**, 它是实验脚本里的内联函数。`local-rules` 端点已注册且探测通过,
   但本切片没有真正路由到它 —— **确定性 worker 路由尚未验证**。
3. **回滚用的是注入故障** (代码与证据里都标了 `injected: true`)。自然路径上只发生了
   "原始输出不过门 → 修补 → 过门", 没有自然触发回滚。
4. **门的自然结果依赖模型输出**。本次 raw 工件没过门 (模型把 JSON 包在散文里);
   换个模型可能直接过 —— 实验结论不依赖这一点, 但读数时要注意。
5. **本原型没有接进 DSH, 也没有接进 weave_summer_os 内核**。它是机制验证:
   证明"市场 = 端点目录 + 租约 + 计量 + 故障转移"可以用既有件拼出来, 且工件/回滚/门能闭环。
   真正的接线仍是 `HARNESS_ADAPTER.md` §5 的落地顺序。
6. **成本恒为 0**: 本地端点单价配的是 0。`cost_usd` 字段与计算路径已实现并跑通,
   但**没有真实计价数据验证过**。

---

## 6. 下一步 (按 HARNESS_ADAPTER.md §5)

1. ~~把 `local-rules` 真正接进路由~~ — 见 §7 (已完成)
2. 把 `verify` 的 gate 定义外置成 schema (元规范载体, 对应 A12) — **仍未做**
3. 把 `Market.execute` 的 `call_fn` 换成 DSH `agent/request` waterfall 的真实钩子 — **仍未做**
4. 把 `ArtifactStore` 换成 `dsh-attachment-local` 的内容寻址存储 — **仍未做**
---

## 6.5 接进 DSH (2026-09-14 追加) — 见 `agent_os/dsh/README.md`

上一轮的头号缺口"没接进 DSH"已经补上: **零行 TypeScript, 三个 YAML 组件 + 一个本地网关**。

```
$ dsh --profile headless --patch agent_os/dsh/via-gateway.patch.yml "Name exactly three colors"
Red, Blue, Green
exit=0
```

负向对照 (baseURL 指向空端口 19999):

```
$ dsh --profile headless --patch agent_os/dsh/negative-control.patch.yml "say OK"
dsh: TRANSPORT: Connection error.   exit=1
```

依据: `dsh-base` 已挂载 `id: llm-pi-ai`, 其契约明确说"自托管服务器是配置而非代码变更"。

---

## 7. 实验三: 端点准入 + L1 电脑操作代理 (2026-09-14 追加)

\`\`\`bash
python -m agent_os.experiment3        # 12/12 PASS, ~3s
\`\`\`

补齐上一轮的三处空白:

| 空白 | 本轮补法 | 模块 |
|---|---|---|
| **A11 电脑操作代理** (九层栈里最空的一层) | 四道闸实现: 沙箱 / 最小权限 / 审批 / 快照回滚 | \`computer.py\` |
| **A4 阻塞式审批对象** | \`ApprovalRequest\` + 超时 fail-closed + 人类决策 | \`computer.py\` |
| **H10 端点准入验收** | 可达性 → 契约测试 → 声明一致性 + 故障注入端点 | \`admission.py\` |
| 确定性 worker 未验证 (上轮遗留) | \`local-rules\` 真正经市场路由 | \`harness.py\` |

### 7.1 实测结果

\`\`\`
[REJECT] lmstudio-premium   reachable=False contract=False    不可达
[ADMIT ] ollama-8b          reachable=True  contract=True     206.1ms
[ADMIT ] local-rules        reachable=True  contract=True      确定性执行体
[REJECT] faulty-endpoint    reachable=True  contract=False    契约: 响应缺 choices 数组
                                                              契约: 缺 usage (无法计量 → 无法结算)

确定性 worker: taskClass=deterministic → ['local-rules']  tokens=0  cost=0.0   <- 零成本分支打通

四道闸:
  [DENY] 最小权限   stage=permission      缺权限 fs:write (持有 ['fs:read'])
  [DENY] 沙箱围栏   stage=sandbox         写越界 C:/Windows/evil.txt
  [DENY] 命令白名单 stage=allowlist       命令 'rm' 不在白名单 ['echo']
  [DENY] 审批超时   stage=approval        TIMEOUT — 无人决策 → 拒绝 (fail-closed)
  [EXEC] 人类批准   stage=exec            ok
  [DENY] 未实现面   stage=not-implemented browser.navigate 未实现

快照与回滚:
  写入合格内容 (4 区域) → 三门 PASS
  覆盖为不合格内容 (1 区域) → 快照 fs.snapshot@v1#12454fe1 被捕获
    → 三门 FAIL: regions.count / regions.fields / regions.required
  回滚到快照 → 文件恢复为 4 区域
\`\`\`

**关键**: 故障注入端点 (一个可达但响应体缺 \`choices\` 的假 OpenAI 端点) 被准入器拒绝 ——
证明准入不是"看端口开不开", 而是真的验契约。

### 7.2 一个重要发现: \`weave_fs.snapshot()\` 不可恢复

\`weave_fs.py\` 第 454 行的 \`VFS.snapshot(name)\` 只记录 \`{name, type, size, version, mtime}\` ——
**不保存数据块**, 因此**无法从中恢复内容**。

所以上一轮 \`HARNESS_ADAPTER.md\` 里"四道闸中只有快照有底子"的说法是**高估了**。
本模块改用 \`ArtifactStore\` 的内容寻址做真正的文件快照 (\`SnapshotManager\`), 才能做到回滚。

---

## 8. 追加的诚实边界

1. **浏览器 / 输入 / 剪贴板 / 通知 / 进程 仍然没实现**。代码里以 \`unimplemented\` 集合显式列出,
   调用会被**拒绝并记审计**, 而不是假装支持。
2. **终端是 \`subprocess\` + 命令白名单, 不是 PTY 代理**。DSH 有 \`dsh-terminal\` (持久 PTY + owner 隔离),
   本原型没有接 —— 白名单目前只有 \`echo\`。
3. **沙箱是路径围栏, 不是 OS 级隔离**。没有 chroot/容器/权限降级; 越界靠 \`Path.resolve()\` 判断。
4. **准入契约只验了"形状"** (有没有 choices / usage), 没验语义正确性、限速行为、并发行为。
5. **审批是同步的** (调用方传 \`human_decision\`), 没有真正挂起等待外部事件 —— 超时路径是真的,
   但"人类在别的终端批准"这条异步链路没实现。
6. **两个实验都没有接进 DSH, 也没有接进 weave_summer_os 内核**。这仍是机制验证。

