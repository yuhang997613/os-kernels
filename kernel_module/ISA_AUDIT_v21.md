# ISA v2.1 对齐审计与内核集成 (2026-08-17)

## 背景
QSL 编译器 (qsl_compiler_v2.py, 自 pyc 恢复) 与 QIS 仿真器 (qis_sim_v2.py) 之间存在
**族编码与指令长度口径分歧**。仿真器 step() 按 qis_pkg.vh SSOT 高 4 位族识别解码,
而编译器 encode_wop/encode_mop/encode_top 输出 2 字节头 0x4000+/0x80+/0xC0+ 布局,
导致编译器产物在仿真器与 RTL 口径下被识别为 UNK 或错位。此前 tests 的 PASS 统计
掩盖了该缺陷 (UNK 分支静默 ok=True)。

## 审计发现 (修复前)
| 族 | SSOT/qis_sim 期望 | 编译器输出 | 结论 |
|---|---|---|---|
| QOP (0x0-) | 1B opcode + dim word | 1B + 2B data + 1B pad = 4B | 长度错位 1B |
| WOP | 0x10-0x1F 1B opcode | 2B 头 0x4000+ | 族识别错位 (→POP/EMQ/BRH/LSU) |
| MOP | 0x20-0x2F 1B opcode | b0 0x80-0xBF | UNK 族 (0x8-0xB) |
| TOP | 0x30-0x3F 1B opcode | b0 0xC0-0xEF | UNK 族 (0xC-0xE) |
| POP/EMQ | 1B (step) | 4B 定长 | 长度错位 3B |
| BRH/LSU | 4B (rd/rs1 各 4 位, imm12) | 7B (整字节域, imm16) | 长度+字段错位 |
| SYS | 4B (32-bit 视图) | 1B+data | 长度错位 |

## 修复: ISA v2.1 — 4 字节定长族 (EWOP 8B 扩展)
统一契约 (编译器 encode → 仿真器 step → 内核解码器三端一致, 与 SSOT 高 4 位族兼容):
- 所有族 opcode 字节高 4 位 = 族: 0x0 QOP / 0x1 WOP / 0x2 MOP(+EWOP) / 0x3 TOP /
  0x4 POP / 0x5 EMQ / 0x6 BRH / 0x7 LSU / 0xF SYS
- 指令长度: QOP/WOP/MOP/TOP/POP/EMQ/BRH/LSU/SYS = 4B; EWOP (MOP sub7) = 8B
- 字段:
  - QOP: sub=hi2, quant, poff; dim = 操作数 word
  - WOP: sub=(op>>2)&3, head=op&3, tail=b1>>4, param=b1&0xF
  - MOP: sub=(op>>1)&7, src=(op&1)<<5|b1>>3, dst=b1&7, extra=b2:b3
  - TOP: TTC b1=dir<<3|qubit; TTM b1=addr, dim=b2:b3; TTQ b1=qubit
  - POP/EMQ: sub=(op>>2)&3, extra=op&3
  - BRH/LSU: rd=b1>>4, rs1=b1&0xF, rs2=b2>>4, imm12=(b2&0xF)<<8|b3
  - SYS: sub=op&0xF; sub8=Kuramoto K, sub9=dt_us (内核参数通道)
  - EWOP: opc,src_a,dst,src_b,opcode,dim_hi,dim_lo,pad

## 验证结果
- qis_sim verify_decoder_codes_v2: 17/17 PASS
- qis_sim selftest: 23/23 PASS (含 compile+sim)
- batch: 11/11 PASS
- 编译产物解码一致性 (demo_qsl_v4/w2w_program/demo_ewop/weave_llm): **0 UNK**,
  长度精确对齐 (624B/4B=156 条; demo_ewop 44B = 2×4+3×8+3×4)
- 编译器 --check: 25/30 PASS (5 SKIP 非 QSL 方言)

## 内核集成 (QIS/QSL in-kernel)
- kernel/qis_decoder.c: 内嵌 QIS v2.1 解码器 (obj-y 编入内核, 非模块)
  - /proc/qis_rx (写): 接收 QSL 编译器输出字节流, 按 ISA v2.1 解码统计
  - /proc/qis_info (读): 指令总数/各族计数/EWOP/最后 8 条指令解码详情
  - SYS.sub8/sub9: 内核日志直通 Kuramoto 参数 (K, dt) — QIS→调度器参数通道
- initramfs: 内置 python3.12 运行时 (5 个 .so) + qsl_compiler_v2.py (去 numpy,
  纯标准库) + qis_compile.py wrapper + demo_qsl_v4.qs
- 闭环: 引导 → 内核内 QSL 编译 → cat 产物 > /proc/qis_rx → 解码统计回显
- bzImage #6 (13,026,304 B) 含 qis_decoder 符号 (System.map 确认)

## 备份
- qsl_compiler_v2.py.bak_isa / qis_sim_v2.py.bak_isa (修复前原样)

## QEMU 实测证据 (2026-08-17, bzImage #6)
内核: 6.8.0 自编译, 内置 qis_decoder (obj-y) + kuramoto_sched (obj-y)
initramfs: python3.12 运行时 (5 个 .so + 55MB stdlib) + qsl_compiler_v2.py (纯标准库)
           + qis_compile.py wrapper + 17 个 .qs (含 include 依赖)

引导日志 (console=ttyS0):
  [2.595401] qis_decoder: QIS v2.1 in-kernel decoder ready
  QSL compiled: /qsl/demo_qsl_v4.qs -> /qsl/demo.qis2 (560 bytes)
  [6.617328] qis_decoder: Kuramoto coupling K <- 32 (QIS SYS.8)
  [6.631625] qis_decoder: Kuramoto dt <- 200 us (QIS SYS.9)
  [6.639749] qis_decoder: stream 560B -> 139 instructions decoded

/proc/qis_info 回显:
  instructions: 139 | unknown: 0 | ewop: 0 | kuramoto K: 32 | kuramoto dt: 200 us
  QOP 11  WOP 97  MOP 8  TOP 15  POP 0  EMQ 0  BRH 0  LSU 0  SYS 8
  last: #132 SYS.5 #133-136 SYS.6 #137 SYS.NOP #138 SYS.K=32 #139 SYS.dt=200us

闭环: QSL 源码 → (内核内 python3) QIS2 二进制 → cat > /proc/qis_rx →
      内核解码器解析 (0 unknown) → SYS.8/9 直通 Kuramoto 参数 (K/dt, 内核日志)

注记: SYS.8 参数为 2 字节大端 word (b1<<8|b2), 0x0020 = 32.
注记: 编译器产物依赖同目录 include (.qs) — initramfs 需携带全部源文件.

## 跨工具链口径审计: qslc (Rust) vs qsl_compiler_v2 (Python)
qslc (qslc/target/debug/qslc.exe) LIR opcode 表 = qis_pkg.vh SSOT 逐字节一致:
  QQ=0x00 QFT=0x04 QWT=0x08 QENT=0x0C | WCONV=0x10 WATT=0x14 WPOOL=0x18 WNORM=0x1C
  MSP=0x20 MRT=0x24 MAC=0x28 MMA=0x2C | TTC=0x30 TTM=0x34 TTQ=0x38
实测: qslc compile demo.qs -> 38B QIS2 (LIR 5 条 PCU-ready), 内核契约解码 8 条 0 UNK.

结论:
1. **族级兼容** (高 4 位 = 族): qslc 产物可被内核解码器 /proc/qis_rx 直接解析 (0 UNK)
2. **子类字段布局分歧**: qslc/SSOT 用低位步长 4 编码子类 (0x04=QFT);
   Python 工具链 (qsl_compiler_v2 + qis_sim_v2) 用高 4 位 sub (0x10=QFT)
   -> 两套工具链产出的 QOP 族二进制在子类语义上互不兼容
3. 建议: 后续以 SSOT/qslc 口径为唯一标准, Python 工具链 QOP 子类迁移
   (影响 encode_qop + qis_sim step + 内核解码器字段), 本次不迁移以保持
   已验证闭环 (qemu 139 指令 0 unknown) 的字节级可复现性.
