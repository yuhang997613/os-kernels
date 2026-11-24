//! serve — weave-os-core Rust 内核服务 (替换 weave_summer_os Python 内核层的宿主入口)
//!
//! 行协议 (stdin 一行一命令, stdout 一行一应答, key=value 风格):
//!   ping                              -> OK pong
//!   ps                                -> OK ps=<n> rows=<pid,name,state,...>
//!   spawn <name> <domain> <prio>      -> OK pid=<n>
//!   kill <pid>                        -> OK killed=1
//!   sched_alloc <pid> <demand> <pol>  -> OK pcus=<n> list=<a,b,..> policy=<POL>
//!   sched_release <pid>               -> OK released=<n>
//!   dispatch <nr> [args...]           -> OK ret=<v> err=<e> (args: int 或 str)
//!   mem_alloc <name> <size> <pid> [b] -> OK base=<hex> size=<n>
//!   mem_stats                         -> OK mb=<f> vmas=<n>
//!   meta_select <zone> <util> <qr> <ent> <pr>  -> OK policy=<POL> r=<f>
//!   meta_stats                        -> OK decisions=<n> counts=<..>
//!   exit                              退出服务
//!
//! Python 前端只需 subprocess 拉起本二进制并读写 stdin/stdout, 内核即 Rust 实现。
use std::collections::HashMap;
use std::io::{self, BufRead, Write};
use std::process::ExitCode;

use weave_os_core::ipc::IpcRouter;
use weave_os_core::memory::VirtualMemory;
use weave_os_core::process::ProcessManager;
use weave_os_core::scheduler::{KuramotoMetaScheduler, PcuScheduler, SchedulePolicy};
use weave_os_core::syscall::{Arg, SyscallDispatcher};

fn arg(s: &str) -> Arg {
    if let Ok(v) = s.parse::<i64>() {
        Arg::Int(v)
    } else {
        Arg::Str(s.to_string())
    }
}

fn policy(s: &str) -> SchedulePolicy {
    match s {
        "rr" | "round_robin" => SchedulePolicy::RoundRobin,
        "prio" | "priority" => SchedulePolicy::Priority,
        "entropy" => SchedulePolicy::EntropyAware,
        _ => SchedulePolicy::WaveMoe,
    }
}

fn main() -> ExitCode {
    let mut pm = ProcessManager::new(65536);
    let mut sched = PcuScheduler::new(64, SchedulePolicy::WaveMoe);
    let mut mm = VirtualMemory::new(48);
    let mut ipc = IpcRouter::new();
    let mut disp = SyscallDispatcher::new(pm, sched, mm, ipc);
    let mut meta = KuramotoMetaScheduler::new(4, 0.5, 0.001, 1.0);
    let stdin = io::stdin();
    let stdout = io::stdout();
    let mut out = stdout.lock();
    let _ = writeln!(out, "OK rust-core-serve v0.1 (weave-os-core, replacement of weave_summer_os python kernel)");
    let _ = out.flush();
    for line in stdin.lock().lines() {
        let line = match line {
            Ok(l) => l,
            Err(_) => break,
        };
        let line = line.trim().to_string();
        if line.is_empty() {
            continue;
        }
        let parts: Vec<&str> = line.split_whitespace().collect();
        let cmd = parts[0];
        let a = |i: usize| -> Option<&str> { parts.get(i).copied() };
        let reply: String = match cmd {
            "exit" => break,
            "ping" => "OK pong".to_string(),
            "ps" => {
                let rows: Vec<String> = disp
                    .pm
                    .list()
                    .iter()
                    .map(|p| format!("{}:{}:{}", p.pid, p.name, p.state.name()))
                    .collect();
                format!("OK ps={} rows={}", rows.len(), rows.join(","))
            }
            "spawn" => {
                let name = a(1).unwrap_or("proc");
                let domain = a(2).unwrap_or("user");
                let prio = a(3).and_then(|v| v.parse().ok()).unwrap_or(0);
                let p = disp.pm.spawn(name, domain, prio, None);
                format!("OK pid={} state={}", p.pid, p.state.name())
            }
            "kill" => {
                let pid = a(1).and_then(|v| v.parse().ok()).unwrap_or(0);
                let ok = disp.pm.kill(pid, 9);
                format!("OK killed={}", if ok { 1 } else { 0 })
            }
            "sched_alloc" => {
                let pid = a(1).and_then(|v| v.parse().ok()).unwrap_or(1);
                let demand = a(2).and_then(|v| v.parse().ok()).unwrap_or(8);
                let pol = policy(a(3).unwrap_or("wave_moe"));
                let d = disp.sched.alloc(pid, demand, Some(pol), 8, false);
                let list: Vec<String> = d.allocated_pcus.iter().map(|x| x.to_string()).collect();
                format!("OK pcus={} list={} policy={}", d.pcu_count(), list.join(","), d.policy.name())
            }
            "sched_release" => {
                let pid = a(1).and_then(|v| v.parse().ok()).unwrap_or(1);
                let n = disp.sched.release(pid);
                format!("OK released={} free={}", n, disp.sched.free_count())
            }
            "dispatch" => {
                let nr = a(1).and_then(|v| v.parse().ok()).unwrap_or(0);
                let args: Vec<Arg> = parts.iter().skip(2).map(|s| arg(s)).collect();
                let r = disp.dispatch(nr, &args);
                let payload = r.payload.clone().unwrap_or_default();
                format!("OK ret={} err={} payload={}", r.retval, r.err, payload)
            }
            "mem_alloc" => {
                let name = a(1).unwrap_or("vma");
                let size = a(2).and_then(|v| v.parse().ok()).unwrap_or(4096);
                let pid = a(3).and_then(|v| v.parse().ok()).unwrap_or(1);
                let b = a(4).and_then(|v| v.parse().ok()).unwrap_or(8);
                match disp.mm.alloc(name, size, pid, b, None, false, false) {
                    Ok(v) => format!("OK base=0x{:X} size={} zone=Z{}", v.base, v.size, v.zone as i32),
                    Err(e) => format!("ERR {}", e),
                }
            }
            "mem_stats" => format!("OK mb={:.4} vmas={}", disp.mm.total_alloc_mb(), disp.mm.vma_count()),
            "meta_select" => {
                let zone = a(1).and_then(|v| v.parse::<usize>().ok()).unwrap_or(0);
                let u = a(2).and_then(|v| v.parse().ok()).unwrap_or(0.5);
                let q = a(3).and_then(|v| v.parse().ok()).unwrap_or(0.1);
                let e = a(4).and_then(|v| v.parse().ok()).unwrap_or(0.5);
                let pr = a(5).and_then(|v| v.parse().ok()).unwrap_or(0.1);
                let pol = meta.select_policy(zone, u, q, e, pr);
                format!("OK policy={} r={:.4}", pol.name(), meta.coherence())
            }
            "meta_stats" => {
                let (n, counts) = meta.stats();
                let cs: Vec<String> = counts.iter().map(|(k, v)| format!("{}={}", k, v)).collect();
                format!("OK decisions={} r={:.4} counts={}", n, meta.coherence(), cs.join(","))
            }
            _ => format!("ERR unknown cmd: {}", cmd),
        };
        let _ = writeln!(out, "{}", reply);
        let _ = out.flush();
    }
    let _ = writeln!(out, "OK serve-exit");
    ExitCode::SUCCESS
}