//! weave-os-core — Weave Summer OS 内核核心 (Rust 原生实现)
//!
//! weave_summer_os/kernel (Python) 的语义对齐移植:
//!   process   — PCB/ProcessManager/ProcessState 状态机
//!   memory    — 48-bit 虚拟地址空间 + VMA 段管理
//!   scheduler — PCU 全域调度 (WAVE_MOE/RR/PRIORITY/ENTROPY_AWARE) + Kuramoto 元调度
//!   ipc       — 波场消息通道 (psi 复数向量) + 集中路由
//!   syscall   — 微内核系统调用表 + 分发器
//!   mt        — MT19937 (CPython random.seed 逐位对齐, Kuramoto 元调度种子)
//!
//! 对照测试: tests/test_kernel.py (Python) ↔ weave-os-core 单元测试 + scenario 输出对比。

pub mod ipc;
pub mod mt;
pub mod memory;
pub mod process;
pub mod scheduler;
pub mod syscall;