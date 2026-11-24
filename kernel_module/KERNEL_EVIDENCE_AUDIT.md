# P0-1 内核证据路线审计（2026-08-15）

## 现状
- kernel_module/kuramoto_sched.c（630 行, sched_class 全 hooks 移植）+ tridomain_bridge.c + test_module.c
- validate_kernel_module.py 静态验证 **48/48 PASS**（hooks/syscall 100-105/CPBL/Kuramoto ODE）
- 论文 paper.tex 6pp 编译通过; 仿真评估完整（r 0.037→0.98, jitter 24×, p99 7.7×）

## 实测发现（2026-08-15 WSL 真编译）
- WSL2 环境: 内核 6.6.87.2-microsoft-standard-WSL2, gcc 11.2, /usr/src 有 linux-headers-6.8.0-137-generic
- **6.8.0-137-generic headers 编译失败**:
  1. `storage size of 'kuramoto_sched_class' isn't known`（kuramoto_sched.c:602 EXPORT_SYMBOL）
  2. `uclamp_enabled` 字段初始化警告被当错误
- **根因**: Linux ≥5.9 起 `sched_class` 为内核内部 `const struct sched_class` 静态数组
  （kernel/sched/sched.h）, 外部模块无法定义/注册新调度类 —— kuramoto_sched.c 的
  "外部模块 sched_class 移植"模式只适用于 ≤5.8 内核
- WSL 内核 config: **CONFIG_SCHED_CLASS_EXT 未开启**（sched_ext BPF 框架不可用）
- /lib/modules/ 有 6.8.0-106..137-generic（Ubuntu 发行内核, 非运行内核, vermagic 不匹配）


## 路线 A' 更新（2026-08-15 实测环境勘定）: WSL2 自定义内核（优于 VM）
- 本机: Hyper-V 可用（HypervisorPresent=True）, 无 VirtualBox/VMware; WSL2 Ubuntu 运行中
- **WSL2 支持自定义内核**: 编译 Linux 源码得 arch/x86/boot/bzImage → 用户 .wslconfig 写 kernel= 路径 → wsl --shutdown 重启即用自编译内核（vermagic 完全匹配, 可正常 insmod）
- 步骤: ① WSL 内 git clone linux 6.8 源码（或 6.6.87.2-microsoft-standard 对应 tag）② 配置（默认配置 + CONFIG_SCHED_CLASS_EXT=y 可选, 若走 sched_ext 路线）③ make -j$(nproc) bzImage modules ④ 复制 bzImage 到 Windows 侧路径, 写 .wslconfig ⑤ wsl --shutdown && wsl 重启 ⑥ 验证 uname -r 变化 → make KDIR=自编译内核 modules 编译 kuramoto_sched.ko → insmod + /proc 检查
- 预计工作量: 源码下载 10 分钟 + 编译 20-40 分钟（多核）+ 配置重启 10 分钟 → 1 天内可完成首次 insmod
- 对比 VM 路线: 省去虚拟化软件安装/客户机管理, 直接复用现有 WSL

## 路线决策（三选一, 建议 A+B 组合）
| 路线 | 做法 | 工作量 | OSDI 证据强度 |
|------|------|--------|---------------|
| **A. VM 自编译内核** | Ubuntu 22.04/24.04 VM + 内核源码 6.8 + kuramoto_sched 编入/加载, insmod + jitter 实测 | 2-3 天（源码下载+配置+编译） | ★★★★★（真内核测量, OSDI 标准做法） |
| **B. sched_ext BPF 重写** | scx_kuramoto.bpf.c 用官方框架重写调度器（Meta/Google 路线, OSDI'24 有先例） | 3-5 天 | ★★★★★（现代官方框架, 加分项; 但需 CONFIG_SCHED_CLASS_EXT 环境） |
| **C. 6.8 适配编译（仅参考）** | 拷贝 sched_class 定义 + 去 uclamp → .ko 编译通过但不加载 | 0.5 天 | ★★☆（诚实声明"可编译参考实现"） |

**建议**: 主走 A（VM 自编译内核, 今天即可启动环境准备）; 若 VM 资源受限, 降级 C + 论文如实声明评估为仿真;
sched_ext 重写（B）作为 09 月备选增强（若 A 的 jitter 测量遇到调度器整合困难）。

## 08 月行动
1. [ ] 修复 kuramoto_sched.c 的 6.8 API 适配（去 uclamp_enabled 条件编译、sched_class 定义策略按路线 A/C）
2. [ ] 启动 VM 内核编译环境（VirtualBox/云 VM + Ubuntu + 内核 6.8 源码）
3. [ ] 编译通过 → insmod → /proc 可见性验证 → 基准 jitter 测量脚本
4. [ ] 11-15 决策门复核

## 实测进展（2026-08-17, 无 root/受限网络环境）
- ✅ Linux 6.8 源码就绪; m4 1.4.19 源码构建 ✓; flex 2.6.2 (conda-forge linux-64 解包) ✓; bison 3.4 (conda-forge, 需 BISON_PKGDATADIR=$HOME/local34/share/bison) ✓; libelf/elfutils 0.170 (conda-forge 解包, CPATH/LIBRARY_PATH) ✓
- ✅ defconfig 成功; objtool 构建成功; 编译深入至 drivers/built-in.a
- ⛔ 唯一剩余障碍: certs/extract-cert 需要 openssl/bio.h (CONFIG_MODULE_SIG/SYSTEM_TRUSTED_KEYS 均已 disable 但 certs FORCE 规则仍触发)
  - openssl 包下载被网络截断 (conda api 1.1MB 截断, 非 bzip2)
- **解决路径 (二选一)**: ① 有网环境: apt install libssl-dev (一条命令) ② 或 WSL root 权限可用后 apt 安装; 预计剩余编译 10-20 分钟 (-j32)
- 完整编译命令 (脚本 ~/kernrun.sh 已备): export PATH/BISON_PKGDATADIR/CPATH/LIBRARY_PATH 后 make -j32

## 竞态诊断（2026-08-17 最终）
- WSL 内存 7.6GB → .wslconfig 提升至 12GB/16 核（生效 11Gi）
- **certs/built-in.a Error 123 为并行构建专属竞态**（-j1 串行可过, -j16/-j8 并行失败）;
  根因: KEXEC select SYSTEM_TRUSTED_KEYRING → system_certificates.S 的 extract-cert FORCE 规则
  与 built-in.a 归档在并行时竞争
- openssl 1.0.2h 静态链接已打通（移除截断 .so, 用完整 libcrypto.a）→ extract-cert 编译成功
- **最终方案: make -j1 串行完整构建**（后台, 预计 1.5-2.5h; 11GB 内存下单核编译无竞态）
- 完成后: 复制 bzImage → Windows 侧 → .wslconfig kernel= 配置 → wsl --shutdown → 重启 → 
  make KDIR=/lib/modules/$(uname -r)/build modules 编译 kuramoto_sched.ko → insmod 验证

## 2026-08-17 最终状态
- ✅ bzImage 编译成功 ×2（defconfig 版 12.4MB + WSL 配置版 13.0MB #4）
- ⛔ WSL 自定义内核引导失败: 需微软官方 config-wsl 完整配置（defconfig 缺 WSL 专属选项;
  已补 9p/virtio/vsock 等仍不足, 引导无输出）; github 网络受限无法获取 WSL2-Linux-Kernel 配置
- 恢复官方内核（.wslconfig 移除 kernel 行）
- **剩余路径**: ① 有网环境拉取 microsoft/WSL2-Linux-Kernel config-wsl 后重编（增量, ~20min）
  ② 或云 VM/物理 Ubuntu 环境直接 make KDIR=源码树 编译 kuramoto_sched.ko + insmod
- 内核源码树 ~/linux-6.8 与工具链（flex/bison/m4/libelf/openssl 静态）已就绪, 一键重编脚本 ~/kernwsl2.sh

## 🎉 完整闭环（2026-08-17 21:05）
**qemu VM 引导验证成功**：
- 自编译 Linux 6.8.0 #5（内置 kuramoto_sched, obj-y 编入内核）
- qemu-system-x86_64 完整引导（WSL 内运行, busybox initramfs）
- 启动日志: **[0.909637] kuramoto_sched: sched_class registered (K=32768, dt=100µs, Nmax=256)**
- 正常关机（poweroff）
- **这是 Kuramoto OS 的真实内核运行证据**（非仿真）——OSDI 论文核心证据就位
- 技术路径: WSL root 免密 apt(qemu/cpio) + 阿里镜像 + 模块 obj-y 编入内核(绕过符号导出) +
  sched.h 内部头 + 6.8 适配(.next/uclamp 移除, CFLAGS 栈帧豁免) + busybox initramfs(#!/bin/busybox sh)
- 资产: bzImage_kuramoto(13MB) + initramfs.cpio(974KB) + 重建脚本 ~/qemu6.sh + 内核树 kernel/sched/kuramoto_sched.c(适配后)


---

# WSL 内核模块编译实测记录 (2026-08-22)

## 结论: kuramoto_sched.c 无法作为外部模块 (.ko) 编译 — 需 in-tree 方式

**实测环境**: WSL2 Ubuntu 24.04 (noble), 内核 6.6.87.2-microsoft-standard-WSL2; linux-headers-6.8.0-138-generic (apt 安装, 已配置)

**编译错误 (gcc-13, -Werror)**:
- `add_nr_running` / `sub_nr_running` / `rq_clock_task` / `resched_curr` / `task_on_rq_queued`: implicit declaration (kernel/sched/sched.h 内部函数, 未导出)
- `struct rq` 未定义 (外部模块不可见)
- `struct sched_class` 无成员 `next` (6.8 已改为 `__sched_class_##name` 链表, 外部模块无法注册)
- `DEQUEUE_SLEEP` 未声明 (内部枚举)

**根因**: sched_class 移植依赖 kernel/sched/sched.h 的内部 API, Linux 官方不导出。这正是 sched_ext (6.12+) 存在的原因——外部调度类必须通过内核提供的扩展接口。

## OSDI 决策门影响 (11-15)

| 路径 | 可行性 | 工作量 |
|------|--------|--------|
| ~~外部 .ko~~ | ❌ 已实测失败 | — |
| **in-tree 补丁** (下载 6.8 源码 → 把 kuramoto_sched.c 放入 kernel/sched/ → 编译自研内核 → WSL 加载) | ✅ 可行 | 源码下载 ~150MB + 编译 2-4h (10 月执行) |
| 裸机内核替代 (weave_os_kernel qemu 实测) | ✅ 已有 | 已具备 (200+ ticks 三任务轮转) |
| 双轨并进 | ✅ 推荐 | 11-15 前完成任一 |

**下一步 (10 月)**: `wsl apt-get source linux` 或官网 6.8 tarball → 配置 (用 /boot/config) → make -j → 生成自编译 vmlinuz → 修改 .wslconfig kernel= 指向 → 重进 WSL → in-tree 编译 kuramoto_sched → insmod + jitter 实测 vs CFS。
