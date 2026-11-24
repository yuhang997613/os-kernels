//! 虚拟内存 (48-bit eMRAM 统一地址空间) — weave_summer_os/kernel/memory.py 移植

use std::collections::HashMap;
use std::time::{SystemTime, UNIX_EPOCH};

fn now_ns() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_nanos() as u64).unwrap_or(0)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(i32)]
pub enum NumaZone {
    Zone0 = 0,
    Zone1 = 1,
    Zone2 = 2,
    Zone3 = 3,
}

#[derive(Debug, Clone)]
pub struct Vma {
    pub name: String,
    pub base: u64,
    pub size: u64,
    pub zone: NumaZone,
    pub precision_b: u32,
    pub readonly: bool,
    pub shared: bool,
    pub owner_pid: u32,
    pub created_at_ns: u64,
}

impl Vma {
    pub fn end(&self) -> u64 {
        self.base + self.size - 1
    }
}

pub struct VirtualMemory {
    addr_bits: u32,
    addr_space: u64,
    vmas: HashMap<String, Vma>,
    by_owner: HashMap<u32, Vec<String>>,
    cursor: u64,
    alloc_count: u64,
}

impl VirtualMemory {
    pub const PAGE_SIZE: u64 = 4096;

    pub fn new(addr_bits: u32) -> Self {
        VirtualMemory {
            addr_bits,
            addr_space: 1u64 << addr_bits,
            vmas: HashMap::new(),
            by_owner: HashMap::new(),
            cursor: Self::PAGE_SIZE, // skip NULL page
            alloc_count: 0,
        }
    }

    /// zone mirrors python: NUMAZone(cursor // (addr_space // 4) % 4)
    fn zone_of(&self, base: u64) -> NumaZone {
        let q = self.addr_space / 4;
        let z = if q == 0 { 0 } else { (base / q) % 4 };
        match z {
            0 => NumaZone::Zone0,
            1 => NumaZone::Zone1,
            2 => NumaZone::Zone2,
            _ => NumaZone::Zone3,
        }
    }

    pub fn alloc(
        &mut self,
        name: &str,
        size: u64,
        owner_pid: u32,
        precision_b: u32,
        zone: Option<NumaZone>,
        shared: bool,
        readonly: bool,
    ) -> Result<Vma, String> {
        if self.vmas.contains_key(name) {
            return Err(format!("VMA exists: {}", name));
        }
        let aligned = (size + Self::PAGE_SIZE - 1) & !(Self::PAGE_SIZE - 1);
        if self.cursor + aligned >= self.addr_space {
            return Err("virtual address space exhausted".to_string());
        }
        let z = zone.unwrap_or_else(|| self.zone_of(self.cursor));
        let vma = Vma {
            name: name.to_string(),
            base: self.cursor,
            size: aligned,
            zone: z,
            precision_b,
            readonly,
            shared,
            owner_pid,
            created_at_ns: now_ns(),
        };
        self.vmas.insert(name.to_string(), vma.clone());
        self.by_owner.entry(owner_pid).or_default().push(name.to_string());
        self.cursor += aligned;
        self.alloc_count += 1;
        Ok(vma)
    }

    pub fn free(&mut self, name: &str) -> bool {
        let vma = match self.vmas.remove(name) {
            Some(v) => v,
            None => return false,
        };
        if let Some(owner) = self.by_owner.get_mut(&vma.owner_pid) {
            owner.retain(|n| n != name);
        }
        true
    }

    pub fn get(&self, name: &str) -> Option<&Vma> {
        self.vmas.get(name)
    }

    pub fn vmas_of(&self, pid: u32) -> Vec<&Vma> {
        self.by_owner
            .get(&pid)
            .map(|names| names.iter().filter_map(|n| self.vmas.get(n)).collect())
            .unwrap_or_default()
    }

    pub fn total_alloc_mb(&self) -> f64 {
        self.vmas.values().map(|v| v.size).sum::<u64>() as f64 / (1024.0 * 1024.0)
    }

    pub fn vma_count(&self) -> usize {
        self.vmas.len()
    }

    pub fn dump(&self) -> String {
        let mut lines = vec![format!("  {:<28} {:>12} {:>12} {:>8}  ZONE b  OWNER", "VMA", "BASE", "END", "SIZE")];
        let mut v: Vec<&Vma> = self.vmas.values().collect();
        v.sort_by_key(|x| x.base);
        for x in v {
            lines.push(format!(
                "  {:<28} 0x{:012X}  0x{:012X}  {:>6}KB  Z{}    {:<2}  {}",
                x.name, x.base, x.end(), x.size / 1024, x.zone as i32, x.precision_b, x.owner_pid
            ));
        }
        lines.join("\n")
    }
}