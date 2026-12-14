/* Host execution of the BSP with CMU set/clear pairs, counters and a PMU register file. */
#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#define SYSFREQ_HOST
#include "../../bsp/sysfreq.c"

struct write { uint32_t address, value; };
static struct write writes[128];
static unsigned count, checks, lines, pmu_reads, fuse_reads, pll_reads;
static uint32_t c60, c70, cpll, aon4c, aon184, debug, dwt, slow, fast;
static uint16_t pmu[0x116];
static bool in_irq, mutex, masked, lock_stops, lock_on_power, slow_stops;
static unsigned ignore_high_clear, ignore_low_clear;
static uint16_t pll_number = 0x9ba6;
static bool fault_expected;
static jmp_buf fault_recovery;

#define CHECK(e) do { \
    if (!(e)) { fprintf(stderr, "check failed at line %d: %s\n", __LINE__, #e); exit(1); } \
    checks++; \
} while (0)

uint32_t sysfreq_test_read(uint32_t address)
{
    switch (address) {
    case CLOCK: return c60;
    case DIV: return c70;
    case PLL: return cpll;
    case PSRAM: return aon4c;
    case PSRAM_GATE: return aon184;
    case FAST: return fast += 6;
    case SLOW: return slow_stops ? slow : ++slow;
    case DEMCR: return debug;
    case DWT_CTRL: return dwt;
    case DWT_CYCCNT: return slow * 2929;
    default: return 0;
    }
}

static void record(uint32_t at, uint32_t value)
{
    assert(count < sizeof writes / sizeof *writes);
    writes[count++] = (struct write){at, value};
}

void sysfreq_test_write(uint32_t address, uint32_t value)
{
    record(address, value);
    if (address == CLOCK || address == CLEAR || address == DIV) assert(masked && mutex);
    switch (address) {
    case CLOCK: c60 |= value; break;
    case CLEAR:
        if (value == 0x02000020 && ignore_high_clear) ignore_high_clear--;
        else if (value == 0x02000800 && ignore_low_clear) ignore_low_clear--;
        else c60 &= ~value;
        break;
    case DIV: c70 = value; break;
    case PLL:
        cpll |= value;
        if (value == PLL_POWER && lock_on_power) cpll |= PLL_LOCK;
        if (lock_stops) cpll &= ~PLL_LOCK;
        break;
    case PLL_CLEAR: cpll &= ~value; break;
    case DEMCR: debug = value; break;
    case DWT_CTRL: dwt = value; break;
    default: abort();
    }
}

bool sysfreq_test_in_thread(void) { return !in_irq && !masked; }
_Noreturn void sysfreq_test_fault(uint32_t raw)
{
    (void)raw;
    assert(fault_expected && masked);
    longjmp(fault_recovery, 1);
}

uint32_t io_irq_save(void) { bool old = masked; masked = true; return old; }
void io_irq_restore(uint32_t old) { masked = old; }
void io_lock(enum io_lock id) { assert(id == IO_LOCK_SYSFREQ && !mutex && !masked); mutex = true; }
void io_unlock(enum io_lock id) { assert(id == IO_LOCK_SYSFREQ && mutex && !masked); mutex = false; }

int io_pmu_read(unsigned reg, uint16_t *value)
{
    assert(mutex && !masked);
    pmu_reads++;
    *value = pmu[reg];
    return 0;
}

int io_pmu_write(unsigned reg, uint16_t value)
{
    /* The module never writes the PMU: the rail stays as BOOT2 left it. */
    fprintf(stderr, "PMU write %02x=%04x\n", reg, value);
    abort();
}

int io_fuse(unsigned word, uint16_t *value)
{
    assert(mutex && !masked);
    assert(word == 7 || word == 8 || word == 0x13 || word == 0x1a || word == 0x3c);
    fuse_reads++;
    *value = 0;
    return 0;
}

int io_syspll_read(uint16_t words[4])
{
    assert(mutex && !masked);
    pll_reads++;
    words[0] = pll_number; words[1] = 0x20c4; words[2] = 6; words[3] = 0;
    return 0;
}

static void log_line(const char *line)
{
    assert(!masked && !mutex && !strncmp(line, "sysfreq ", 8));
    lines++;
}

static void reset(uint32_t core, uint32_t psram, uint32_t pll)
{
    memset(&state, 0, sizeof state);
    memset(pmu, 0, sizeof pmu);
    pmu[0] = 0x18f0; pmu[1] = 0x0650; pmu[0x4a] = pmu[0x15] = 0x43;
    /* The owner's glasses under BOOT2, as image 213 read them (docs/TRIAL-213-RESULT.md). */
    pmu[0x0d] = 0xa299; pmu[0x46] = 0x4c84; pmu[0x74] = 0x4084;
    pmu[0x115] = 0x5a8e; pmu[0x72] = 0x198e;
    c60 = core; c70 = 0x1060100c; cpll = pll; aon4c = psram; aon184 = 0x2000;
    debug = 4; dwt = 0x10; fast = slow = 0;
    mutex = masked = in_irq = lock_stops = lock_on_power = slow_stops = fault_expected = false;
    count = lines = pmu_reads = fuse_reads = pll_reads = ignore_high_clear = ignore_low_clear = 0;
    pll_number = 0x9ba6;
    sysfreq_set_log(log_line);
    CHECK(lines == 2 && debug == 0x1000004 && dwt == 0x11 && state.initial_khz == 47989 && state.initial_fast);
    count = 0;
}

static void governor(void)
{
    reset(0x700, PSRAM_PLL, PLL_POWER | PLL_LOCK);
    CHECK(state.top == USERS && !sysfreq_sleep_blocked());
    CHECK(!sysfreq_request(63, 0) && state.top == 63 && revise(0) == FLOOR);
    CHECK(!sysfreq_request(22, 2) && state.top == 22);
    CHECK(!sysfreq_request(9, 8) && state.top == 9);
    CHECK(!sysfreq_request(2, 8) && state.top == 2);
    CHECK(!sysfreq_request(5, 8) && state.top == 5);
    CHECK(!sysfreq_request(22, 1) && state.top == 5 && state.votes[22] == 1);
    sysfreq_release(5);
    CHECK(state.top == 2 && !state.votes[5]);
    sysfreq_release(2);
    CHECK(state.top == 9);
    sysfreq_release(9);
    sysfreq_release(22);
    CHECK(sysfreq_level() == FLOOR && state.top == 0 && !count);
    CHECK(sysfreq_request(64, 0) == -EINVAL && sysfreq_request(0, 0x14) == -EINVAL);
    in_irq = true;
    CHECK(sysfreq_request(0, 0) == -EBUSY);
    in_irq = false;
    masked = true;
    CHECK(sysfreq_request(0, 0) == -EBUSY && masked);
    masked = false;
    CHECK(!pmu_reads && !fuse_reads);
    reset(0x100, PSRAM_PLL, PLL_POWER | PLL_LOCK);
    CHECK(sysfreq_level() == 7 && sysfreq_request(0, 0) == -EIO && !count);
    reset(0x800, PSRAM_PLL, PLL_POWER | PLL_LOCK);
    CHECK(sysfreq_level() == 0x0f && sysfreq_request(0, 0x13) == -EIO && !count);
}

static void pll(void)
{
    /* The LCDC's users: never refused, from any context, 0x20 written whatever the lock poll found (hal_cmu_pll_enable). */
    reset(0x700, PSRAM_PLL, PLL_POWER | PLL_LOCK);
    CHECK(state.pll_users == PSRAM_USER);
    CHECK(!sysfreq_pll_take(SYSFREQ_PLL_PIXEL) && !sysfreq_sleep_blocked() && count == 1 && writes[0].address == PLL && writes[0].value == 0x20);
    masked = true;
    CHECK(!sysfreq_pll_take(SYSFREQ_PLL_QSPI) && count == 2);
    masked = false;
    sysfreq_pll_give(SYSFREQ_PLL_PSRAM);
    sysfreq_pll_give(SYSFREQ_PLL_PIXEL);
    CHECK(state.pll_users == (PSRAM_USER | (1 << SYSFREQ_PLL_QSPI)) && count == 2);
    sysfreq_pll_give(SYSFREQ_PLL_QSPI);
    CHECK(state.pll_users == PSRAM_USER && count == 2 && !sysfreq_sleep_blocked());
    cpll = PLL_POWER;
    slow_stops = true;
    CHECK(!sysfreq_pll_take(SYSFREQ_PLL_PIXEL) && state.pll_users == (PSRAM_USER | (1 << SYSFREQ_PLL_PIXEL)) && count == 3);
    slow_stops = false;
    cpll = PLL_POWER | PLL_LOCK;
    lock_stops = true;
    CHECK(!sysfreq_pll_take(SYSFREQ_PLL_QSPI) && count == 4);
    lock_stops = false;
    CHECK(sysfreq_pll_take(16) == -EINVAL && sysfreq_pll_take(SYSFREQ_PLL_SYSTEM) == -EINVAL && sysfreq_pll_take(SYSFREQ_PLL_PSRAM) == -EINVAL);
    /* PSRAM not verified on the PLL: the first LCDC user powers it as the display did before this module; no user ever powers it down. */
    reset(0x700, PSRAM_PLL, 0);
    CHECK(!state.pll_users);
    lock_on_power = true;
    CHECK(!sysfreq_pll_take(6) && writes[0].address == PLL && writes[0].value == 2 && writes[count - 1].value == 0x20);
    unsigned before = count;
    CHECK(!sysfreq_pll_take(13) && count == before + 1);
    sysfreq_pll_give(6);
    sysfreq_pll_give(13);
    CHECK(!state.pll_users && count == before + 1 && cpll == 0x22);
    reset(0x00c00718, 0x00400000, 0x22);
    CHECK(state.nor_pll && !sysfreq_pll_take(6));
    sysfreq_pll_give(6);
    CHECK(count == 1 && cpll == 0x22 && !sysfreq_sleep_blocked());
}

#if SYSFREQ_PROFILE_KNOWN
static void ordered(void)
{
    static const struct write up[] = {
        {PLL,0x20}, {DIV,0x1060100c}, {CLOCK,0x20}, {CLOCK,0x1000}, {CLOCK,0x1b00}, {CLEAR,0x02000020},
    };
    static const struct write down[] = {
        {DIV,0x1060100c}, {CLOCK,0x700}, {CLEAR,0x02000800}, {CLEAR,0x1000}, {CLEAR,0x20},
    };
    reset(0x700, PSRAM_PLL, PLL_POWER | PLL_LOCK);
    CHECK(!sysfreq_request(29, 0x13) && sysfreq_level() == 0x13 && sysfreq_sleep_blocked());
    CHECK(count == sizeof up / sizeof *up && !memcmp(writes, up, sizeof up) && pmu_reads == 9 && pll_reads == 1);
    count = 0;
    sysfreq_release(29);
    CHECK(count == sizeof down / sizeof *down && !memcmp(writes, down, sizeof down) && pmu_reads == 9 && pll_reads == 1);
    CHECK(sysfreq_level() == FLOOR && !sysfreq_sleep_blocked() && c60 == 0x700);
    CHECK(lines == 6);
    CHECK(!sysfreq_request(63, 0x0f) && state.applied == 0x0f && (c60 & SYSTEM_BITS) == 0x500);
    CHECK(!sysfreq_request(0, 0x10) && state.applied == 0x10);
    CHECK(!sysfreq_request(29, 0x13) && state.applied == 0x13);
    count = 0;
    CHECK(!sysfreq_request(12, 0x13) && state.top == 12 && count == 0);
    sysfreq_release(12);
    CHECK(state.top == 29 && count == 0);
    sysfreq_release(29);
    CHECK(state.applied == 0x10 && count == 5 && state.pll_users == (PSRAM_USER | 1));
    sysfreq_release(0);
    CHECK(state.applied == 0x0f && state.pll_users == PSRAM_USER);
    sysfreq_release(63);
    CHECK(state.applied == FLOOR);
}

static void failures(void)
{
    /* Any rail word other than BOOT2's refuses the raise before a write, with both profile lines. */
    static const unsigned regs[] = { 0x0d, 0x46, 0x74, 0x115, 0x72, 0x72 }, flips[] = { 0x0100, 0x0001, 0x0001, 0x0100, 0x0100, 0x0001 };
    for (unsigned r = 0; r < 6; r++) {
        reset(0x700, PSRAM_PLL, 0x22);
        pmu[regs[r]] ^= flips[r];
        CHECK(sysfreq_request(29, 0x13) == -EIO && !count && lines == 4 && !state.votes[29] && pll_reads == 1);
    }
    /* Bits outside the compared fields do not matter. */
    reset(0x700, PSRAM_PLL, 0x22);
    pmu[0x0d] ^= 0x1000; pmu[0x74] ^= 0x0100; pmu[0x72] ^= 0xc000;
    CHECK(!sysfreq_request(29, 0x13) && sysfreq_level() == 0x13);
    sysfreq_release(29);
    reset(0x700, PSRAM_PLL, 0x22);
    pmu[0x4a] = 0x03;
    CHECK(sysfreq_request(29, 0x13) == -EIO && !count && lines == 4);
    reset(0x700, PSRAM_PLL, 0x22);
    pll_number = 0x9ba7;
    CHECK(sysfreq_request(29, 0x13) == -EIO && !count && lines == 4 && pll_reads == 2);
    reset(0x700, 0x00400000, 0x22);
    CHECK(!state.psram_pll && sysfreq_request(29, 0x13) == -EIO && !count && lines == 4);
    reset(0x700, PSRAM_PLL, 0x22);
    pmu[1] = 0x1050;
    unsigned reads = pmu_reads, fuses = fuse_reads;
    CHECK(sysfreq_request(29, 0x13) == -EIO && !count && pmu_reads == reads + 2 && fuse_reads == fuses);
    pmu[1] = 0x0650;
    cpll = PLL_POWER;
    CHECK(sysfreq_request(29, 0x13) == -EIO && !count);
    cpll = 0x22;
    ignore_high_clear = 1;
    CHECK(sysfreq_request(29, 0x13) == -EIO && c60 == 0x700 && state.pll_users == PSRAM_USER && !state.votes[29]);
    CHECK(!sysfreq_request(29, 0x13) && c60 == 0x1f00 && state.pll_users == (PSRAM_USER | 1));
    /* A lowering does not read the PMU: a rail that moved meanwhile does not keep the clock up. */
    count = 0;
    reads = pmu_reads;
    pmu[0x46] = 0x4c75;
    sysfreq_release(29);
    CHECK(c60 == 0x700 && sysfreq_level() == FLOOR && state.pll_users == PSRAM_USER && pmu_reads == reads && count == 5);
    /* A lowering the mux does not take rolls back to 0x13 and keeps the vote; the next release lowers. */
    pmu[0x46] = 0x4c84;
    CHECK(!sysfreq_request(29, 0x13));
    ignore_low_clear = 1;
    CHECK(sysfreq_request(29, 0) == -EIO && c60 == 0x1f00 && state.votes[29] == 0x13 && sysfreq_level() == 0x13 && (state.pll_users & 1));
    sysfreq_release(29);
    CHECK(c60 == 0x700 && sysfreq_level() == FLOOR && state.pll_users == PSRAM_USER);
    count = 0;
    ignore_high_clear = ignore_low_clear = 1;
    fault_expected = true;
    if (!setjmp(fault_recovery)) {
        (void)sysfreq_request(29, 0x13);
        abort();
    }
    CHECK(masked && (state.pll_users & 1));
}
#else
static void unqualified(void)
{
    reset(0x700, PSRAM_PLL, 0x22);
    CHECK(sysfreq_request(29, 0x13) == -EIO && !count && !state.votes[29]);
    CHECK(pmu_reads == 9 && fuse_reads == 5 && pll_reads == 1 && lines == 4);
    CHECK(sysfreq_level() == FLOOR && c60 == 0x700);
}
#endif

#if SYSFREQ_PROFILE_KNOWN
/* 212's entry word had NOR1's bit 23 set (cmu60 0081e702); storage.c's chip_open clears the field when the update receiver starts, after
   our start-up copy. A transition must preserve the NOR fields as they are when it begins, not as they were at start-up. */
static void nor_moved(void)
{
    reset(0x00800700, PSRAM_PLL, PLL_POWER | PLL_LOCK);
    CHECK(state.nor_pll);
    c60 &= ~0x00800000u;
    CHECK(!sysfreq_request(29, 0x13) && sysfreq_level() == 0x13 && !(c60 & (NOR0_BITS | NOR1_BITS)));
    sysfreq_release(29);
    CHECK(sysfreq_level() == FLOOR && c60 == 0x700);
    reset(0x00800700, PSRAM_PLL, PLL_POWER | PLL_LOCK);
    CHECK(!sysfreq_request(29, 0x13) && (c60 & NOR1_BITS) == 0x00800000u);     /* and kept when it stays */
    sysfreq_release(29);
    CHECK(c60 == 0x00800700);
}
#endif

int main(void)
{
    governor();
    pll();
#if SYSFREQ_PROFILE_KNOWN
    ordered();
    failures();
    nor_moved();
#else
    unqualified();
#endif
    printf("%u sysfreq host checks passed (profile=%d)\n", checks, SYSFREQ_PROFILE_KNOWN);
}
