/* kmain.c — Weave OS bare-metal microkernel v0.1 (x86, freestanding) */
#define SERIAL_PORT 0x3F8
static volatile unsigned char *const VGA = (unsigned char *)0xB8000;
static int vga_row = 0, vga_col = 0;

static void outb(unsigned short port, unsigned char val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}
static unsigned char inb(unsigned short port) {
    unsigned char rv;
    __asm__ volatile ("inb %1, %0" : "=a"(rv) : "Nd"(port));
    return rv;
}
static void serial_init(void) {
    outb(SERIAL_PORT + 1, 0x00);
    outb(SERIAL_PORT + 3, 0x80);
    outb(SERIAL_PORT + 0, 0x03);
    outb(SERIAL_PORT + 1, 0x00);
    outb(SERIAL_PORT + 3, 0x03);
    outb(SERIAL_PORT + 2, 0xC7);
    outb(SERIAL_PORT + 4, 0x0B);
}
void serial_putc(char c) {
    while (!(inb(SERIAL_PORT + 5) & 0x20));
    outb(SERIAL_PORT, c);
}
void serial_puts(const char *s) { while (*s) serial_putc(*s++); }
void vga_putc(char c) {
    if (c == '\n') { vga_row++; vga_col = 0; }
    else { VGA[(vga_row * 80 + vga_col) * 2] = c; VGA[(vga_row * 80 + vga_col) * 2 + 1] = 0x0A; vga_col++; }
    if (vga_col >= 80) { vga_col = 0; vga_row++; }
    if (vga_row >= 25) vga_row = 0;
}
static void vga_puts(const char *s) { while (*s) vga_putc(*s++); }

/* freestanding sin: 多项式近似 (输入弧度, 支持任意范围)
 *
 * FIX-K1 (KERNEL_DEEP_DIVE.md): 旧实现只把 x 归约到 [0, 2π) 就直接套 9 阶
 * Taylor 展开, 但 Taylor 只在 0 附近收敛 —— 在 (π, 2π) 上最大绝对误差达
 * 11.89 (ksin(5.0)=0.0896, 真值 -0.9589, 连符号都反了), 约 40% 的相位圆周
 * 误差 > 0.05, 直接污染 kuramoto_tick() 的耦合项 Σ sin(θj - θi)。
 *
 * 现在真正实现注释原本承诺的对称性: 先归约到 [0, 2π), 再收缩到 [0, π]
 * (sin(x) = -sin(x - π)), 最后收缩到 [0, π/2] (sin(π - x) = sin(x))。
 * 在 [0, π/2] 上该级数的最大误差 < 4e-6。
 */
static double ksin(double x) {
    double pi     = 3.141592653589793;
    double two_pi = 6.283185307179586;
    int    neg = 0;

    while (x < 0)       x += two_pi;
    while (x >= two_pi) x -= two_pi;

    if (x > pi) { x -= pi; neg = 1; }         /* sin(x) = -sin(x - π) */
    if (x > pi / 2.0) x = pi - x;             /* sin(π - x) = sin(x)  */

    {
        double x2 = x * x;
        double s = x * (1.0 - x2 / 6.0 + x2 * x2 / 120.0 - x2 * x2 * x2 / 5040.0 + x2 * x2 * x2 * x2 / 362880.0);
        return neg ? -s : s;
    }
}

/* freestanding sqrt (Newton 迭代; freestanding 无 libm, FIX-K2 需要) */
static double ksqrt(double v) {
    double x;
    int i;

    if (v <= 0.0) return 0.0;
    x = (v > 1.0) ? v : 1.0;
    for (i = 0; i < 64; i++) {
        double nx = 0.5 * (x + v / x);
        if (nx == x) break;
        x = nx;
    }
    return x;
}

static char buf[64];
/* rdtsc: 单调周期计数 (qemu 虚拟 TSC, 单 vCPU) */
static unsigned long long rdtsc(void) {
    unsigned int lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((unsigned long long)hi << 32) | lo;
}
/* u64/u32 软件除法 (freestanding 无 libgcc), 返回 u64 */
static unsigned long long udiv64_32(unsigned long long a, unsigned long b) {
    unsigned long long q = 0, r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((a >> i) & 1ULL);
        if (r >= b) { r -= b; q |= (1ULL << i); }
    }
    return q;
}
void itoa(int v, char *out) {
    char tmp[16]; int i = 0;
    do { tmp[i++] = '0' + v % 10; v /= 10; } while (v);
    int j = 0;
    while (i) out[j++] = tmp[--i];
    out[j] = 0;
}
#define NPROC 4
struct proc { int pid; int prio; double phase; double omega; int state; };
struct proc procs[NPROC];
static int nproc = 0;
static void proc_init(void) {
    static const int prio[NPROC] = {1, 2, 3, 4};
    for (int i = 0; i < NPROC; i++) {
        procs[i].pid = i + 1;
        procs[i].prio = prio[i];
        procs[i].phase = i * 0.7;
        procs[i].omega = 0.5 + 0.3 * i;
        procs[i].state = 1;
        nproc++;
    }
}
#define KURAMOTO_K 1.8
/* ODE 积分成本统计 (rdtsc cycles), 每 ODE_WIN 次迭代打印并清零 */
#define ODE_WIN 50000
static unsigned long long ode_min = ~0ULL, ode_max = 0, ode_sum = 0, ode_n = 0;
static unsigned long long iter_min = ~0ULL, iter_max = 0, iter_sum = 0, iter_n = 0;
static void ode_stats_reset(void) {
    ode_min = ~0ULL; ode_max = 0; ode_sum = 0; ode_n = 0;
    iter_min = ~0ULL; iter_max = 0; iter_sum = 0; iter_n = 0;
}
static void ode_stats_print(void) {
    serial_puts("\r\n[ode] n="); itoa((int)ode_n, buf); serial_puts(buf);
    serial_puts(" mean="); itoa((int)udiv64_32(ode_sum, ode_n), buf); serial_puts(buf);
    serial_puts(" min="); itoa((int)ode_min, buf); serial_puts(buf);
    serial_puts(" max="); itoa((int)ode_max, buf); serial_puts(buf);
    serial_puts(" iter_mean="); itoa((int)udiv64_32(iter_sum, iter_n), buf); serial_puts(buf);
    serial_puts(" iter_min="); itoa((int)iter_min, buf); serial_puts(buf);
    serial_puts(" iter_max="); itoa((int)iter_max, buf); serial_puts(buf);
    serial_puts("\r\n");
    ode_stats_reset();
}
/* IRQ handler 置位的事件/快照 (idt.c), 由 shell 循环统一串口输出 */
extern volatile int sched_evt_ready;
extern volatile unsigned long sched_evt_seq, sched_evt_tick, sched_evt_from, sched_evt_to;
extern unsigned long get_task_cpu(int i);
extern volatile int jitter_ready;
extern volatile unsigned long jt_tick, jt_n, jt_mean, jt_min, jt_max, jt_std;
extern volatile unsigned long jt_hmean, jt_hmax, jt_swmean, jt_swmin, jt_swmax;
static void jitter_print(void) {
    serial_puts("\r\n[jitter] ticks="); itoa((int)jt_tick, buf); serial_puts(buf);
    serial_puts(" n="); itoa((int)jt_n, buf); serial_puts(buf);
    serial_puts(" mean="); itoa((int)jt_mean, buf); serial_puts(buf);
    serial_puts(" min="); itoa((int)jt_min, buf); serial_puts(buf);
    serial_puts(" max="); itoa((int)jt_max, buf); serial_puts(buf);
    serial_puts(" std="); itoa((int)jt_std, buf); serial_puts(buf);
    serial_puts(" hmean="); itoa((int)jt_hmean, buf); serial_puts(buf);
    serial_puts(" hmax="); itoa((int)jt_hmax, buf); serial_puts(buf);
    serial_puts(" sw_mean="); itoa((int)jt_swmean, buf); serial_puts(buf);
    serial_puts(" sw_min="); itoa((int)jt_swmin, buf); serial_puts(buf);
    serial_puts(" sw_max="); itoa((int)jt_swmax, buf); serial_puts(buf);
    serial_puts("\r\n");
}
static void kuramoto_tick(void) {
    double dphi[NPROC];
    for (int i = 0; i < nproc; i++) {
        double s = 0.0;
        for (int j = 0; j < nproc; j++)
            s += ksin(procs[j].phase - procs[i].phase);
        dphi[i] = procs[i].omega + KURAMOTO_K / nproc * s;
    }
    for (int i = 0; i < nproc; i++) {
        procs[i].phase += dphi[i] * 0.05;
        if (procs[i].phase > 6.283) procs[i].phase -= 6.283;
    }
}
extern void idt_init(void);
extern void pic_remap(void);
extern void task_init(void);
extern unsigned long get_ticks(void);
extern int get_current_task(void);
extern int kb_getline(char *out, int max);
static void run_cmd(const char *cmd) {
    if (cmd[0] == 'h' && cmd[1] == 'e') {
        serial_puts("commands: help | status | kuramoto | tick | echo <txt>\r\n");
    } else if (cmd[0] == 's' && cmd[1] == 't') {
        serial_puts("[status] procs=");
        itoa(nproc, buf); serial_puts(buf);
        serial_puts(" phases=");
        for (int i = 0; i < nproc; i++) {
            itoa((int)(procs[i].phase * 100), buf); serial_puts(buf);
            if (i < nproc - 1) serial_puts(",");
        }
        serial_puts("\r\n");
    } else if (cmd[0] == 'k' && cmd[1] == 'u') {
        double re = 0, im = 0;
        for (int i = 0; i < nproc; i++) {
            re += ksin(procs[i].phase); im += ksin(procs[i].phase + 1.5708);
        }
        /* FIX-K2 (KERNEL_DEEP_DIVE.md): 序参量 r = |Σ e^{iθ}| / N, 必须先
         * 开方再除以 N。旧实现直接打印 (re²+im²)*2500 并标注 "/10000",
         * 在 N=4 时实际输出 4r² —— 满同步 (r=1) 打出 "40000/10000",
         * r=0.5 打出 "1/10000", 量纲完全错误。 */
        serial_puts("[kuramoto] order=");
        int d = (nproc > 0) ? (int)(ksqrt(re * re + im * im) / nproc * 10000) : 0;
        itoa(d, buf); serial_puts(buf);
        serial_puts("/10000\r\n");
    } else if (cmd[0] == 't' && cmd[1] == 'i') {
        extern unsigned long get_ticks(void);
        serial_puts("[tick] ");
        itoa((int)get_ticks(), buf); serial_puts(buf);
        serial_puts("\r\n");
    } else if (cmd[0] == 'e' && cmd[1] == 'c') {
        serial_puts("[echo] ");
        serial_puts(cmd + 5);
        serial_puts("\r\n");
    } else {
        serial_puts("[shell] unknown: ");
        serial_puts(cmd);
        serial_puts(" (help)\r\n");
    }
}
static void shell(void) {
    serial_puts("Weave OS v0.1 (bare-metal x86) kernel loop\r\n");
    serial_puts("keyboard shell: help | status | kuramoto | tick | echo <txt>\r\n$ ");
    for (int tick = 0; ; tick++) {
        unsigned long long t_start = rdtsc();
        /* 打印 IRQ handler 排队的调度事件与统计快照 (带每任务 CPU 计数: 真实轮转证据) */
        if (sched_evt_ready) {
            sched_evt_ready = 0;
            serial_puts("\r\n[sched] tick=");
            itoa((int)sched_evt_tick, buf); serial_puts(buf);
            serial_puts(" sw="); itoa((int)sched_evt_seq, buf); serial_puts(buf);
            serial_puts(" t"); itoa((int)sched_evt_from, buf); serial_puts(buf);
            serial_puts("->t"); itoa((int)sched_evt_to, buf); serial_puts(buf);
            serial_puts(" cpu=");
            for (int i = 0; i < 3; i++) {
                itoa((int)get_task_cpu(i), buf); serial_puts(buf);
                if (i < 2) serial_puts(",");
            }
            serial_puts("\r\n");
        }
        if (jitter_ready) { jitter_ready = 0; jitter_print(); }
        char cmd[96];
        if (kb_getline(cmd, sizeof(cmd))) {
            serial_puts("\r\n$ ");
            run_cmd(cmd);
            serial_puts("$ ");
        }
        kuramoto_tick();
        unsigned long long t_ode_end = rdtsc();
        unsigned long long d_ode = t_ode_end - t_start;
        if (d_ode < ode_min) ode_min = d_ode;
        if (d_ode > ode_max) ode_max = d_ode;
        ode_sum += d_ode; ode_n++;
        if (tick % 100 == 0) {
            serial_puts("[kernel] tick=");
            itoa(tick, buf); serial_puts(buf);
            serial_puts(" procs="); itoa(nproc, buf); serial_puts(buf);
            serial_puts(" phases=");
            for (int i = 0; i < nproc; i++) {
                int d = (int)(procs[i].phase * 100);
                itoa(d, buf); serial_puts(buf);
                if (i < nproc - 1) serial_puts(",");
            }
            serial_puts("\r\n");
        }
        unsigned long long t_end = rdtsc();
        unsigned long long d_iter = t_end - t_start;
        if (d_iter < iter_min) iter_min = d_iter;
        if (d_iter > iter_max) iter_max = d_iter;
        iter_sum += d_iter; iter_n++;
        if (tick > 0 && tick % ODE_WIN == 0) ode_stats_print();
    }
}
void kmain(void) {
    serial_init();
    serial_puts("\r\n=== Weave OS bare-metal microkernel boot ===\r\n");
    vga_puts("Weave OS v0.1 - bare metal");
    proc_init();
    serial_puts("[kernel] 4 processes registered (Kuramoto pool)\r\n");
    idt_init();
    pic_remap();
    task_init();
    __asm__ volatile ("sti");
    serial_puts("[kernel] IDT+PIC ready, timer IRQ0 1kHz (multi-task, rdtsc stats)\r\n");
    shell();
}
