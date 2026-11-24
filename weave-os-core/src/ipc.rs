//! IPC (波场消息队列) — weave_summer_os/kernel/ipc.py 移植
//! psi 负载: (re, im) 复数向量; 无 numpy 依赖 (Python 端 np.complex64 ↔ 此处 Vec<(f32, f32)>)

use std::collections::HashMap;
use std::time::{SystemTime, UNIX_EPOCH};

fn now_ns() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_nanos() as u64).unwrap_or(0)
}

pub type Psi = Vec<(f32, f32)>;

/// coherence = mean(|psi|)  (Python: float(np.abs(psi).mean()))
pub fn psi_coherence(psi: &Psi) -> f64 {
    if psi.is_empty() {
        return 0.0;
    }
    let s: f64 = psi.iter().map(|(re, im)| ((*re as f64).hypot(*im as f64))).sum();
    s / psi.len() as f64
}

/// msg_id digest: Python 端 sha1(payload)[:4]; Rust 无 sha1 std 依赖 →
/// 32-bit FNV-1a (文档记录为非密码学替代, 仅作消息标识)
pub fn digest(payload: &[u8]) -> [u8; 4] {
    let mut h: u32 = 0x811C9DC5;
    for b in payload {
        h ^= *b as u32;
        h = h.wrapping_mul(0x01000193);
    }
    h.to_le_bytes()
}

/// 8 字节控制头控制字段 + 载荷摘要; 布局对齐 Python MessageHeader.pack:
/// ">IIBBd4s": sender u32, receiver u32, type u8, coherence*255 u8, ts f64s, msg_id 4B
pub fn header_pack(
    sender_pid: u32,
    receiver_pid: u32,
    msg_type: u8,
    coherence: f64,
    timestamp_ns: u64,
    msg_id: &[u8; 4],
) -> Vec<u8> {
    let mut out = Vec::with_capacity(22);
    out.extend_from_slice(&sender_pid.to_be_bytes());
    out.extend_from_slice(&receiver_pid.to_be_bytes());
    out.push(msg_type);
    out.push((coherence.clamp(0.0, 1.0) * 255.0) as u8);
    out.extend_from_slice(&((timestamp_ns as f64) / 1e9).to_be_bytes());
    out.extend_from_slice(msg_id);
    out
}

#[derive(Debug, Clone)]
pub struct MessageHeader {
    pub sender_pid: u32,
    pub receiver_pid: u32,
    pub msg_type: u8,
    pub coherence: f64,
    pub timestamp_ns: u64,
    pub msg_id: [u8; 4],
    pub payload_size: usize,
}

#[derive(Debug, Clone)]
pub struct WaveMessage {
    pub header: MessageHeader,
    pub psi: Psi,
}

pub struct WaveChannel {
    name: String,
    depth: usize,
    queue: Vec<WaveMessage>,
    total_send: u64,
    total_recv: u64,
}

impl WaveChannel {
    pub fn new(name: &str, depth: usize) -> Self {
        WaveChannel {
            name: name.to_string(),
            depth,
            queue: Vec::new(),
            total_send: 0,
            total_recv: 0,
        }
    }

    pub fn send(&mut self, msg: WaveMessage) -> bool {
        if self.queue.len() >= self.depth {
            return false;
        }
        self.total_send += 1;
        self.queue.push(msg);
        true
    }

    pub fn recv(&mut self) -> Option<WaveMessage> {
        if self.queue.is_empty() {
            return None;
        }
        self.total_recv += 1;
        Some(self.queue.remove(0))
    }

    pub fn peek(&self) -> Option<&WaveMessage> {
        self.queue.first()
    }

    pub fn size(&self) -> usize {
        self.queue.len()
    }

    pub fn stats(&self) -> (u64, u64, usize, usize) {
        (self.total_send, self.total_recv, self.depth, self.queue.len())
    }
}

pub struct IpcRouter {
    channels: HashMap<String, WaveChannel>,
    by_pid_channels: HashMap<u32, Vec<String>>,
}

impl IpcRouter {
    pub fn new() -> Self {
        IpcRouter {
            channels: HashMap::new(),
            by_pid_channels: HashMap::new(),
        }
    }

    pub fn create_channel(&mut self, name: &str, depth: usize) -> &mut WaveChannel {
        self.channels.entry(name.to_string()).or_insert_with(|| WaveChannel::new(name, depth))
    }

    pub fn destroy_channel(&mut self, name: &str) -> bool {
        self.channels.remove(name).is_some()
    }

    pub fn send(
        &mut self,
        channel: &str,
        sender_pid: u32,
        receiver_pid: u32,
        psi: &Psi,
        msg_type: u8,
    ) -> bool {
        let ch = match self.channels.get_mut(channel) {
            Some(c) => c,
            None => return false,
        };
        let psi_bytes = psi_payload_bytes(psi);
        let coherence = psi_coherence(psi);
        let id = digest(&psi_bytes);
        let hdr = MessageHeader {
            sender_pid,
            receiver_pid,
            msg_type,
            coherence,
            timestamp_ns: now_ns(),
            msg_id: id,
            payload_size: psi_bytes.len(),
        };
        ch.send(WaveMessage { header: hdr, psi: psi.clone() })
    }

    pub fn recv(&mut self, channel: &str) -> Option<WaveMessage> {
        match self.channels.get_mut(channel) {
            Some(ch) => ch.recv(),
            None => None,
        }
    }

    pub fn subscribe(&mut self, pid: u32, channel: &str) {
        self.by_pid_channels.entry(pid).or_default().push(channel.to_string());
    }

    pub fn channels_of(&self, pid: u32) -> Vec<String> {
        self.by_pid_channels.get(&pid).cloned().unwrap_or_default()
    }

    pub fn channel(&self, name: &str) -> Option<&WaveChannel> {
        self.channels.get(name)
    }
}

/// Python: psi.astype(np.complex64).tobytes() — complex64 = re,im 各 f32 LE
pub fn psi_payload_bytes(psi: &Psi) -> Vec<u8> {
    let mut out = Vec::with_capacity(psi.len() * 8);
    for (re, im) in psi {
        out.extend_from_slice(&re.to_le_bytes());
        out.extend_from_slice(&im.to_le_bytes());
    }
    out
}