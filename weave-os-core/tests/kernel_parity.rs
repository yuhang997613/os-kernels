//! 行为对齐测试 — 对应 weave_summer_os/tests/test_kernel.py 的 14 项
use weave_os_core::ipc::{IpcRouter, Psi};
use weave_os_core::memory::{NumaZone, VirtualMemory};
use weave_os_core::process::{ProcessManager, ProcessState};
use weave_os_core::scheduler::{KuramotoMetaScheduler, PcuScheduler, SchedulePolicy};
use weave_os_core::syscall::{Arg, SyscallDispatcher};

fn new_dispatcher() -> SyscallDispatcher {
    SyscallDispatcher::new(
        ProcessManager::new(65536),
        PcuScheduler::new(64, SchedulePolicy::WaveMoe),
        VirtualMemory::new(48),
        IpcRouter::new(),
    )
}

#[test]
fn test_process_lifecycle() {
    let mut pm = ProcessManager::new(65536);
    let p = pm.spawn("test_proc", "user", 0, None);
    assert!(p.pid > 0);
    assert_eq!(p.state, ProcessState::Ready);
    pm.set_state(p.pid, ProcessState::Running);
    assert_eq!(pm.get(p.pid).unwrap().state, ProcessState::Running);
    assert!(pm.kill(p.pid, 0));
    assert_eq!(pm.get(p.pid).unwrap().state, ProcessState::Zombie);
    assert!(pm.reap(p.pid).is_some());
    assert_eq!(pm.get(p.pid).unwrap().state, ProcessState::Dead);
}

#[test]
fn test_scheduler_policies() {
    for (policy, name) in [
        (SchedulePolicy::WaveMoe, "WAVE_MOE"),
        (SchedulePolicy::EntropyAware, "ENTROPY_AWARE"),
        (SchedulePolicy::RoundRobin, "ROUND_ROBIN"),
        (SchedulePolicy::Priority, "PRIORITY"),
    ] {
        let mut sched = PcuScheduler::new(64, policy);
        let d = sched.alloc(1, 8, None, 8, false);
        assert_eq!(d.pcu_count(), 8);
        assert_eq!(d.policy, policy);
        let _ = name;
        let n = sched.release(1);
        assert_eq!(n, 8);
        assert_eq!(sched.free_count(), 64);
    }
}

#[test]
fn test_memory_vma() {
    let mut mm = VirtualMemory::new(48);
    let vma = mm.alloc("test", 8192, 1, 8, None, false, false).unwrap();
    assert!(vma.base > 0);
    assert_eq!(vma.size, 8192);
    let _z: NumaZone = vma.zone;
    assert!(mm.free("test"));
}

#[test]
fn test_ipc_send_recv() {
    let mut ipc = IpcRouter::new();
    ipc.create_channel("ch", 8);
    let psi: Psi = vec![(1.0, 1.0), (2.0, 0.0), (3.0, -1.0)];
    assert!(ipc.send("ch", 1, 2, &psi, 1));
    let msg = ipc.recv("ch").expect("message");
    assert_eq!(msg.header.sender_pid, 1);
    assert_eq!(msg.header.receiver_pid, 2);
    // coherence = mean(|psi|) ~ (1.414+2+3.162)/3 = 2.192
    assert!((msg.header.coherence - 2.192).abs() < 0.01);
}

#[test]
fn test_syscall_dispatch() {
    let mut d = new_dispatcher();
    let r = d.dispatch(40, &[Arg::Int(1), Arg::Int(4)]); // SYS_PCU_ALLOC
    assert_eq!(r.retval, 4);
    let r = d.dispatch(42, &[Arg::Int(1), Arg::Int(12)]); // SYS_QUANT_SET
    assert_eq!(r.retval, 12);
}

#[test]
fn test_syscall_22_registered() {
    let d = new_dispatcher();
    assert!(d.count() >= 22, "registered={}", d.count());
}

#[test]
fn test_syscall_process_control() {
    let mut d = new_dispatcher();
    // SYS_FORK
    let r = d.dispatch(2, &[Arg::Str("child".into()), Arg::Str("user".into()), Arg::Int(0)]);
    assert!(r.retval > 0);
    let child_pid = r.retval;
    // SYS_EXEC
    let r = d.dispatch(3, &[Arg::Int(child_pid), Arg::Str("/bin/test".into())]);
    assert_eq!(r.retval, 0);
    // SYS_KILL
    let r = d.dispatch(6, &[Arg::Int(child_pid), Arg::Int(9)]);
    assert_eq!(r.retval, 1);
    // SYS_WAIT
    let r = d.dispatch(4, &[Arg::Int(child_pid)]);
    assert_eq!(r.retval, 9);
    // SYS_NICE on init
    let r = d.dispatch(7, &[Arg::Int(d.pm.init_pid() as i64), Arg::Int(5)]);
    assert_eq!(r.retval, 5);
}

#[test]
fn test_syscall_memory() {
    let mut d = new_dispatcher();
    let r = d.dispatch(10, &[Arg::Int(4096), Arg::Int(1)]); // SYS_BRK
    assert!(r.retval > 0);
}

#[test]
fn test_syscall_file_stubs() {
    let mut d = new_dispatcher();
    let r = d.dispatch(20, &[Arg::Str("/tmp/test.txt".into()), Arg::Int(0)]); // OPEN
    assert!(r.retval >= 3);
    let fd = r.retval;
    let r = d.dispatch(23, &[Arg::Int(fd), Arg::Bytes(b"hello".to_vec())]); // WRITE
    assert_eq!(r.retval, 5);
    let r = d.dispatch(24, &[Arg::Int(fd), Arg::Int(0), Arg::Int(0)]); // LSEEK
    assert_eq!(r.retval, 0);
    let r = d.dispatch(25, &[Arg::Str("/tmp/test.txt".into())]); // STAT
    assert_eq!(r.retval, 0);
    assert!(r.payload.unwrap_or_default().contains("/tmp/test.txt"));
    let r = d.dispatch(21, &[Arg::Int(fd)]); // CLOSE
    assert_eq!(r.retval, 1);
}

#[test]
fn test_kuramoto_meta_scheduler_self_test() {
    // Python KuramotoMetaScheduler.self_test 的结构等价项
    let mut meta = KuramotoMetaScheduler::new(4, 1.0, 0.001, 1.0);
    // phase -> policy 映射 (pi/2 分界)
    assert_eq!(meta.phase_to_policy_for_test(0.1), SchedulePolicy::WaveMoe);
    assert_eq!(meta.phase_to_policy_for_test(std::f64::consts::FRAC_PI_2 + 0.1), SchedulePolicy::RoundRobin);
    assert_eq!(meta.phase_to_policy_for_test(std::f64::consts::PI + 0.1), SchedulePolicy::Priority);
    assert_eq!(meta.phase_to_policy_for_test(3.0 * std::f64::consts::FRAC_PI_2 + 0.1), SchedulePolicy::EntropyAware);
    let r0 = meta.coherence();
    assert!((0.0..=1.0).contains(&r0));
    // FIX-K8: the old assertion was `r_final >= r0 - 0.15`, i.e. it allowed
    // coherence to *drop* by 0.15 while the surrounding comment claimed
    // convergence.  Tighten it to match the Python self_test: r must
    // increase after 400 decisions, and must exceed 0.9 after 4000.
    for _ in 0..100 {
        meta.select_policy(0, 0.6, 0.2, 0.5, 0.1);
        meta.select_policy(1, 0.5, 0.1, 0.6, 0.2);
        meta.select_policy(2, 0.7, 0.3, 0.4, 0.1);
        meta.select_policy(3, 0.4, 0.0, 0.7, 0.3);
    }
    let r_final = meta.coherence();
    assert!(r_final > r0, "coherence did not increase: r0={} r_final={}", r0, r_final);
    for _ in 0..900 {
        meta.select_policy(0, 0.6, 0.2, 0.5, 0.1);
        meta.select_policy(1, 0.5, 0.1, 0.6, 0.2);
        meta.select_policy(2, 0.7, 0.3, 0.4, 0.1);
        meta.select_policy(3, 0.4, 0.0, 0.7, 0.3);
    }
    let r_4000 = meta.coherence();
    assert!(r_4000 > 0.9, "no convergence after 4000 decisions: {}", r_4000);
    assert!(r_4000 > r_final);
    // 100 + 900 rounds × 4 zones = 4000 decisions (was 400 before FIX-K8).
    let (n, counts) = meta.stats();
    assert_eq!(n, 4000);
    let total: u64 = counts.values().sum();
    assert_eq!(total, 4000);
    // ENTROPY_AWARE only shows up once the population has locked; at 400
    // decisions it was never selected at all.
    assert!(counts["ENTROPY_AWARE"] > 0);
    // NEURO_WAVE is deliberately unreachable from phase_to_policy() — it has
    // to be chosen explicitly by the PCU scheduler.
    assert_eq!(counts["NEURO_WAVE"], 0);
    let (policy, conf) = meta.recommend_global_policy();
    assert!((0.0..=1.0).contains(&conf));
    let _ = policy;
}