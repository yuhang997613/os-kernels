# agent_os/dsh — 把 DSH 接到本地端点 (harness 接线)

> **结论: 接线是配置, 不是代码。** 零行 TypeScript, 三个 YAML 组件 + 一个本地网关。

```bash
# 1. 启动本地网关 (取证 + 能力归一化)
python agent_os/dsh/ollama_gateway.py --port 11500 --strip-tools --log run.jsonl

# 2. 让 DSH 走它 (需要 dummy key; 本地服务不校验 Authorization)
$env:OLLAMA_API_KEY='local-noauth'
dsh --profile headless --patch agent_os/dsh/via-gateway.patch.yml "任务文本"
```

---

## 1. 为什么是配置

`dsh-base` 已经挂载了 `id: llm-pi-ai` (`@deepseek-ai/dsh-llm-pi-ai`), 而它的契约写着:

> a route pi-ai does not ship is declared outright, so **an OpenAI-compatible gateway,
> a self-hosted server, or a provider newer than the installed catalog is configuration
> rather than a code change.**

Ollama 自 0.1.24 起提供 OpenAI 兼容面 (`/v1/models`, `/v1/chat/completions`), 所以它正好落在
"self-hosted server" 这一类。

---

## 2. 三个组件 (每个都有实测依据)

| 组件 | 作用 | 不这么做会怎样 (实测) |
|---|---|---|
| `- id: settings, disabled: true` | 屏蔽用户 settings 层 | `~/.dsh/settings.yaml` 里的 `agent-default-model: deepseek-official` 会**盖过**组合值。实测: baseURL 指向空端口 19999 **仍能正常回答** |
| `apiKeyEnv: OLLAMA_API_KEY` | 手声明路由必须给 key | 省略时 `PI_AI_ERROR: No API key for provider: ollama-local` (本地服务不校验, 任意非空值即可) |
| `- id: agent-default-model` | 把默认模型指向该路由 | 否则仍用 pi-ai 目录里的默认路由 |

---

## 3. 网关: 统一网端的最小实现

`ollama_gateway.py` 做两件事:

1. **取证** — 记录 DSH 真实发出的每个请求 (`/v1/models`, `/v1/chat/completions` 的 model/stream/messages 数)
2. **能力归一化** — `--strip-tools` 剥掉 `tools` 字段

第 2 点的必要性有实测边界:

```
Ollama /v1/chat/completions  (model = llama3:8b)
  无 tools 键          -> 200 OK
  tools: []            -> 200 OK
  tools: [一个 dummy]  -> 400 "does not support tools"
```

DSH 的 agent 循环会注册工具并随请求发出, 所以直连必然 400。网关剥掉 `tools` 后 agent 循环能跑完 ——
**这不是绕过安全, 是把厂商能力差异吸收在网关层**, 而这正是 L2 统一网端存在的理由。

---

## 4. 实测证据链

### 4.1 负向对照 — 证明流量真的走到我们声明的端点

```
$ dsh --profile headless --patch negative-control.patch.yml "say OK"   # baseURL = :19999 (空端口)
dsh: TRANSPORT: Connection error.
exit=1
```

### 4.2 正向 — DSH → 网关 → Ollama

```
$ dsh --profile headless --patch via-gateway.patch.yml "Name exactly three colors, comma separated, nothing else."
Red, Blue, Green
exit=0
```

### 4.3 网关侧原始请求记录

```json
{"method":"GET","path":"/v1/models","status":200}
{"path":"/v1/chat/completions","stage":"stripped","tools_present":true}
{"method":"POST","path":"/v1/chat/completions","status":200,"model":"llama3:8b","stream":true,"messages":3,"tools_stripped":true}
```

对照 (不剥离时同一条主请求):

```json
{"method":"POST","path":"/v1/chat/completions","status":400,"model":"llama3:8b","stream":true,"messages":3,"tools_stripped":false}
```

**同一个 `messages: 3` 的主 agent 请求: 不剥离 = 400, 剥离 = 200。**

### 4.4 复现

```
round 1 : exit=0
round 2 : exit=0
```

---

## 5. 诚实边界

1. **模型质量是真正的瓶颈**。llama3:8b 是 8B 弱模型 + DSH 的 system prompt 是编码 agent 提示词,
   实际输出经常答非所问 (实测出现过 `"No DSH file operations required yet."`)。
   **桥接是通的, 但这条链路上跑不出可用的 agent 行为。**
2. **工具能力被网关剥掉了**。所以这次跑通的是**无工具的 agent 循环**。
   要跑带工具的完整循环, 需要换一个支持工具的本地模型 (Ollama 里目前只有 llama3:8b)。
3. **禁用了 settings 层**。这意味着这次运行没有 agent preset / 权限预设 / 用户模型选择。
   代价是隔离性换来的: 不动用户配置, 也不被用户配置覆盖。
4. **新建了 `~/.dsh/profiles/headless/`** (4 个小文件)。`web` profile 未被触碰;
   但这是**在你的 DSH home 里加了东西**, 删掉那个目录即可完全回退。
5. **网关是单文件玩具**: 无并发控制、无重试、无流式背压、无鉴权。生产使用需要重写。
6. **这次接线只覆盖 L2 统一网端**。`agent/request` / `system-prompt/assemble` 两个 waterfall 上
   的**路由钩子仍未挂载** —— 也就是说 DSH 还不会去问 `agent_os.market` 该用哪个端点。
   那是 `HARNESS_ADAPTER.md` §5 的下一步。

---

## 6. 文件

| 文件 | 说明 |
|---|---|
| `local-ollama.patch.yml` | 直连 Ollama (无网关; 含禁用全部 17 个工具插件的变体) |
| `via-gateway.patch.yml` | **实测可用**: 经网关路由 (推荐) |
| `negative-control.patch.yml` | 空端口对照 (证明路由生效) |
| `ollama_gateway.py` | 本地端点网关 (取证 + 能力归一化) |
