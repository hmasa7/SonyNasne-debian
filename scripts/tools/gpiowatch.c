/* gpiowatch: SoC の GPIO ポート A〜J・L の入力レジスタ(*_IN)を読むだけで見張り、値が変わったビットを時刻つきで出す。
 * libc 不使用(静的、素の syscall)。/dev/mem は読み取り専用で開き、何も書かない。
 *   gpiowatch <秒> [<ポート>=<16進マスク>]...   指定の秒数だけ見張る。最初に全ポートの値、変化のたびに 1 行、最後にビットごとの変化の回数を出す
 *     例: gpiowatch 90 D=3f I=30   (ポート D の bit0〜5、I の bit4・5 は、行には出さず回数だけ数える。常に動いている線を外すため)
 * 用途: 電源ボタンの長押しなど、MCU から SoC への信号の線を探す(docs/06)。
 * 入力レジスタ(XC_GPIO_x_IN、物理 0x1fff0000 + 0xFC00 + 0x10×ポート)は、読んでも状態が変わらない(割り込みの状態のレジスタは読まない)。
 * 待たずに読み続ける(sched_yield だけ)ので、nice -n 19 で動かす。I2C0 の線(ポート I の bit 4・5)は MCU との通信のたびに変わる。
 * ビルド: mipsel-linux-gnu-gcc -nostdlib -static -fno-pic -mno-abicalls -mips32r2 -O2 -ffreestanding -fno-tree-loop-distribute-patterns -fno-stack-protector -e __start
 */
#define SYS_exit   4001
#define SYS_write  4004
#define SYS_open   4005
#define SYS_close  4006
#define SYS_munmap 4091
#define SYS_sched_yield 4162
#define SYS_mmap2  4210
#define SYS_clock_gettime 4263

#define GPIO_PHYS_PAGE 0x1ffff000UL
#define MAXLINES 3000

static long sys6(long n, long a, long b, long c, long d, long e, long f) {
    register long v0 __asm__("$2") = n;
    register long a0 __asm__("$4") = a;
    register long a1 __asm__("$5") = b;
    register long a2 __asm__("$6") = c;
    register long a3 __asm__("$7") = d;
    __asm__ volatile(
        ".set push\n.set noat\n"
        "subu $29,$29,32\n"
        "sw %5,16($29)\n"
        "sw %6,20($29)\n"
        "syscall\n"
        "addu $29,$29,32\n"
        ".set pop\n"
        : "+r"(v0), "+r"(a3)
        : "r"(a0), "r"(a1), "r"(a2), "r"(e), "r"(f)
        : "memory", "$1", "$3", "$8", "$9", "$10", "$11", "$12", "$13", "$14", "$15", "$24", "$25", "hi", "lo");
    return a3 ? -v0 : v0;
}
#define sys3(n, a, b, c) sys6(n, a, b, c, 0, 0, 0)

static char obuf[4096];
static unsigned long olen;
static void flush(void) { if (olen) sys3(SYS_write, 1, (long)obuf, olen); olen = 0; }
static void wc(char c) { if (olen >= sizeof(obuf)) flush(); obuf[olen++] = c; }
static void ws(const char *s) { while (*s) wc(*s++); }
static void hex(unsigned long v, int digits) { int i; for (i = digits - 1; i >= 0; i--) { int n = (v >> (i * 4)) & 0xf; wc(n < 10 ? '0' + n : 'a' + n - 10); } }
static void dec(unsigned long v) { char b[12]; int i = 0; do { b[i++] = '0' + v % 10; v /= 10; } while (v); while (i) wc(b[--i]); }
static unsigned long parse_dec(const char *s) { unsigned long v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return v; }

struct ts { long sec, nsec; };
static unsigned long now_ms(void) { struct ts t; sys3(SYS_clock_gettime, 1 /*CLOCK_MONOTONIC*/, (long)&t, 0); return (unsigned long)t.sec * 1000 + t.nsec / 1000000; }

static const char names[] = "ABCDEFGHIJL";
static const unsigned short offs[] = { 0xc00, 0xc10, 0xc20, 0xc30, 0xc40, 0xc50, 0xc60, 0xc70, 0xc80, 0xc90, 0xcb0 };
#define NPORT 11
static unsigned long counts[NPORT][24];
static unsigned long quiet[NPORT];
static unsigned long parse_hex(const char *s) { unsigned long v = 0; for (; *s; s++) { int n = *s >= '0' && *s <= '9' ? *s - '0' : (*s | 32) - 'a' + 10; v = v * 16 + n; } return v; }

int main_c(long *sp) {
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    unsigned long secs = argc >= 2 ? parse_dec(argv[1]) : 60;
    int i;
    for (i = 2; i < argc; i++) {
        int p2;
        if (argv[i][0] && argv[i][1] == '=') for (p2 = 0; p2 < NPORT; p2++) if (names[p2] == argv[i][0]) quiet[p2] = parse_hex(argv[i] + 2);
    }
    long fd = sys3(SYS_open, (long)"/dev/mem", 0 /*O_RDONLY*/ | 04010000 /*O_SYNC*/, 0);
    if (fd < 0) { ws("open /dev/mem failed\n"); flush(); return 2; }
    long m = sys6(SYS_mmap2, 0, 0x1000, 1 /*PROT_READ*/, 1 /*MAP_SHARED*/, fd, GPIO_PHYS_PAGE >> 12);
    if (m < 0 && m > -4096) { ws("mmap failed\n"); flush(); return 3; }
    volatile unsigned long *base = (volatile unsigned long *)m;
    unsigned long prev[NPORT], cur, t0 = now_ms(), t, lines = 0, loops = 0;
    int p, b;
    ws("start (ms 0)");
    for (p = 0; p < NPORT; p++) { prev[p] = base[offs[p] / 4] & 0xffffff; ws(" "); wc(names[p]); ws("="); hex(prev[p], 6); }
    ws("\n"); flush();
    for (;;) {
        for (p = 0; p < NPORT; p++) {
            cur = base[offs[p] / 4] & 0xffffff;
            if (cur != prev[p]) {
                unsigned long d = cur ^ prev[p];
                for (b = 0; b < 24; b++) if (d & (1UL << b)) counts[p][b]++;
                if ((d & ~quiet[p]) && lines < MAXLINES) {
                    dec(now_ms() - t0); ws(" "); wc(names[p]); ws(" "); hex(prev[p], 6); ws("->"); hex(cur, 6); ws(" bits");
                    for (b = 0; b < 24; b++) if (d & ~quiet[p] & (1UL << b)) { ws(" "); dec(b); ws((cur >> b) & 1 ? "H" : "L"); }
                    ws("\n"); flush(); lines++;
                }
                prev[p] = cur;
            }
        }
        loops++;
        if ((loops & 255) == 0) {
            t = now_ms() - t0;
            if (t >= secs * 1000) break;
            sys3(SYS_sched_yield, 0, 0, 0);
        }
    }
    ws("end (ms "); dec(now_ms() - t0); ws(", loops "); dec(loops); ws(", lines "); dec(lines); ws(lines >= MAXLINES ? ", 以降の行は省略" : ""); ws(")\n");
    ws("bit changes:");
    for (p = 0; p < NPORT; p++) for (b = 0; b < 24; b++) if (counts[p][b]) { ws(" "); wc(names[p]); dec(b); ws("="); dec(counts[p][b]); }
    ws("\n"); flush();
    sys3(SYS_munmap, m, 0x1000, 0);
    sys3(SYS_close, fd, 0, 0);
    return 0;
}

__asm__(".text\n.globl __start\n.ent __start\n__start:\n"
        "move $4,$29\n"
        "subu $29,$29,32\n"
        "jal main_c\n"
        "nop\n"
        "move $4,$2\n"
        "li $2,4001\n"
        "syscall\n"
        ".end __start\n");
