/* kb.c — PS/2 键盘驱动 (IRQ1) + 裸机命令 shell */
#define KB_DATA 0x60
#define KB_BUF 128

static char kb_buf[KB_BUF];
static int kb_len = 0;
static volatile int cmd_ready = 0;

static unsigned char inb_k(unsigned short port) {
    unsigned char rv;
    __asm__ volatile ("inb %1, %0" : "=a"(rv) : "Nd"(port));
    return rv;
}

/* US 布局扫描码 -> ASCII (make codes), 0 = 忽略 */
static const char sc_map[128] = {
    0,27,49,50,51,52,53,54,55,56,57,58,45,61,8,9,
    113,119,101,114,116,121,117,105,111,112,91,93,10,0,97,115,
    100,102,103,104,106,107,108,59,39,96,0,92,122,120,99,118,
    98,110,109,44,46,47,0,0,0,32,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};

extern void serial_puts(const char *s);
extern void serial_putc(char c);
extern void vga_putc(char c);

void kb_irq(void) {
    unsigned char sc = inb_k(KB_DATA);
    if (sc & 0x80) return;
    char ch = sc_map[sc & 0x7F];
    if (!ch) return;
    if (ch == '\n') {
        kb_buf[kb_len] = 0;
        cmd_ready = 1;
    } else if (ch == '\b') {
        if (kb_len > 0) { kb_len--; serial_puts("\b \b"); }
    } else if (kb_len < KB_BUF - 1) {
        kb_buf[kb_len++] = ch;
        serial_putc(ch);
        vga_putc(ch);
    }
}

int kb_getline(char *out, int max) {
    if (!cmd_ready) return 0;
    int n = kb_len;
    for (int i = 0; i < n && i < max - 1; i++) out[i] = kb_buf[i];
    out[n < max ? n : max - 1] = 0;
    kb_len = 0;
    cmd_ready = 0;
    return n;
}

void kb_init(void) {
    kb_len = 0;
    cmd_ready = 0;
}
