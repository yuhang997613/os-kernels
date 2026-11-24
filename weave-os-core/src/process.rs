//! 进程/线程管理 (PCB + ProcessManager) — weave_summer_os/kernel/process.py 移植

use std::collections::HashMap;
use std::time::{SystemTime, UNIX_EPOCH};

fn now_ns() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_nanos() as u64).unwrap_or(0)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
#[repr(i32)]
pub enum ProcessState {
    New = 0,
    Ready = 1,
    Running = 2,
    Blocked = 3,
    Sleeping = 4,
    Zombie = 5,
    Dead = 6,
    /// v4.0 新增: 量子协同等待 —— 等 QPU/纠缠资源, 不等经典 I/O。
    /// 来源: nostos/kernel/state.yaml (唯一权威)。改这里前先改 SSOT。
    QuantumWait = 7,
}

impl ProcessState {
    pub fn name(&self) -> &'static str {
        match self {
            ProcessState::New => "NEW",
            ProcessState::Ready => "READY",
            ProcessState::Running => "RUNNING",
            ProcessState::Blocked => "BLOCKED",
            ProcessState::Sleeping => "SLEEPING",
            ProcessState::Zombie => "ZOMBIE",
            ProcessState::Dead => "DEAD",
            ProcessState::QuantumWait => "QUANTUM_WAIT",
        }
    }
}

#[derive(Debug, Clone)]
pub struct Pcb {
    pub pid: u32,
    pub name: String,
    pub domain: String,
    pub priority: i64,
    pub state: ProcessState,
    pub ppid: u32,
    pub pcu_demand: u32,
    pub precision_b: u32,
    pub cmdline: String,
    pub exit_code: i64,
    pub cpu_time_ns: u64,
    pub created_at_ns: u64,
    pub started_at_ns: u64,
    pub exited_at_ns: u64,
}

impl Pcb {
    pub fn lifetime_ms(&self) -> f64 {
        let end = if self.exited_at_ns != 0 { self.exited_at_ns } else { now_ns() };
        (end.saturating_sub(self.created_at_ns)) as f64 / 1e6
    }
}

pub struct ProcessManager {
    next_pid: u32,
    table: HashMap<u32, Pcb>,
    by_name: HashMap<String, u32>,
    max_pids: usize,
    init_pid: u32,
}

impl ProcessManager {
    pub fn new(max_pids: usize) -> Self {
        let mut m = ProcessManager {
            next_pid: 1,
            table: HashMap::new(),
            by_name: HashMap::new(),
            max_pids,
            init_pid: 0,
        };
        // Python: _spawn("kthreadd", kernel) then _spawn("init", system)
        let _ = m.spawn_internal("kthreadd", "kernel", 0, None);
        let init = m.spawn_internal("init", "system", 0, None);
        m.init_pid = init.pid;
        m
    }

    fn spawn_internal(&mut self, name: &str, domain: &str, priority: i64, parent: Option<&Pcb>) -> Pcb {
        assert!(self.table.len() < self.max_pids, "PID space exhausted");
        let pid = self.next_pid;
        self.next_pid += 1;
        let ppid = parent.map(|p| p.pid).unwrap_or(0);
        let pcb = Pcb {
            pid,
            name: name.to_string(),
            domain: domain.to_string(),
            priority,
            state: ProcessState::Ready,
            ppid,
            pcu_demand: 8,
            precision_b: 8,
            cmdline: String::new(),
            exit_code: 0,
            cpu_time_ns: 0,
            created_at_ns: now_ns(),
            started_at_ns: 0,
            exited_at_ns: 0,
        };
        self.table.insert(pid, pcb.clone());
        self.by_name.insert(name.to_string(), pid);
        pcb
    }

    pub fn spawn(&mut self, name: &str, domain: &str, priority: i64, parent_pid: Option<u32>) -> Pcb {
        let parent = match parent_pid {
            Some(p) => self.table.get(&p).cloned(),
            None => self.table.get(&self.init_pid).cloned(),
        };
        self.spawn_internal(name, domain, priority, parent.as_ref())
    }

    pub fn get(&self, pid: u32) -> Option<&Pcb> {
        self.table.get(&pid)
    }

    pub fn get_mut(&mut self, pid: u32) -> Option<&mut Pcb> {
        self.table.get_mut(&pid)
    }

    pub fn lookup(&self, name: &str) -> Option<&Pcb> {
        self.by_name.get(name).and_then(|pid| self.table.get(pid))
    }

    pub fn init_pid(&self) -> u32 {
        self.init_pid
    }

    pub fn set_state(&mut self, pid: u32, state: ProcessState) {
        if let Some(p) = self.table.get_mut(&pid) {
            p.state = state;
            if state == ProcessState::Running && p.started_at_ns == 0 {
                p.started_at_ns = now_ns();
            } else if state == ProcessState::Zombie || state == ProcessState::Dead {
                p.exited_at_ns = now_ns();
            }
        }
    }

    pub fn kill(&mut self, pid: u32, exit_code: i64) -> bool {
        match self.table.get_mut(&pid) {
            Some(p) if p.state != ProcessState::Dead => {
                p.exit_code = exit_code;
                p.state = ProcessState::Zombie;
                true
            }
            _ => false,
        }
    }

    pub fn reap(&mut self, pid: u32) -> Option<Pcb> {
        if let Some(p) = self.table.get_mut(&pid) {
            if p.state == ProcessState::Zombie {
                p.state = ProcessState::Dead;
                return Some(p.clone());
            }
        }
        None
    }

    pub fn count(&self) -> usize {
        self.table.values().filter(|p| p.state != ProcessState::Dead).count()
    }

    pub fn list(&self) -> Vec<&Pcb> {
        self.table.values().filter(|p| p.state != ProcessState::Dead).collect()
    }

    pub fn ps_table(&self) -> String {
        let mut lines = vec!["  PID  PPID  PRI  STATE      DOMAIN    PCU  PREC  NAME".to_string()];
        for p in self.list() {
            lines.push(format!(
                "  {:<4} {:<4} {:<3}  {:<10} {:<8}  {:<3}  b={:<2}  {}",
                p.pid, p.ppid, p.priority, p.state.name(), p.domain, p.pcu_demand, p.precision_b, p.name
            ));
        }
        lines.join("\n")
    }
}