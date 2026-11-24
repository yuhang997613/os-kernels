//! PCU 全域调度器 — weave_summer_os/kernel/scheduler.py 移植
//! (SchedulePolicy/WAVE_MOE/RR/PRIORITY/ENTROPY_AWARE + KuramotoMetaScheduler)

use std::collections::HashMap;
use crate::mt::Mt19937;
use std::time::{SystemTime, UNIX_EPOCH};

fn now_ns() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_nanos() as u64).unwrap_or(0)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(i32)]
pub enum SchedulePolicy {
    WaveMoe = 1,
    RoundRobin = 2,
    Priority = 3,
    EntropyAware = 4,
    NeuroWave = 5,
}

impl SchedulePolicy {
    pub fn name(&self) -> &'static str {
        match self {
            SchedulePolicy::WaveMoe => "WAVE_MOE",
            SchedulePolicy::RoundRobin => "ROUND_ROBIN",
            SchedulePolicy::Priority => "PRIORITY",
            SchedulePolicy::EntropyAware => "ENTROPY_AWARE",
            SchedulePolicy::NeuroWave => "NEURO_WAVE",
        }
    }
}

#[derive(Debug, Clone)]
pub struct ScheduleDecision {
    pub pid: u32,
    pub policy: SchedulePolicy,
    pub allocated_pcus: Vec<u32>,
    pub bitwidth: u32,
    pub quantum_required: bool,
    pub timestamp_ns: u64,
}

impl ScheduleDecision {
    pub fn pcu_count(&self) -> usize {
        self.allocated_pcus.len()
    }
}

pub struct PcuScheduler {
    pcu_total: u32,
    policy: SchedulePolicy,
    free: Vec<u32>,
    alloc: HashMap<u32, Vec<u32>>,
    rr_cursor: usize,
    decisions: Vec<ScheduleDecision>,
    policy_stats: HashMap<String, u64>,
}

impl PcuScheduler {
    pub fn new(pcu_total: u32, policy: SchedulePolicy) -> Self {
        let mut stats = HashMap::new();
        for p in [
            SchedulePolicy::WaveMoe,
            SchedulePolicy::RoundRobin,
            SchedulePolicy::Priority,
            SchedulePolicy::EntropyAware,
            SchedulePolicy::NeuroWave,
        ] {
            stats.insert(p.name().to_string(), 0);
        }
        PcuScheduler {
            pcu_total,
            policy,
            free: (0..pcu_total).collect(),
            alloc: HashMap::new(),
            rr_cursor: 0,
            decisions: Vec::new(),
            policy_stats: stats,
        }
    }

    pub fn free_count(&self) -> usize {
        self.free.len()
    }

    pub fn allocated_count(&self) -> usize {
        (self.pcu_total as usize) - self.free.len()
    }

    fn pick_rr(&mut self, n: usize) -> Vec<u32> {
        let mut chosen = Vec::new();
        for _ in 0..n {
            if self.free.is_empty() {
                break;
            }
            let idx = self.rr_cursor % self.free.len();
            chosen.push(self.free[idx]);
            self.rr_cursor += 1;
        }
        chosen
    }

    fn pick_wave_moe(&self, n: usize, quantum: bool) -> Vec<u32> {
        if quantum && self.free.len() > n {
            let l = self.free.len();
            return self.free[l - n..].to_vec();
        }
        self.free[..n].to_vec()
    }

    fn pick_entropy(&self, n: usize) -> Vec<u32> {
        let free = &self.free;
        if n >= free.len() {
            return free.clone();
        }
        let step = free.len() as f64 / n as f64;
        let mut chosen = Vec::new();
        for i in 0..n {
            let idx = (i as f64 * step) as usize;
            chosen.push(free[idx]);
        }
        chosen
    }

    pub fn alloc(
        &mut self,
        pid: u32,
        demand: u32,
        policy: Option<SchedulePolicy>,
        bitwidth: u32,
        quantum: bool,
    ) -> ScheduleDecision {
        let pol = policy.unwrap_or(self.policy);
        let n = (demand as usize).min(self.free.len());
        let ts = now_ns();
        if n == 0 {
            return ScheduleDecision {
                pid,
                policy: pol,
                allocated_pcus: Vec::new(),
                bitwidth,
                quantum_required: quantum,
                timestamp_ns: ts,
            };
        }
        let chosen = match pol {
            SchedulePolicy::RoundRobin => self.pick_rr(n),
            SchedulePolicy::Priority => self.free[..n].to_vec(), // 简化: 顺序分配 (同 Python)
            SchedulePolicy::EntropyAware => self.pick_entropy(n),
            SchedulePolicy::NeuroWave => self.pick_wave_moe(n, quantum), // NN 回退
            _ => self.pick_wave_moe(n, quantum), // WAVE_MOE 默认
        };
        for p in &chosen {
            if let Some(pos) = self.free.iter().position(|x| x == p) {
                self.free.remove(pos);
            }
        }
        self.alloc.insert(pid, chosen.clone());
        *self.policy_stats.get_mut(pol.name()).unwrap() += 1;
        let d = ScheduleDecision {
            pid,
            policy: pol,
            allocated_pcus: chosen,
            bitwidth,
            quantum_required: quantum,
            timestamp_ns: ts,
        };
        self.decisions.push(d.clone());
        d
    }

    pub fn release(&mut self, pid: u32) -> usize {
        let list = self.alloc.remove(&pid).unwrap_or_default();
        for p in &list {
            if !self.free.contains(p) {
                self.free.push(*p);
            }
        }
        self.free.sort();
        list.len()
    }

    pub fn stats(&self) -> HashMap<String, u64> {
        let mut s = HashMap::new();
        s.insert("total".to_string(), self.pcu_total as u64);
        s.insert("free".to_string(), self.free.len() as u64);
        s.insert("allocated".to_string(), self.allocated_count() as u64);
        s.insert("decisions".to_string(), self.decisions.len() as u64);
        for (k, v) in &self.policy_stats {
            s.insert(k.clone(), *v);
        }
        s
    }
}

// ----------------------------------------------------------------
// Kuramoto 相位耦合元调度器 (P0-1 §7.4) — Python 同构移植
// ----------------------------------------------------------------

const TAU: f64 = std::f64::consts::TAU;

pub struct KuramotoMetaScheduler {
    num_zones: usize,
    k: f64,
    dt: f64,
    omega_base: f64,
    phases: Vec<f64>,
    omegas: Vec<f64>,
    decisions: Vec<String>,
    policy_counts: HashMap<String, u64>,
}

impl KuramotoMetaScheduler {
    pub fn new(num_zones: usize, k: f64, dt: f64, omega_base: f64) -> Self {
        // Python: random.seed(42) → CPython MT19937 init_by_array([42]);
        // 与 weave_summer_os KuramotoMetaScheduler 初始相位逐位一致。
        let mut rng = Mt19937::init_by_array(&[42]);
        let phases: Vec<f64> = (0..num_zones).map(|_| rng.res53() * TAU).collect();
        let mut counts = HashMap::new();
        for p in [
            SchedulePolicy::WaveMoe,
            SchedulePolicy::RoundRobin,
            SchedulePolicy::Priority,
            SchedulePolicy::EntropyAware,
            SchedulePolicy::NeuroWave,
        ] {
            counts.insert(p.name().to_string(), 0);
        }
        KuramotoMetaScheduler {
            num_zones,
            k,
            dt,
            omega_base,
            phases,
            omegas: vec![omega_base; num_zones],
            decisions: Vec::new(),
            policy_counts: counts,
        }
    }

    fn order_parameter(&self) -> (f64, f64) {
        let n = self.phases.len() as f64;
        let sum_re: f64 = self.phases.iter().map(|p| p.cos()).sum();
        let sum_im: f64 = self.phases.iter().map(|p| p.sin()).sum();
        let mean_re = sum_re / n;
        let mean_im = sum_im / n;
        // Python: math.sqrt(re**2 + im**2) — 不用 hypot, 保证逐位一致
        let r = (mean_re * mean_re + mean_im * mean_im).sqrt();
        (r, mean_im.atan2(mean_re))
    }

    fn advance_phases(&mut self) {
        let n = self.phases.len();
        let phases = self.phases.clone();
        let mut new_phases = Vec::with_capacity(n);
        for i in 0..n {
            let coupling: f64 = (0..n).map(|j| (phases[j] - phases[i]).sin()).sum::<f64>() / n as f64;
            let dtheta = (self.omegas[i] + self.k * coupling) * self.dt;
            new_phases.push((phases[i] + dtheta).rem_euclid(TAU));
        }
        self.phases = new_phases;
    }

    fn phase_to_policy(phase: f64) -> SchedulePolicy {
        let normalized = phase.rem_euclid(TAU);
        if normalized < TAU / 4.0 {
            SchedulePolicy::WaveMoe
        } else if normalized < TAU / 2.0 {
            SchedulePolicy::RoundRobin
        } else if normalized < 3.0 * TAU / 4.0 {
            SchedulePolicy::Priority
        } else {
            SchedulePolicy::EntropyAware
        }
    }

    fn workload_to_omega(&self, util: f64, quantum_ratio: f64, entropy: f64, priority_ratio: f64) -> f64 {
        let load_factor = (util + quantum_ratio + entropy + priority_ratio) / 4.0;
        self.omega_base * (0.5 + load_factor * 1.5)
    }

    pub fn select_policy(
        &mut self,
        zone_id: usize,
        util: f64,
        quantum_ratio: f64,
        entropy: f64,
        priority_ratio: f64,
    ) -> SchedulePolicy {
        assert!(zone_id < self.num_zones, "zone_id out of range");
        self.omegas[zone_id] = self.workload_to_omega(util, quantum_ratio, entropy, priority_ratio);
        self.advance_phases();
        let policy = Self::phase_to_policy(self.phases[zone_id]);
        let (r, psi) = self.order_parameter();
        self.decisions.push(format!(
            "zone={} phase={:.4} policy={} r={:.4} psi={:.4} util={} qr={} ent={} pr={}",
            zone_id, self.phases[zone_id], policy.name(), r, psi, util, quantum_ratio, entropy, priority_ratio
        ));
        *self.policy_counts.get_mut(policy.name()).unwrap() += 1;
        policy
    }

    pub fn select_policies_all_zones(&mut self, workload: &[(f64, f64, f64, f64)]) -> Vec<SchedulePolicy> {
        assert_eq!(workload.len(), self.num_zones);
        workload
            .iter()
            .enumerate()
            .map(|(i, &(u, q, e, p))| self.select_policy(i, u, q, e, p))
            .collect()
    }

    /// 供外部测试复现 Python self_test 的相位→策略映射
    pub fn phase_to_policy_for_test(&self, phase: f64) -> SchedulePolicy {
        Self::phase_to_policy(phase)
    }

    pub fn coherence(&self) -> f64 {
        self.order_parameter().0
    }

    pub fn recommend_global_policy(&self) -> (SchedulePolicy, f64) {
        let (r, psi) = self.order_parameter();
        (Self::phase_to_policy(psi), r)
    }

    pub fn stats(&self) -> (usize, HashMap<String, u64>) {
        (self.decisions.len(), self.policy_counts.clone())
    }
}