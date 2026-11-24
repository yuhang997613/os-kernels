//! scenario — 固定场景输出 (与 Python 端 weave_summer_os 对照)
//! 运行: cargo run -p weave-os-core --bin scenario  (root workspace)
//!        python tools/os_core_scenario.py            (Python 对照)
use weave_os_core::ipc::IpcRouter;
use weave_os_core::memory::VirtualMemory;
use weave_os_core::process::{ProcessManager, ProcessState};
use weave_os_core::scheduler::{KuramotoMetaScheduler, PcuScheduler, SchedulePolicy};
use weave_os_core::syscall::{Arg, SyscallDispatcher};

fn main() {
    println!("=== weave-os-core scenario (Rust) ===");

    // 1. 进程生命周期
    let mut pm = ProcessManager::new(65536);
    let p = pm.spawn("scenario_proc", "user", 0, None);
    println!("spawn pid={} state={}", p.pid, p.state.name());
    pm.set_state(p.pid, ProcessState::Running);
    pm.kill(p.pid, 3);
    println!("after kill state={}", pm.get(p.pid).unwrap().state.name());
    pm.reap(p.pid);
    println!("after reap state={} count={}", pm.get(p.pid).unwrap().state.name(), pm.count());
    println!("ps:\n{}", pm.ps_table());

    // 2. 调度器: 三种策略分配序列
    for (policy, tag) in [
        (SchedulePolicy::WaveMoe, "WAVE_MOE"),
        (SchedulePolicy::EntropyAware, "ENTROPY_AWARE"),
        (SchedulePolicy::RoundRobin, "ROUND_ROBIN"),
    ] {
        let mut sched = PcuScheduler::new(64, policy);
        let d1 = sched.alloc(1, 8, None, 8, false);
        let d2 = sched.alloc(2, 16, None, 8, false);
        let free_after = sched.free_count();
        let n = sched.release(1);
        println!("sched[{}] d1={} d2={} free_after2={} released1={} free={}",
            tag,
            d1.allocated_pcus.iter().map(|x| x.to_string()).collect::<Vec<_>>().join(","),
            d2.allocated_pcus.iter().map(|x| x.to_string()).collect::<Vec<_>>().join(","),
            free_after,
            n,
            sched.free_count()
        );
    }

    // 3. 内存 VMA
    let mut mm = VirtualMemory::new(48);
    let a = mm.alloc("code", 8192, 1, 8, None, false, false).unwrap();
    let b = mm.alloc("heap", 4096, 1, 12, None, false, false).unwrap();
    println!("vma code base=0x{:X} size={} zone=Z{}", a.base, a.size, a.zone as i32);
    println!("vma heap base=0x{:X} size={} b={} zone=Z{}", b.base, b.size, b.precision_b, b.zone as i32);
    println!("total_mb={:.4}", mm.total_alloc_mb());
    mm.free("code");
    println!("after free code: vmas={}", mm.vma_count());

    // 4. IPC 波场通道
    let mut ipc = IpcRouter::new();
    ipc.create_channel("ch", 8);
    let psi = vec![(1.0f32, 1.0f32), (2.0, 0.0), (3.0, -1.0)];
    let ok = ipc.send("ch", 1, 2, &psi, 1);
    let msg = ipc.recv("ch");
    println!("ipc send={} recv_sender={} recv_coherence={:.4} lanes={} depth_used={}",
        if ok { 1 } else { 0 },
        msg.as_ref().map(|m| m.header.sender_pid).unwrap_or(0),
        msg.as_ref().map(|m| m.header.coherence).unwrap_or(0.0),
        msg.as_ref().map(|m| m.psi.len()).unwrap_or(0),
        ipc.channel("ch").map(|c| c.size()).unwrap_or(0),
    );

    // 5. syscall 场景
    let mut d = SyscallDispatcher::new(
        ProcessManager::new(65536),
        PcuScheduler::new(64, SchedulePolicy::WaveMoe),
        VirtualMemory::new(48),
        IpcRouter::new(),
    );
    let r = d.dispatch(2, &[Arg::Str("child".into()), Arg::Str("user".into()), Arg::Int(0)]);
    println!("sys fork ret={}", r.retval);
    let child = r.retval;
    let r = d.dispatch(3, &[Arg::Int(child), Arg::Str("/bin/scen".into())]);
    println!("sys exec ret={}", r.retval);
    let r = d.dispatch(6, &[Arg::Int(child), Arg::Int(9)]);
    println!("sys kill ret={}", r.retval);
    let r = d.dispatch(4, &[Arg::Int(child)]);
    println!("sys wait ret={}", r.retval);
    let r = d.dispatch(7, &[Arg::Int(d.pm.init_pid() as i64), Arg::Int(5)]);
    println!("sys nice ret={}", r.retval);
    let r = d.dispatch(10, &[Arg::Int(4096), Arg::Int(1)]);
    println!("sys brk ret>0:{}", r.retval > 0);
    let r = d.dispatch(40, &[Arg::Int(1), Arg::Int(4)]);
    println!("sys pcu_alloc ret={}", r.retval);
    let r = d.dispatch(42, &[Arg::Int(1), Arg::Int(12)]);
    println!("sys quant_set ret={}", r.retval);
    let r = d.dispatch(50, &[Arg::Str("kchan".into()), Arg::Int(8)]);
    println!("sys ipc_create ret={}", r.retval);
    let r = d.dispatch(51, &[Arg::Str("kchan".into()), Arg::Int(1), Arg::Int(2), Arg::Psi(vec![(0.5, 0.5)])]);
    println!("sys ipc_send ret={}", r.retval);
    let r = d.dispatch(52, &[Arg::Str("kchan".into())]);
    println!("sys ipc_recv ret={} payload={:?}", r.retval, r.payload);
    let r = d.dispatch(100, &[Arg::Int(1)]);
    println!("sys yield_kuramoto ret={} err={} (ENOSYS w/o chrono)", r.retval, r.err);
    println!("registered syscalls={}", d.count());

    // 6. Kuramoto 元调度器
    let mut meta = KuramotoMetaScheduler::new(4, 0.5, 0.001, 1.0);
    for i in 0..50 {
        meta.select_policy(0, 0.5 + 0.01 * (i as f64), 0.2, 0.5, 0.1);
        meta.select_policy(1, 0.5, 0.1, 0.6, 0.2);
        meta.select_policy(2, 0.7, 0.3, 0.4, 0.1);
        meta.select_policy(3, 0.4, 0.0, 0.7, 0.3);
    }
    let (n, counts) = meta.stats();
    println!("meta decisions={} r={:.4} counts={:?}", n, meta.coherence(), counts);
    let (gpol, gconf) = meta.recommend_global_policy();
    println!("meta global_policy={} conf={:.4}", gpol.name(), gconf);
}