/* idt.c - 中断描述符表 + 8259 PIC + PIT 定时器 + 多任务 + 键盘 IRQ1 */
#define PIC1_CMD 0x20
#define PIC1_DATA 0x21
#define PIC2_CMD 0xA0
#define PIC2_DATA 0xA1

struct idt_entry { unsigned short base_lo; unsigned short sel; unsigned char zero; unsigned char flags; unsigned short base_hi; };
struct idt_ptr { unsigned short limit; unsigned int base; } __attribute__((packed));

static struct idt_entry idt[256];
static struct idt_ptr idtp;

extern void isr0(void);  extern void isr1(void);  extern void isr8(void);
extern void isr13(void); extern void isr14(void); extern void isr32(void);
extern void isr33(void); extern void isr39(void);
extern void ctx_switch_asm(unsigned int *old_sp_save, unsigned int new_sp);

static void outb_p(unsigned short port, unsigned char val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}
static unsigned char inb_p(unsigned short port) {
    unsigned char rv;
    __asm__ volatile ("inb %1, %0" : "=a"(rv) : "Nd"(port));
    return rv;
}
static unsigned long long rdtsc_i(void) {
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
/* PIT channel 0 -> 1000 Hz (divisor 1193 = 0x04A9) */
void pit_init(void) {
    outb_p(0x43, 0x36);
    outb_p(0x40, 0xA9);
    outb_p(0x40, 0x04);
}

static void idt_set_gate(unsigned char num, unsigned int base, unsigned short sel, unsigned char flags) {
    idt[num].base_lo = base & 0xFFFF;
    idt[num].base_hi = (base >> 16) & 0xFFFF;
    idt[num].sel = sel;
    idt[num].zero = 0;
    idt[num].flags = flags;
}

void isr_handler(int int_no);

void idt_init(void) {
    idtp.limit = (sizeof(struct idt_entry) * 256) - 1;
    idtp.base = (unsigned int)&idt;
    for (int i = 0; i < 256; i++)
        idt_set_gate(i, (unsigned int)&isr32, 0x08, 0x8E);
    idt_set_gate(0,  (unsigned int)&isr0,  0x08, 0x8E);
    idt_set_gate(1,  (unsigned int)&isr1,  0x08, 0x8E);
    idt_set_gate(8,  (unsigned int)&isr8,  0x08, 0x8E);
    idt_set_gate(13, (unsigned int)&isr13, 0x08, 0x8E);
    idt_set_gate(14, (unsigned int)&isr14, 0x08, 0x8E);
    idt_set_gate(32, (unsigned int)&isr32, 0x08, 0x8E);
    idt_set_gate(33, (unsigned int)&isr33, 0x08, 0x8E);
    idt_set_gate(39, (unsigned int)&isr39, 0x08, 0x8E);
    __asm__ volatile ("lidt %0" : : "m"(idtp));
}

void pic_remap(void) {
    outb_p(PIC1_CMD, 0x11); outb_p(PIC2_CMD, 0x11);
    outb_p(PIC1_DATA, 0x20); outb_p(PIC2_DATA, 0x28);
    outb_p(PIC1_DATA, 0x04); outb_p(PIC2_DATA, 0x02);
    outb_p(PIC1_DATA, 0x01); outb_p(PIC2_DATA, 0x01);
    outb_p(PIC1_DATA, 0x00); outb_p(PIC2_DATA, 0x00);
}
static void pic_eoi(unsigned char irq) {
    if (irq >= 8) outb_p(PIC2_CMD, 0x20);
    outb_p(PIC1_CMD, 0x20);
}

#define NTASK 3
#define TASK_STACK 4096
static unsigned int task_stacks[NTASK][TASK_STACK / 4];
static unsigned int task_sp[NTASK];
static unsigned int task_cpu[NTASK];
static int current = 0;
static volatile unsigned long timer_ticks = 0;

/* ---- rdtsc 测量统计 (窗口 IRQ_WIN; handler 只累加, 由 shell 循环打印) ---- */
#define IRQ_WIN 1024
static unsigned long long tsc_prev = 0;
static int tsc_have = 0;
static unsigned long long irq_min = ~0ULL, irq_max = 0, irq_sum = 0, irq_n = 0, irq_sq = 0;
static unsigned long long h_min = ~0ULL, h_max = 0, h_sum = 0, h_n = 0;
static unsigned long long sw_min = ~0ULL, sw_max = 0, sw_sum = 0, sw_n = 0;
static unsigned long long task_out_tsc[NTASK];
static int sched_cnt = 0;
/* 事件/快照 (handler 写, shell 读并打印) */
volatile int sched_evt_ready = 0;
volatile unsigned long sched_evt_seq = 0, sched_evt_tick = 0, sched_evt_from = 0, sched_evt_to = 0;
volatile int jitter_ready = 0;
volatile unsigned long jt_tick = 0, jt_n = 0, jt_mean = 0, jt_min = 0, jt_max = 0, jt_std = 0;
volatile unsigned long jt_hmean = 0, jt_hmax = 0, jt_swmean = 0, jt_swmin = 0, jt_swmax = 0;
static void irq_stats_reset(void) {
    irq_min = ~0ULL; irq_max = 0; irq_sum = 0; irq_n = 0; irq_sq = 0;
    h_min = ~0ULL; h_max = 0; h_sum = 0; h_n = 0;
    sw_min = ~0ULL; sw_max = 0; sw_sum = 0; sw_n = 0;
}

extern void serial_puts(const char *s);
extern void itoa(int v, char *out);
#define NPROC 4
struct proc { int pid; int prio; double phase; double omega; int state; };
extern struct proc procs[NPROC];

static int ticks_per_slice = 10;

static void task_fn(void) {
    __asm__ volatile ("sti");
    volatile unsigned long c = 0;
    for (;;) {
        c++;
        if ((c & 0xFFFFF) == 0) __asm__ volatile ("hlt");
    }
}

void task_init(void) {
    pit_init();   /* 1 kHz 系统时钟 */
    for (int i = 0; i < NTASK; i++) {
        unsigned int *sp = &task_stacks[i][TASK_STACK / 4 - 1];
        *sp = (unsigned int)&task_fn;    /* 返回地址 (ret 弹出 = task_fn) */
        *(sp - 1) = 0;                   /* ebp */
        *(sp - 2) = 0;                   /* ebx */
        *(sp - 3) = 0;                   /* esi */
        *(sp - 4) = 0;                   /* edi */
        task_sp[i] = (unsigned int)(sp - 4); /* 指向 edi 槽 (ctx_switch_asm 恢复顺序) */
        task_cpu[i] = 0;
    }
}

void isr_handler(int int_no) {
    if (int_no == 32) {
        __asm__ volatile ("cli");
        unsigned long long t_now = rdtsc_i();
        if (tsc_have) {
            unsigned long long d = t_now - tsc_prev;
            if (d < irq_min) irq_min = d;
            if (d > irq_max) irq_max = d;
            irq_sum += d; irq_n++; irq_sq += d * d;
        }
        tsc_prev = t_now; tsc_have = 1;
        timer_ticks++;
        pic_eoi(0);   /* EOI 必须先发: 切换后代码流离开本 handler, EOI 永不执行 */
        task_cpu[current]++;
        /* 中断处理成本 (至切换前, 不含任何串口输出) */
        unsigned long long h_d = rdtsc_i() - t_now;
        if (h_d < h_min) h_min = h_d;
        if (h_d > h_max) h_max = h_d;
        h_sum += h_d; h_n++;
        if (task_cpu[current] % ticks_per_slice == 0) {
            sched_cnt++;
            sched_evt_seq = (unsigned long)sched_cnt;
            sched_evt_tick = (unsigned long)timer_ticks;
            sched_evt_from = (unsigned long)current;
            sched_evt_to = (unsigned long)((current + 1) % NTASK);
            sched_evt_ready = 1;
            int prev = current;
            current = (current + 1) % NTASK;
            task_out_tsc[prev] = rdtsc_i();
            ctx_switch_asm(&task_sp[prev], task_sp[current]);
            /* 本任务被重新调度回来: 往返 = now - 本任务被切出时刻 */
            unsigned long long sw_d = rdtsc_i() - task_out_tsc[current];
            if (sw_d < sw_min) sw_min = sw_d;
            if (sw_d > sw_max) sw_max = sw_d;
            sw_sum += sw_d; sw_n++;
            __asm__ volatile ("sti");
        }
        if (timer_ticks % IRQ_WIN == 0 && irq_n > 50) {
            unsigned long long m = (unsigned long long)udiv64_32(irq_sum, irq_n);
            unsigned long long var = (unsigned long long)udiv64_32(irq_sq, irq_n);
            var = (var > m * m) ? (var - m * m) : 0;
            unsigned long long lo = 0, hi = 4194304ULL, mid;
            while (lo < hi) { mid = (lo + hi + 1) / 2; if (mid * mid <= var) lo = mid; else hi = mid - 1; }
            jt_tick = (unsigned long)timer_ticks;
            jt_n = (unsigned long)irq_n;
            jt_mean = (unsigned long)udiv64_32(irq_sum, irq_n);
            jt_min = (unsigned long)irq_min;
            jt_max = (unsigned long)irq_max;
            jt_std = (unsigned long)lo;
            jt_hmean = (unsigned long)udiv64_32(h_sum, h_n ? h_n : 1);
            jt_hmax = (unsigned long)h_max;
            jt_swmean = (unsigned long)udiv64_32(sw_sum, sw_n ? sw_n : 1);
            jt_swmin = (unsigned long)sw_min;
            jt_swmax = (unsigned long)sw_max;
            jitter_ready = 1;
            irq_stats_reset();
        }
        __asm__ volatile ("sti");
    } else if (int_no == 33) {
        extern void kb_irq(void);
        kb_irq();
        pic_eoi(1);
    } else {
        pic_eoi(int_no >= 32 ? int_no - 32 : int_no);
    }
}

unsigned long get_ticks(void) { return timer_ticks; }
int get_current_task(void) { return current; }
unsigned long get_task_cpu(int i) { return task_cpu[i]; }
