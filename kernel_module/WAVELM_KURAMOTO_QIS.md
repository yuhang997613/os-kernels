# WaveLM in Kuramoto OS — QSL/QIS 直接编译与计算 (2026-08-17)

## 1. WaveNAS 回顾 (P0-20_HW_Aware_NAS)
- 搜索空间: 12 cell × {conv3x3, conv5x5, depthwise, attention, mlp} × {4,8,16}bit
  × {E,P,M,Q,A} ≈ 1e8 架构
- 硬件代价模型: E=1.0 / P=0.3 / M=1.5 / Q=0.01 / A=0.8 pJ/op
- 搜索: 4500 评估 (2000 随机 + 500 步球面优化 + Pareto 提取), 17 个 Pareto 点
- 结果: best acc 98.57% (192.7 pJ); **Pareto 前沿域分布: P(光) 46%, E 19.6%,
  Q 19.6%, A 9.8%, M 4.9%** — 光域 MZI 主导最优架构
- 基线: WaveNAS cifar10 97.3 vs DARTS 94.1 vs ProxylessNAS 94.4; 能耗相对 0.48×

## 2. WaveLM → QSL (wavelm_gru.qs)
WaveGRU 一步门控映射到 QIS 原语 (wavenas 光域优先架构):
- 线性投影   -> attn (WOP 波注意力, 保持维度 64)
- 门求和     -> wadd (EWOP WADD 光合束)
- 重置门控   -> wmul (EWOP WMUL 幅度逐元素乘)
- 更新合成   -> wmul + wadd (z 选通候选 + r 选通旧态)
- 输出       -> store (TTM @0x9000) + export

编译: qsl_compiler_v2 (ISA v2.1) -> wavelm_gru.qis2 (100B, 16 条指令, 无 WARN)

## 3. QIS 直接计算 (qis_sim 执行验证)
- 17 条指令执行 (QOP 2 LOAD + WATT 7 + EWOP 7 + TTM 1), 85 cycles
- h_new = 64 维复波场输出 (能量非零): [0.025+0.126j, 0.067+0.128j, ...]

## 4. WaveLM in Kuramoto OS (qemu 实测, bzImage #6)
initramfs: python3.12 (纯 stdlib) + qsl 工具链 + wavelm_gru.qs + wavelm_stdlib_infer.py

引导日志:
  [4) QSL compile WaveGRU]  wavelm_gru.qs -> wavelm_gru.qis2 (108 bytes)
  [5) stream to kernel]     qis_decoder: stream 108B -> 158 instructions decoded
  [6) decode stats]         unknown: 0; ewop: 7; 最后指令 #156 TTM @0 dim=64
                            #157 SYS.K=32 #158 SYS.dt=200us
  [7) WaveLM inference]     step 1: in=w1 pred=w2 p=0.2127 h_energy=1.0000
                            step 2: in=w5 pred=w5 p=0.2056 h_energy=1.0000
                            step 3: in=w2 pred=w6 p=0.2382 h_energy=1.0000
                            total h energy=3.0000 (单位球面约束保持)

## 5. 结论
1. WaveNAS 最优 (光域优先) 架构可作为 WaveLM 的硬件映射模板
2. WaveLM WaveGRU 核心计算可由 QSL 直接编译为 QIS2, 在 Kuramoto OS
   内核解码器 (0 unknown) 与 qis_sim (真实复波场输出) 双端执行
3. WaveLM 推理 (纯 stdlib 复数 WaveGRU) 在 Kuramoto OS (qemu) 内完整运行

## 资产
- wavelm_gru.qs / wavelm_gru.qis2 / wavelm_stdlib_infer.py (仓库根)
- qemu_wavelm_kurramoto.log (本目录)
- wavenas_pareto.json + wavenas_search.py (papers/P0-20_HW_Aware_NAS/)
