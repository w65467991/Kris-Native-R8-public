/* Tiny AP images for the recovery runs in the emulator. Never for the glasses.
 * MODE: 1 hang at once, 2 fault at once, 3 run and never confirm, 4 run, then reset itself,
 *       5 confirm, 6 write RBK! and reset, 7 ask for the recovery (sw_bootmode) and reset, 8 watchdog then hang.
 * The recipes are those of docs/BOOT-AND-ROLLBACK.md section 4. */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define RAM __attribute__((section(".ramtext"), noinline, long_call))
#ifndef SECONDS
#define SECONDS 5
#endif

extern uint32_t ram_load[], ram_start[], ram_end[];

static void irq_off(void) { __asm volatile("cpsid i"); }

static void text(const char *s)
{
    for (; *s; s++) { while (REG(0x4000b018) & 32) { } REG(0x4000b000) = (uint8_t)*s; }
}

static void hex(uint32_t v)
{
    char b[10]; int i;
    for (i = 0; i < 8; i++, v <<= 4) b[i] = "0123456789abcdef"[v >> 28];
    b[8] = ' '; b[9] = 0; text(b);
}

static void wait_ms(uint32_t ms) { uint32_t t = REG(0x40080050); while (REG(0x40080050) - t < ms * 16) { } }

static void __attribute__((noreturn)) soc_reset(void)          /* 4.1 */
{
    static const uint16_t keep[] = {0x88, 0x90, 0xb0, 0xe8, 0x24, 0x2c, 0x16c, 0xd4, 0x144};
    unsigned i;
    irq_off();
    REG(0x40080084) = 1;
    for (i = 0; i < 9; i++) REG(0x40080000 + keep[i]) = 0xffff;
    REG(0x400800c8) = 0x4000;
    for (;;) { }
}

/* 4.4: NOR controller at 0x40190000, two chips in parallel, code in SRAM, interrupts off. */
#define NOR 0x40190000u
RAM static void nor_idle(void) { while (REG(NOR + 0xc) & 1) { } }
RAM static void nor_cmd(uint32_t cmd, uint32_t addr) { nor_idle(); REG(NOR + 4) &= ~1u; REG(NOR) = cmd | addr << 8; }
RAM static void nor_ready(void)
{
    uint32_t a;
    do {
        nor_idle();
        REG(NOR + 0x18) = 1;
        REG(NOR + 4) = (REG(NOR + 4) & ~(0x1fffu << 12)) | 2u << 12 | 1;
        REG(NOR) = 0x05 | 0x100 | 2u << 13;
        nor_idle();
        while (((REG(NOR + 0xc) >> 4) & 31) < 2) { }
        a = *(volatile uint8_t *)(uintptr_t)(NOR + 0x10);      /* both chips, one nibble each per byte: high, then low */
        a |= *(volatile uint8_t *)(uintptr_t)(NOR + 0x10);
        REG(NOR + 4) &= ~1u;
    } while (a & 0x11);
}
RAM static void nor_sector(uint32_t offset, const uint8_t *data)   /* 8 KB, offset aligned */
{
    uint32_t page, i, hold = REG(NOR + 0x34), dual = REG(NOR + 0x204);
    REG(NOR + 0x34) = hold | 0x100;
    nor_idle();
    REG(NOR + 0x204) = dual | 1u << 19 | 1u << 21;                 /* both chips, commands copied to both */
    nor_cmd(0x06, 0); nor_cmd(0x20, offset); nor_ready();
    REG(NOR + 0x204) = (dual | 1u << 19) & ~(1u << 21);            /* data split between the chips */
    for (page = 0; page < 0x2000; page += 512) {
        nor_idle();
        REG(NOR + 0x18) = 2;
        REG(NOR + 4) = (REG(NOR + 4) & ~(0x1fffu << 12)) | 512u << 12;
        nor_cmd(0x06, 0);
        nor_cmd(0x02, offset + page);
        for (i = 0; i < 512; i++) {
            while (!((REG(NOR + 0xc) >> 9) & 31)) { }
            *(volatile uint8_t *)(uintptr_t)(NOR + 8) = data[page + i];
        }
        nor_ready();
    }
    REG(NOR + 0x204) = dual;
    REG(NOR + 0x34) = hold;
}

static uint8_t sector[0x2000];
static void flag_word(uint32_t offset, uint32_t value)
{
    uint32_t i;
    irq_off();
    for (i = 0; i < 0x2000; i += 4) *(uint32_t *)(void *)(sector + i) = REG(0x30188000 + i);
    *(uint32_t *)(void *)(sector + offset) = value;
    nor_sector(0x188000, sector);
}

static void bootmode(uint32_t set, uint32_t clear) { REG(0x40080038) = ((REG(0x40080038) | set) & ~clear) & ~0xfu; }

__attribute__((used, noreturn)) void tiny_main(void)
{
    uint32_t i, *d = ram_start, *s = ram_load;
    while (d < ram_end) *d++ = *s++;
    REG(0x4000b02c) = 3u << 5; REG(0x4000b030) = 0x101;
    text("\r\nTINY-AP: mode "); hex(MODE); text("state "); hex(REG(0x30188024)); text("attempts "); hex(REG(0x30188038)); text("\r\n");
    if (MODE == 5) {                                               /* 4.3 confirm */
        wait_ms(200);
        if (REG(0x30188020) != 0x4f544156) flag_word(0x20, 0x4f544156);
        flag_word(0x24, 0xffffffff);
        text(REG(0x30188024) == 0xffffffff && REG(0x30188020) == 0x4f544156 ? "TINY-AP: confirmed\r\n" : "TINY-AP: confirm FAILED\r\n");
    }
    if (MODE == 8) {                                               /* section 7: 2 s load, so reset after 4 s */
        REG(0x40082c00) = 0x1acce551; REG(0x40082000) = 2 * 16384 - 1; REG(0x4008200c) = 1; REG(0x40082008) = 3; REG(0x40082c00) = 1;
        for (;;) { }
    }
    for (i = 0; i < SECONDS; i++) { text("TINY-AP: alive\r\n"); wait_ms(1000); }
    if (MODE == 4) { text("TINY-AP: reset\r\n"); bootmode(0x10000, 0x800000); soc_reset(); }
    if (MODE == 6) {
        if (REG(0x30188020) != 0x4f544156) flag_word(0x20, 0x4f544156);
        flag_word(0x24, 0x52424b21);
        text("TINY-AP: RBK! written\r\n"); bootmode(0x10000, 0); soc_reset();
    }
    if (MODE == 7) { text("TINY-AP: enter recovery\r\n"); bootmode(0x810000, 0); REG(0x20100400) = 0; soc_reset(); }
    for (;;) { text("TINY-AP: alive\r\n"); wait_ms(1000); }
}

/* First instruction at 0x10190010. */
__attribute__((section(".entry"), naked, used, noreturn)) void entry(void)
{
#if MODE == 1
    __asm volatile("b .");
#elif MODE == 2
    __asm volatile("udf #0");
#else
    __asm volatile("cpsid i\n movw r0, #0x8000\n movt r0, #0x2020\n msr msp, r0\n b.w tiny_main");
#endif
}

__attribute__((section(".info"), used)) const char build_info[] = "\nCHIP=best1700\nKERNEL=TINY\nSW_VER=\"Tiny AP\"\nBUILD_VER=\"" VERSION "\"\n";
__attribute__((section(".head"), used)) const uint32_t head[4] = {0xffffffff, 0x00050000, 0, 0};
__attribute__((section(".tail"), used)) const uint32_t tail[2] = {0xbe57341d, 0x30190000};
