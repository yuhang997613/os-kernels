//! MT19937 (Matsumoto-Nishimura) — CPython `random` 种子对齐用
//! 与 weave_summer_os KuramotoMetaScheduler 的 random.seed(42) 逐位一致

const N: usize = 624;
const M: usize = 397;
const MATRIX_A: u32 = 0x9908B0DF;
const UPPER_MASK: u32 = 0x80000000;
const LOWER_MASK: u32 = 0x7FFFFFFF;

pub struct Mt19937 {
    mt: [u32; N],
    mti: usize,
}

impl Mt19937 {
    pub fn init_genrand(mut s: u32) -> Self {
        let mut mt = [0u32; N];
        mt[0] = s;
        for i in 1..N {
            s = mt[i - 1] ^ (mt[i - 1] >> 30);
            mt[i] = s
                .wrapping_mul(1812433253)
                .wrapping_add(i as u32);
        }
        Mt19937 { mt, mti: N }
    }

    /// mt19937ar.c init_by_array — CPython 大整数/数组种子路径
    pub fn init_by_array(keys: &[u32]) -> Self {
        let mut g = Self::init_genrand(19650218);
        let mut i = 1usize;
        let mut j = 0usize;
        let mut k = if N > keys.len() { N } else { keys.len() };
        while k > 0 {
            let x = g.mt[i - 1] ^ (g.mt[i - 1] >> 30);
            g.mt[i] = (g.mt[i] ^ x.wrapping_mul(1664525))
                .wrapping_add(keys[j])
                .wrapping_add(j as u32);
            i += 1;
            j += 1;
            if i >= N {
                g.mt[0] = g.mt[N - 1];
                i = 1;
            }
            if j >= keys.len() {
                j = 0;
            }
            k -= 1;
        }
        k = N - 1;
        while k > 0 {
            let x = g.mt[i - 1] ^ (g.mt[i - 1] >> 30);
            g.mt[i] = (g.mt[i] ^ x.wrapping_mul(1566083941)).wrapping_sub(i as u32);
            i += 1;
            if i >= N {
                g.mt[0] = g.mt[N - 1];
                i = 1;
            }
            k -= 1;
        }
        g.mt[0] = UPPER_MASK;
        g
    }

    pub fn next_u32(&mut self) -> u32 {
        if self.mti >= N {
            // twist
            for i in 0..N {
                let y = (self.mt[i] & UPPER_MASK) | (self.mt[(i + 1) % N] & LOWER_MASK);
                let mut x = self.mt[(i + M) % N] ^ (y >> 1);
                if (y & 1) != 0 {
                    x ^= MATRIX_A;
                }
                self.mt[i] = x;
            }
            self.mti = 0;
        }
        let mut y = self.mt[self.mti];
        self.mti += 1;
        y ^= y >> 11;
        y ^= (y << 7) & 0x9D2C5680;
        y ^= (y << 15) & 0xEFC60000;
        y ^= y >> 18;
        y
    }

    /// CPython genrand_res53: ((a>>5)*67108864 + (b>>6)) / 2^53
    pub fn res53(&mut self) -> f64 {
        let a = (self.next_u32() >> 5) as u64;
        let b = (self.next_u32() >> 6) as u64;
        ((a.wrapping_mul(67108864)).wrapping_add(b)) as f64 * (1.0 / 9007199254740992.0)
    }
}
#[cfg(test)]
mod tests {
    use super::*;

    /// CPython random.seed(42) 前 4 个 random() — 逐位向量
    #[test]
    fn matches_cpython_seed_42() {
        let mut g = Mt19937::init_by_array(&[42]);
        let expected = [
            0.6394267984578837,
            0.025010755222666936,
            0.27502931836911926,
            0.22321073814882275,
        ];
        for e in expected {
            let v = g.res53();
            assert!((v - e).abs() < 1e-17, "got {:.17} want {:.17}", v, e);
        }
    }

    /// uniform(0, 2π) 序列 = CPython KuramotoMetaScheduler 初始相位
    #[test]
    fn matches_cpython_kuramoto_phases() {
        let mut g = Mt19937::init_by_array(&[42]);
        let tau = std::f64::consts::TAU;
        let got: Vec<f64> = (0..4).map(|_| g.res53() * tau).collect();
        let want = [
            4.0176370650874578,
            0.15714720973652599,
            1.7280601722204667,
            1.402474430341393,
        ];
        for (gv, wv) in got.iter().zip(want.iter()) {
            assert!((gv - wv).abs() < 1e-15, "got {:.17} want {:.17}", gv, wv);
        }
    }
}
