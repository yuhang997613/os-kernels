//! 系统调用表 + 分发器 — weave_summer_os/kernel/syscall.py 移植
use crate::ipc::{IpcRouter, Psi};
use crate::memory::VirtualMemory;
use crate::process::{ProcessManager, ProcessState};
use crate::scheduler::PcuScheduler;
use std::collections::{HashMap, VecDeque};
use std::time::{SystemTime, UNIX_EPOCH};

fn now_ns() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_nanos() as u64).unwrap_or(0)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(i32)]
pub enum SyscallNumber {
    Exit = 1, Fork = 2, Exec = 3, Wait = 4, Getpid = 5, Kill = 6, Nice = 7,
    Brk = 10, Mmap = 11, Munmap = 12,
    Open = 20, Close = 21, Read = 22, Write = 23, Lseek = 24, Stat = 25,
    Socket = 30, Connect = 31, Send = 32, Recv = 33,
    PcuAlloc = 40, PcuFree = 41, QuantSet = 42,
    IpcCreate = 50, IpcSend = 51, IpcRecv = 52,
    QtmProbe = 60, QtmApply = 61,
    Uptime = 90, PcuStats = 91, MemStats = 92,
    YieldKuramoto = 100, SetPhaseCoupling = 101, InjectForce = 102,
    GetOrderParam = 103, RegisterOscillator = 104, SetPhaseAffinity = 105,
    SecHmac = 120, SecIntent = 121, SecFilter = 122,
    PqcKem = 123, PqcSign = 124, QkdDetect = 125,
    Unknown(i32),
}
impl SyscallNumber {
    pub fn from_i32(v: i32) -> SyscallNumber {
        match v {
            1 => SyscallNumber::Exit, 2 => SyscallNumber::Fork, 3 => SyscallNumber::Exec,
            4 => SyscallNumber::Wait, 5 => SyscallNumber::Getpid, 6 => SyscallNumber::Kill,
            7 => SyscallNumber::Nice, 10 => SyscallNumber::Brk, 11 => SyscallNumber::Mmap,
            12 => SyscallNumber::Munmap, 20 => SyscallNumber::Open, 21 => SyscallNumber::Close,
            22 => SyscallNumber::Read, 23 => SyscallNumber::Write, 24 => SyscallNumber::Lseek,
            25 => SyscallNumber::Stat, 30 => SyscallNumber::Socket, 31 => SyscallNumber::Connect,
            32 => SyscallNumber::Send, 33 => SyscallNumber::Recv, 40 => SyscallNumber::PcuAlloc,
            41 => SyscallNumber::PcuFree, 42 => SyscallNumber::QuantSet, 50 => SyscallNumber::IpcCreate,
            51 => SyscallNumber::IpcSend, 52 => SyscallNumber::IpcRecv, 60 => SyscallNumber::QtmProbe,
            61 => SyscallNumber::QtmApply, 90 => SyscallNumber::Uptime, 91 => SyscallNumber::PcuStats,
            92 => SyscallNumber::MemStats, 100 => SyscallNumber::YieldKuramoto,
            101 => SyscallNumber::SetPhaseCoupling, 102 => SyscallNumber::InjectForce,
            103 => SyscallNumber::GetOrderParam, 104 => SyscallNumber::RegisterOscillator,
            105 => SyscallNumber::SetPhaseAffinity, 120 => SyscallNumber::SecHmac,
            121 => SyscallNumber::SecIntent, 122 => SyscallNumber::SecFilter,
            123 => SyscallNumber::PqcKem, 124 => SyscallNumber::PqcSign,
            125 => SyscallNumber::QkdDetect,
            other => SyscallNumber::Unknown(other),
        }
    }
    pub fn name(&self) -> String { format!("{:?}", self) }
}

#[derive(Debug, Clone)]
pub enum Arg {
    Int(i64),
    Str(String),
    Bytes(Vec<u8>),
    Psi(Psi),
}
impl Arg {
    pub fn as_i64(&self) -> i64 {
        match self { Arg::Int(v) => *v, _ => 0 }
    }
    pub fn as_str(&self) -> String {
        match self { Arg::Str(s) => s.clone(), _ => String::new() }
    }
    pub fn as_bytes(&self) -> Vec<u8> {
        match self { Arg::Bytes(b) => b.clone(), _ => Vec::new() }
    }
    pub fn as_psi(&self) -> Psi {
        match self { Arg::Psi(p) => p.clone(), _ => Vec::new() }
    }
}

#[derive(Debug, Clone)]
pub struct SyscallResult {
    pub nr: SyscallNumber,
    pub retval: i64,
    pub err: i64,
    pub payload: Option<String>,
}
impl SyscallResult {
    pub fn ok(nr: SyscallNumber, retval: i64) -> Self {
        SyscallResult { nr, retval, err: 0, payload: None }
    }
    pub fn errno(nr: SyscallNumber, retval: i64, err: i64) -> Self {
        SyscallResult { nr, retval, err, payload: None }
    }
    pub fn payload(nr: SyscallNumber, retval: i64, payload: String) -> Self {
        SyscallResult { nr, retval, err: 0, payload: Some(payload) }
    }
}

pub struct FdEntry { pub path: String, pub flags: i64, pub pos: i64, pub size: i64 }

/// FIX-K6: in-process loopback socket.
///
/// `addr` is the mailbox this socket receives on; `peer` is where send()
/// delivers. Two sockets pointed at the same address form a channel — a
/// real, deterministic, testable transport, not a placeholder.
#[derive(Debug, Clone)]
pub struct Socket {
    pub addr: String,
    pub peer: String,
    pub connected: bool,
}

/// FIX-K6: quantum telemetry backend.
///
/// weave-os-core carries no quantum state of its own, so it cannot honestly
/// answer SYS_QTM_PROBE / SYS_QTM_APPLY by itself. Supply an implementation
/// via `set_qtm_backend()` (the Python kernel wires
/// `weave_summer_os.drivers.qtm_driver.QTMDriver`).  With no backend the two
/// calls return ENOSYS(38) *explicitly* — they are now present in the table
/// instead of being silently absent, which is what made the numbers look
/// implemented when they were not.
pub trait QtmBackend {
    fn probe(&self) -> String;
    fn apply(&mut self, qid: u32, gate: &str) -> bool;
}

pub struct SyscallDispatcher {
    pub pm: ProcessManager,
    pub sched: PcuScheduler,
    pub mm: VirtualMemory,
    pub ipc: IpcRouter,
    handlers: HashMap<i32, Box<dyn Fn(&mut SyscallDispatcher, &[Arg]) -> SyscallResult>>,
    stats: HashMap<String, u64>,
    fds: HashMap<i64, FdEntry>,
    /// FIX-K7: path -> real file content, so write/read/stat form a loop.
    files: HashMap<String, Vec<u8>>,
    /// FIX-K6: socket descriptor -> socket state.
    sockets: HashMap<i64, Socket>,
    /// FIX-K6: address -> byte mailbox.
    mailboxes: HashMap<String, VecDeque<u8>>,
    next_sd: i64,
    qtm: Option<Box<dyn QtmBackend>>,
    next_fd: i64,
}
impl SyscallDispatcher {
    pub fn new(pm: ProcessManager, sched: PcuScheduler, mm: VirtualMemory, ipc: IpcRouter) -> Self {
        let mut d = SyscallDispatcher {
            pm, sched, mm, ipc,
            handlers: HashMap::new(),
            stats: HashMap::new(),
            fds: HashMap::new(),
            files: HashMap::new(),
            sockets: HashMap::new(),
            mailboxes: HashMap::new(),
            next_sd: 1,
            qtm: None,
            next_fd: 3,
        };
        d.register_all();
        d
    }
    fn reg(&mut self, nr: i32, h: impl Fn(&mut SyscallDispatcher, &[Arg]) -> SyscallResult + 'static) {
        self.handlers.insert(nr, Box::new(h));
    }
    fn register_all(&mut self) {
        self.reg(1, |d, a| d.sys_exit(a));
        self.reg(2, |d, a| d.sys_fork(a));
        self.reg(3, |d, a| d.sys_exec(a));
        self.reg(4, |d, a| d.sys_wait(a));
        self.reg(5, |d, a| d.sys_getpid(a));
        self.reg(6, |d, a| d.sys_kill(a));
        self.reg(7, |d, a| d.sys_nice(a));
        self.reg(10, |d, a| d.sys_brk(a));
        self.reg(11, |d, a| d.sys_mmap(a));
        self.reg(12, |d, a| d.sys_munmap(a));
        self.reg(20, |d, a| d.sys_open(a));
        self.reg(21, |d, a| d.sys_close(a));
        // FIX-K7: 22 was a hardcoded "return 0 bytes, always"; it now goes
        // through the same real fd buffer as the Python kernel.
        self.reg(22, |d, a| d.sys_read(a));
        self.reg(23, |d, a| d.sys_write(a));
        self.reg(24, |d, a| d.sys_lseek(a));
        self.reg(25, |d, a| d.sys_stat(a));
        // FIX-K6: socket family — defined in SyscallNumber but never
        // registered, so every call fell through to ENOSYS.
        self.reg(30, |d, a| d.sys_socket(a));
        self.reg(31, |d, a| d.sys_connect(a));
        self.reg(32, |d, a| d.sys_send(a));
        self.reg(33, |d, a| d.sys_recv(a));
        // FIX-K6: quantum telemetry — same problem.
        self.reg(60, |d, a| d.sys_qtm_probe(a));
        self.reg(61, |d, a| d.sys_qtm_apply(a));
        self.reg(40, |d, a| d.sys_pcu_alloc(a));
        self.reg(41, |d, a| d.sys_pcu_free(a));
        self.reg(42, |d, a| d.sys_quant_set(a));
        self.reg(50, |d, a| d.sys_ipc_create(a));
        self.reg(51, |d, a| d.sys_ipc_send(a));
        self.reg(52, |d, a| d.sys_ipc_recv(a));
        self.reg(90, |d, _a| d.sys_uptime());
        self.reg(91, |d, _a| d.sys_pcu_stats());
        self.reg(92, |d, _a| d.sys_mem_stats());
        for nr in [100i32, 101, 102, 103, 104, 105] {
            let n = nr;
            self.reg(nr, move |_d, _a| SyscallResult::errno(SyscallNumber::from_i32(n), -1, 38));
        }
        for nr in [120i32, 121, 122, 123, 124, 125] {
            let n = nr;
            self.reg(nr, move |_d, _a| SyscallResult::errno(SyscallNumber::from_i32(n), -1, 38));
        }
    }
    pub fn count(&self) -> usize { self.handlers.len() }
    pub fn has(&self, nr: i32) -> bool { self.handlers.contains_key(&nr) }
    pub fn dispatch(&mut self, nr: i32, args: &[Arg]) -> SyscallResult {
        let name = SyscallNumber::from_i32(nr).name();
        *self.stats.entry(name).or_insert(0) += 1;
        match self.handlers.remove(&nr) {
            Some(h) => {
                let r = h(self, args);
                self.handlers.insert(nr, h);
                r
            }
            None => SyscallResult::errno(SyscallNumber::from_i32(nr), -1, 38),
        }
    }
    pub fn call_stats(&self) -> HashMap<String, u64> { self.stats.clone() }

    fn sys_exit(&mut self, a: &[Arg]) -> SyscallResult {
        let pid = a.first().map(|x| x.as_i64()).unwrap_or(0) as u32;
        let code = a.get(1).map(|x| x.as_i64()).unwrap_or(0);
        self.pm.kill(pid, code);
        SyscallResult::ok(SyscallNumber::Exit, code)
    }
    fn sys_getpid(&mut self, a: &[Arg]) -> SyscallResult {
        let name = a.first().map(|x| x.as_str()).unwrap_or_else(|| "self".to_string());
        let pid = self.pm.lookup(&name).map(|p| p.pid as i64).unwrap_or(-1);
        SyscallResult::ok(SyscallNumber::Getpid, pid)
    }
    fn sys_fork(&mut self, a: &[Arg]) -> SyscallResult {
        let name = a.get(0).map(|x| x.as_str()).unwrap_or_default();
        let domain = a.get(1).map(|x| x.as_str()).unwrap_or_else(|| "user".to_string());
        let priority = a.get(2).map(|x| x.as_i64()).unwrap_or(0);
        let p = self.pm.spawn(&name, &domain, priority, None);
        SyscallResult::ok(SyscallNumber::Fork, p.pid as i64)
    }
    fn sys_exec(&mut self, a: &[Arg]) -> SyscallResult {
        let pid = a.get(0).map(|x| x.as_i64()).unwrap_or(0) as u32;
        let cmdline = a.get(1).map(|x| x.as_str()).unwrap_or_default();
        match self.pm.get_mut(pid) {
            Some(p) => {
                p.cmdline = cmdline;
                p.state = ProcessState::Ready;
                SyscallResult::ok(SyscallNumber::Exec, 0)
            }
            None => SyscallResult::errno(SyscallNumber::Exec, -1, 3),
        }
    }
    fn sys_wait(&mut self, a: &[Arg]) -> SyscallResult {
        let pid = a.get(0).map(|x| x.as_i64()).unwrap_or(0) as u32;
        match self.pm.get(pid) {
            None => SyscallResult::errno(SyscallNumber::Wait, -1, 3),
            Some(p) if p.state == ProcessState::Zombie || p.state == ProcessState::Dead => {
                let code = p.exit_code;
                self.pm.reap(pid);
                SyscallResult::ok(SyscallNumber::Wait, code)
            }
            Some(_) => SyscallResult::ok(SyscallNumber::Wait, 0),
        }
    }
    fn sys_kill(&mut self, a: &[Arg]) -> SyscallResult {
        let pid = a.get(0).map(|x| x.as_i64()).unwrap_or(0) as u32;
        let sig = a.get(1).map(|x| x.as_i64()).unwrap_or(9);
        let ok = self.pm.kill(pid, sig);
        if ok { SyscallResult::ok(SyscallNumber::Kill, 1) } else { SyscallResult::errno(SyscallNumber::Kill, 0, 3) }
    }
    fn sys_nice(&mut self, a: &[Arg]) -> SyscallResult {
        let pid = a.get(0).map(|x| x.as_i64()).unwrap_or(0) as u32;
        let inc = a.get(1).map(|x| x.as_i64()).unwrap_or(0);
        match self.pm.get_mut(pid) {
            Some(p) => { p.priority += inc; SyscallResult::ok(SyscallNumber::Nice, p.priority) }
            None => SyscallResult::errno(SyscallNumber::Nice, -1, 3),
        }
    }
    fn sys_brk(&mut self, a: &[Arg]) -> SyscallResult {
        let size = a.get(0).map(|x| x.as_i64()).unwrap_or(0).max(0) as u64;
        let pid = a.get(1).map(|x| x.as_i64()).unwrap_or(0) as u32;
        let name = format!("heap_{}", pid);
        match self.mm.alloc(&name, size, pid, 8, None, false, false) {
            Ok(v) => SyscallResult::ok(SyscallNumber::Brk, v.base as i64),
            Err(_) => SyscallResult::errno(SyscallNumber::Brk, -1, 12),
        }
    }
    fn sys_mmap(&mut self, a: &[Arg]) -> SyscallResult {
        let name = a.get(0).map(|x| x.as_str()).unwrap_or_default();
        let size = a.get(1).map(|x| x.as_i64()).unwrap_or(0).max(0) as u64;
        let pid = a.get(2).map(|x| x.as_i64()).unwrap_or(0) as u32;
        let b = a.get(3).map(|x| x.as_i64()).unwrap_or(8) as u32;
        match self.mm.alloc(&name, size, pid, b, None, false, false) {
            Ok(v) => SyscallResult::ok(SyscallNumber::Mmap, v.base as i64),
            Err(e) => SyscallResult::errno(SyscallNumber::Mmap, -1, 12).with_payload(e),
        }
    }
    fn sys_munmap(&mut self, a: &[Arg]) -> SyscallResult {
        let name = a.get(0).map(|x| x.as_str()).unwrap_or_default();
        let ok = self.mm.free(&name);
        SyscallResult::ok(SyscallNumber::Munmap, if ok { 1 } else { 0 })
    }
    fn sys_open(&mut self, a: &[Arg]) -> SyscallResult {
        let path = a.get(0).map(|x| x.as_str()).unwrap_or_default();
        let flags = a.get(1).map(|x| x.as_i64()).unwrap_or(0);
        let fd = self.next_fd;
        self.next_fd += 1;
        // FIX-K7: back the fd with a real content buffer keyed by path.
        self.files.entry(path.clone()).or_default();
        self.fds.insert(fd, FdEntry { path, flags, pos: 0, size: 0 });
        SyscallResult::ok(SyscallNumber::Open, fd)
    }
    fn sys_close(&mut self, a: &[Arg]) -> SyscallResult {
        let fd = a.get(0).map(|x| x.as_i64()).unwrap_or(-1);
        let ok = self.fds.remove(&fd).is_some();
        SyscallResult::ok(SyscallNumber::Close, if ok { 1 } else { 0 })
    }
    fn sys_write(&mut self, a: &[Arg]) -> SyscallResult {
        // FIX-K7: the old body returned data.len() and threw the data away,
        // so SYS_READ could never observe anything.
        let fd = a.first().map(|x| x.as_i64()).unwrap_or(-1);
        let data = a.get(1).map(|x| x.as_bytes()).unwrap_or_default();
        let path = match self.fds.get(&fd) {
            Some(e) => e.path.clone(),
            None => return SyscallResult::errno(SyscallNumber::Write, -1, 9), // EBADF
        };
        let pos = self.fds.get(&fd).map(|e| e.pos.max(0) as usize).unwrap_or(0);
        let end = pos + data.len();
        let new_len = {
            let buf = self.files.entry(path.clone()).or_default();
            if buf.len() < end { buf.resize(end, 0); }
            buf.len()
        };
        self.files.get_mut(&path).unwrap()[pos..end].copy_from_slice(&data);
        if let Some(e) = self.fds.get_mut(&fd) { e.pos = end as i64; e.size = new_len as i64; }
        SyscallResult::ok(SyscallNumber::Write, data.len() as i64)
    }
    fn sys_read(&mut self, a: &[Arg]) -> SyscallResult {
        // FIX-K7: was a hardcoded empty payload.
        // NOTE: Rust's SyscallResult.payload is a String, so bytes are
        // returned hex-encoded; the Python kernel returns raw bytes.
        let fd = a.first().map(|x| x.as_i64()).unwrap_or(-1);
        let count = a.get(1).map(|x| x.as_i64()).unwrap_or(-1);
        let (path, pos) = match self.fds.get(&fd) {
            Some(e) => (e.path.clone(), e.pos.max(0) as usize),
            None => return SyscallResult::errno(SyscallNumber::Read, -1, 9), // EBADF
        };
        let buf = self.files.get(&path).cloned().unwrap_or_default();
        let end = if count < 0 { buf.len() } else { (pos + count as usize).min(buf.len()) };
        let chunk: Vec<u8> = if pos < end { buf[pos..end].to_vec() } else { Vec::new() };
        if let Some(e) = self.fds.get_mut(&fd) { e.pos = end as i64; }
        let hex: String = chunk.iter().map(|b| format!("{:02x}", b)).collect();
        SyscallResult::payload(SyscallNumber::Read, chunk.len() as i64, hex)
    }
    fn sys_lseek(&mut self, a: &[Arg]) -> SyscallResult {
        let fd = a.get(0).map(|x| x.as_i64()).unwrap_or(-1);
        let offset = a.get(1).map(|x| x.as_i64()).unwrap_or(0);
        let whence = a.get(2).map(|x| x.as_i64()).unwrap_or(0);
        let entry = match self.fds.get_mut(&fd) {
            Some(e) => e,
            None => return SyscallResult::errno(SyscallNumber::Lseek, -1, 9),
        };
        match whence {
            0 => entry.pos = offset,
            1 => entry.pos += offset,
            2 => entry.pos = (entry.size + offset).max(0),
            _ => {}
        }
        SyscallResult::ok(SyscallNumber::Lseek, entry.pos)
    }
    fn sys_stat(&mut self, a: &[Arg]) -> SyscallResult {
        // FIX-K7: the old body always reported success and never a size,
        // so an empty file, a missing file and a written file looked alike.
        let path = a.get(0).map(|x| x.as_str()).unwrap_or_default();
        match self.files.get(&path) {
            Some(buf) => SyscallResult::payload(SyscallNumber::Stat, 0,
                format!("path={} size={}", path, buf.len())),
            None => SyscallResult::errno(SyscallNumber::Stat, -1, 2), // ENOENT
        }
    }

    // ── FIX-K6: socket family (30-33) ──
    fn sys_socket(&mut self, _a: &[Arg]) -> SyscallResult {
        let sd = self.next_sd;
        self.next_sd += 1;
        self.sockets.insert(sd, Socket {
            addr: format!("sock:{}", sd),
            peer: String::new(),
            connected: false,
        });
        SyscallResult::ok(SyscallNumber::Socket, sd)
    }
    fn sys_connect(&mut self, a: &[Arg]) -> SyscallResult {
        let sd = a.first().map(|x| x.as_i64()).unwrap_or(-1);
        let host = a.get(1).map(|x| x.as_str())
            .filter(|s| !s.is_empty()).unwrap_or_else(|| "127.0.0.1".to_string());
        let port = a.get(2).map(|x| x.as_i64()).unwrap_or(0);
        match self.sockets.get_mut(&sd) {
            None => SyscallResult::errno(SyscallNumber::Connect, -1, 9), // EBADF
            Some(s) => {
                s.peer = format!("{}:{}", host, port);
                s.connected = true;
                SyscallResult::ok(SyscallNumber::Connect, 1)
            }
        }
    }
    fn sys_send(&mut self, a: &[Arg]) -> SyscallResult {
        let sd = a.first().map(|x| x.as_i64()).unwrap_or(-1);
        let data = a.get(1).map(|x| x.as_bytes()).unwrap_or_default();
        let (peer, connected) = match self.sockets.get(&sd) {
            Some(s) => (s.peer.clone(), s.connected),
            None => return SyscallResult::errno(SyscallNumber::Send, -1, 9), // EBADF
        };
        if !connected { return SyscallResult::errno(SyscallNumber::Send, -1, 107); } // ENOTCONN
        let mb = self.mailboxes.entry(peer).or_default();
        mb.extend(data.iter().copied());
        SyscallResult::ok(SyscallNumber::Send, data.len() as i64)
    }
    fn sys_recv(&mut self, a: &[Arg]) -> SyscallResult {
        let sd = a.first().map(|x| x.as_i64()).unwrap_or(-1);
        let n = a.get(1).map(|x| x.as_i64()).unwrap_or(4096).max(0) as usize;
        let addr = match self.sockets.get(&sd) {
            Some(s) => s.addr.clone(),
            None => return SyscallResult::errno(SyscallNumber::Recv, -1, 9), // EBADF
        };
        let mut out: Vec<u8> = Vec::new();
        if let Some(mb) = self.mailboxes.get_mut(&addr) {
            while out.len() < n {
                match mb.pop_front() { Some(b) => out.push(b), None => break }
            }
        }
        let hex: String = out.iter().map(|b| format!("{:02x}", b)).collect();
        SyscallResult::payload(SyscallNumber::Recv, out.len() as i64, hex)
    }

    // ── FIX-K6: quantum telemetry (60-61) ──
    /// Attach a QTM backend; see the [`QtmBackend`] trait docs.
    pub fn set_qtm_backend(&mut self, b: Box<dyn QtmBackend>) { self.qtm = Some(b); }
    fn sys_qtm_probe(&mut self, _a: &[Arg]) -> SyscallResult {
        match self.qtm.as_ref() {
            Some(b) => SyscallResult::payload(SyscallNumber::QtmProbe, 0, b.probe()),
            None => SyscallResult::errno(SyscallNumber::QtmProbe, -1, 38), // ENOSYS
        }
    }
    fn sys_qtm_apply(&mut self, a: &[Arg]) -> SyscallResult {
        let qid = a.first().map(|x| x.as_i64()).unwrap_or(0).max(0) as u32;
        let gate = a.get(1).map(|x| x.as_str())
            .filter(|s| !s.is_empty()).unwrap_or_else(|| "H".to_string());
        match self.qtm.as_mut() {
            Some(b) => {
                let ok = b.apply(qid, &gate);
                SyscallResult::ok(SyscallNumber::QtmApply, if ok { 1 } else { 0 })
            }
            None => SyscallResult::errno(SyscallNumber::QtmApply, -1, 38), // ENOSYS
        }
    }
    fn sys_pcu_alloc(&mut self, a: &[Arg]) -> SyscallResult {
        let pid = a.get(0).map(|x| x.as_i64()).unwrap_or(0) as u32;
        let demand = a.get(1).map(|x| x.as_i64()).unwrap_or(0).max(0) as u32;
        let quantum = a.get(2).map(|x| x.as_i64()).unwrap_or(0) != 0;
        let d = self.sched.alloc(pid, demand, None, 8, quantum);
        SyscallResult::ok(SyscallNumber::PcuAlloc, d.pcu_count() as i64)
    }
    fn sys_pcu_free(&mut self, a: &[Arg]) -> SyscallResult {
        let pid = a.get(0).map(|x| x.as_i64()).unwrap_or(0) as u32;
        let n = self.sched.release(pid);
        SyscallResult::ok(SyscallNumber::PcuFree, n as i64)
    }
    fn sys_quant_set(&mut self, a: &[Arg]) -> SyscallResult {
        let pid = a.get(0).map(|x| x.as_i64()).unwrap_or(0) as u32;
        let b = a.get(1).map(|x| x.as_i64()).unwrap_or(8);
        if let Some(p) = self.pm.get_mut(pid) {
            p.precision_b = b.max(0) as u32;
        }
        SyscallResult::ok(SyscallNumber::QuantSet, b)
    }
    fn sys_ipc_create(&mut self, a: &[Arg]) -> SyscallResult {
        let name = a.get(0).map(|x| x.as_str()).unwrap_or_default();
        let depth = a.get(1).map(|x| x.as_i64()).unwrap_or(64).max(1) as usize;
        self.ipc.create_channel(&name, depth);
        SyscallResult::ok(SyscallNumber::IpcCreate, 1)
    }
    fn sys_ipc_send(&mut self, a: &[Arg]) -> SyscallResult {
        let channel = a.get(0).map(|x| x.as_str()).unwrap_or_default();
        let sender = a.get(1).map(|x| x.as_i64()).unwrap_or(0) as u32;
        let receiver = a.get(2).map(|x| x.as_i64()).unwrap_or(0) as u32;
        let psi = a.get(3).map(|x| x.as_psi()).unwrap_or_default();
        let ok = self.ipc.send(&channel, sender, receiver, &psi, 1);
        if ok {
            SyscallResult::ok(SyscallNumber::IpcSend, 1)
        } else {
            SyscallResult::errno(SyscallNumber::IpcSend, 0, 11)
        }
    }
    fn sys_ipc_recv(&mut self, a: &[Arg]) -> SyscallResult {
        let channel = a.get(0).map(|x| x.as_str()).unwrap_or_default();
        let msg = self.ipc.recv(&channel);
        let ok = msg.is_some();
        let payload = msg.map(|m| {
            format!(
                "WaveMessage(sender={}, receiver={}, coherence={:.4}, psi_lanes={})",
                m.header.sender_pid, m.header.receiver_pid, m.header.coherence, m.psi.len()
            )
        });
        SyscallResult { nr: SyscallNumber::IpcRecv, retval: if ok { 1 } else { 0 }, err: 0, payload }
    }
    fn sys_uptime(&mut self) -> SyscallResult {
        SyscallResult::ok(SyscallNumber::Uptime, (now_ns() / 1_000_000_000) as i64)
    }
    fn sys_pcu_stats(&mut self) -> SyscallResult {
        let s = self.sched.stats();
        SyscallResult::payload(SyscallNumber::PcuStats, 0, format!("{:?}", s))
    }
    fn sys_mem_stats(&mut self) -> SyscallResult {
        SyscallResult::payload(
            SyscallNumber::MemStats,
            0,
            format!("alloc_mb={:.3} vmas={}", self.mm.total_alloc_mb(), self.mm.vma_count()),
        )
    }
}

impl SyscallResult {
    fn with_payload(mut self, payload: String) -> Self {
        self.payload = Some(payload);
        self
    }
}