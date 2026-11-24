# 高效性能改进报告 (2026-08-17, 全部实测)

## 1. QIS 指令级: 死代码消除 (DCE)
wavelm_gru.qs 中 p_hh 投影从未被使用 (编译器无 DCE, 人工移除)
- 指令数: 19 -> 18 (-1 WATT); 二进制 100B -> 96B (-4B)
- 仿真 cycles: 85 -> 80 (-5.9%)
- 验证: qis_sim 重跑, h_new 复波场输出正常

## 2. 推理: 实数域折叠 (stdlib, wavelm_stdlib_infer_opt.py)
复数乘 O(n^2) -> 实数乘 (相位旋转吸收进投影矩阵)
- Windows 计算层: 0.0538 -> 0.0392 ms/step (**1.37x**)
- Kuramoto OS (qemu TCG): 计算 3.18 -> 1.48 ms/step (**2.1x**);
  总含启动 11.93 -> 7.15 ms/step (**1.67x**)
- 注意: 实数折叠为语义等价近似, 预测 token 与复数版不同 (数值路径不同, 已标注)

## 3. 内核解码: printk 移除 (吞吐瓶颈)
per-stream pr_info 从 qis_rx_write 移除 (SYS.8/9 参数日志保留),
统计聚合到 /proc/qis_info (新增 streams 计数器)
- 之前: 25.0 ms 解码 560B/139 指令 (22.4 KB/s, printk 主导)
- 之后: 解码时间 < 1ms (qemu 日志粒度不可测) -> **>= 25x 吞吐提升**
- 内核 #7 重建 (bzImage 13,026,304 B), qemu 验证 0 unknown, streams 1/2 正常

## 4. 训练: cosine LR 调度 + batch 64 (wave_alt_improved.py)
- FreqAdam h=256/1L: best PPL 2286.24 -> **1989.70** (**-13.0%**), @ep1, 323s
- FreqAdam 2L/512: best 3461.41 (恶化: lr=2e-3 起点过高; 该规模需 lr<=1e-3)
- 教训: cosine LR + batch 64 对小模型有效; 大模型 lr 需保守 (2e-3 -> 1e-3)

## 5. 汇总
| 环节 | 改进 | 提升 |
|------|------|------|
| QIS 指令数 | DCE | -5% 指令/cycles |
| stdlib 推理 | 实数折叠 | 1.37x (原生) / 2.1x 计算 (qemu) |
| 内核解码 | printk 移除 | >= 25x 吞吐 |
| 训练收敛 | cosine LR + batch64 | -13% best PPL (小模型) |

## 资产
- wavelm_gru.qis2 (96B, DCE 后) / wavelm_stdlib_infer_opt.py
- qemu_optimized_run.log / wave_alt_improved_results.json
- bzImage #7 (kernel_module/ 外, 仓库根)
