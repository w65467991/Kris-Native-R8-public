/* BES1700 AP system selector and SYSPLL ownership. See docs/hw/boot.md and stock-audio study part 18. */
#include <errno.h>
#include <stdio.h>

#include "boot.h"
#include "input.h"
#include "sysfreq.h"

#define CMU 0x40000000u
#define AON 0x40080000u
#define FAST (CMU + 0x288)
#define SLOW (AON + 0x50)
#define CLOCK (CMU + 0x60)
#define CLEAR (CMU + 0x64)
#define DIV (CMU + 0x70)
#define PLL (CMU + 0xe4)
#define PLL_CLEAR (CMU + 0xe8)
#define PSRAM (AON + 0x4c)
#define PSRAM_GATE (AON + 0x184)
#define DEMCR 0xe000edfcu
#define DWT_CTRL 0xe0001000u
#define DWT_CYCCNT 0xe0001004u

enum {
    FLOOR = 0x0b, USERS = 64, PLL_USERS = 15,
    SYSTEM_BITS = 0x02001f20u, NOR0_BITS = 0x0400001fu, NOR1_BITS = 0x08f80000u,
    PSRAM_BITS = 0x67c00000u, PSRAM_PLL = 0x00c00000u,
    DIV_BITS = 0x00600000u, SYSPLL_SEL = 0x1000,
    PLL_POWER = 0x02, PLL_LOCK = 0x20, PSRAM_USER = 1u << SYSFREQ_PLL_PSRAM,
};

#ifdef SYSFREQ_HOST
#include "sysfreq_host.h"
#define READ(address) sysfreq_test_read(address)
#define WRITE(address, value) sysfreq_test_write(address, value)
#define ITCM __attribute__((noinline))
#define BARRIER() ((void)0)
#define in_thread() sysfreq_test_in_thread()
#define clock_fault(raw) sysfreq_test_fault(raw)
#else
#define REG(address) (*(volatile uint32_t *)(uintptr_t)(address))
#define READ(address) REG(address)
#define WRITE(address, value) (REG(address) = (value))
#define ITCM __attribute__((section(".itcm"), noinline, long_call, optimize("no-jump-tables")))
#define BARRIER() __asm__ volatile("dsb sy\n\tisb" ::: "memory")
static bool in_thread(void)
{
    uint32_t ipsr, primask, basepri, faultmask;
    __asm__ volatile("mrs %0, ipsr\n\tmrs %1, primask\n\tmrs %2, basepri\n\tmrs %3, faultmask"
                     : "=r"(ipsr), "=r"(primask), "=r"(basepri), "=r"(faultmask));
    return !(ipsr | primask | basepri | faultmask);
}

extern void boot_reset_chip_itcm(void) __attribute__((noreturn, long_call));
static ITCM __attribute__((noreturn)) void clock_fault(uint32_t raw)
{
    static volatile char reason[] = "sysfreq transition rollback";
    __asm__ volatile("cpsid i" ::: "memory");
    volatile struct boot_record *record = (volatile void *)BOOT_RECORD_BASE;
    if (record->reason == BOOT_RAN) {
        record->caller = raw;
        for (unsigned i = 0; i < sizeof reason; i++) record->text[i] = reason[i];
        record->reason = BOOT_PANIC;
    }
    BARRIER();
    boot_reset_chip_itcm();
}
#endif

enum rail_index { LDO6, DCDC, DCDC_ALT, LDO10, LDO_ALT, RAIL_REGS };
enum trim_index { DCDC_FUSE, DCDC_A_FUSE, DCDC_S_FUSE, LDO_FUSE, EFF_FUSE, TRIM_WORDS };
struct rail_words { uint16_t code[RAIL_REGS]; };
struct sysfreq_profile {
    struct rail_words rail;                            /* the live words, each masked by rail_masks */
    uint16_t id[2], mode[2];
};
#ifdef SYSFREQ_TEST_UNQUALIFIED
#define SYSFREQ_PROFILE_KNOWN 0
static const struct sysfreq_profile qualified = {0};
#else
#define SYSFREQ_PROFILE_KNOWN 1
/* The digital rail BOOT2 leaves on the owner's glasses (type-6 PMU, mode 3), as image 213 read it on 2026-12-12
   (docs/TRIAL-213-RESULT.md). Three fields equal the stock's row 4, the point its AP runs the recorder at (PSRAM's standing vote
   0x800 wins over the system's 0x10, stock-audio-study part 19 §2): LDO6 0x299, module 10 0x5a8e, its alternate 0x198e. The digital
   buck is 0x84 in both words where the stock's AP applies 0x75 after its PMU open: BOOT2's own floor for type 6 (nor-ota.bin
   pmu_dig_get_target_volt at file offset 0x153a4: DCDC = max(row, 0x84) on every row but row 2), which R8 never lowers. 0x84 is
   above rows 3, 4 and 5 (0x83, 0x75, 0x6e); only row 2 (0x91) is higher, and none of its votes is in the live word 0x01000810, so it
   covers what the stock's recorder and system ask for (known deviation 18 in
   audio-dsp.md; compare.py runs the stock's step on it: it would lower both words to 0x75). The rule here: raise only when the rail
   reads exactly this, and never write the PMU. */
static const struct sysfreq_profile qualified = {
    .rail = {{0x0299, 0x4c84, 0x0084, 0x5a8e, 0x198e}},
    .id = {0x18f0, 0x0650},
    .mode = {0x43, 0x43},
};
#endif

static const uint16_t rail_regs[RAIL_REGS] = { 0x0d, 0x46, 0x74, 0x115, 0x72 };
/* 0x72: its 0x19 in bits 8-13 and module 10's active code in bits 0-7, the whole field the stock's PMU open writes (0x10193022-50). */
static const uint16_t rail_masks[RAIL_REGS] = { 0x0fff, 0xffff, 0x00ff, 0xffff, 0x3fff };

struct clock_state { uint32_t cmu60, cmu70, psram; };
static struct {
    struct clock_state before, after;
} mux_samples[3];                                      /* ITCM stores under PRIMASK */
static struct {
    bool initialized, valid_floor, psram_pll, nor_pll, changing, system_taken;
    uint8_t votes[USERS], top, applied;
    uint16_t pll_users;
    uint32_t nor0, nor1, psram, initial_khz, initial_fast;
    struct clock_state initial;
    void (*log)(const char *);
} state;

static unsigned decode_clock(uint32_t raw)
{
    if ((raw & (1u << 25)) || (raw & 0x1800) == 0x1800) return 0x13;
    if (raw & 0x800) {
        unsigned bus = READ(CMU + 0xa8) & 3;
        return bus == 0 ? 0x0f : bus == 1 ? 0x0d : FLOOR;
    }
    if ((raw & 0x600) == 0x400) return 0x0f;
    if ((raw & 0x600) == 0x600) return FLOOR;
    return raw & 0x100 ? 7 : 0;
}

uint32_t sysfreq_cmu60(void) { return READ(CLOCK); }

static bool fast_wait(unsigned us)
{
    uint32_t start = READ(FAST);
    for (unsigned left = 25000; left; left--)
        if (READ(FAST) - start >= us * 6) return true;
    return false;
}

/* The 6 MHz counter's count over the same 32 slow ticks as the last measurement, 0 when it failed: 11,719 when it keeps its rate.
   Every delay of ours (boot_delay_us, io_delay_us) and NuttX's tick rest on that counter, so the line after a change shows at once
   whether it moved with the system selector. */
static uint32_t measured_fast;

uint32_t sysfreq_measure_khz(void)
{
    enum { TICKS = 32, MAX_READS = 500000 };
    measured_fast = 0;
    uint32_t debug = READ(DEMCR), control = READ(DWT_CTRL);
    if (!(debug & (1u << 24))) WRITE(DEMCR, debug | (1u << 24));
    if (!(control & 1)) WRITE(DWT_CTRL, control | 1);

    /* Start on a slow tick edge to avoid up to one tick of phase error. */
    uint32_t slow = READ(SLOW), edge = slow, fast = READ(FAST);
    unsigned left = MAX_READS;
    while (left-- && (edge = READ(SLOW)) == slow && READ(FAST) - fast < 30000) {}
    if (edge == slow) return 0;
    uint32_t cycles = READ(DWT_CYCCNT), counted = READ(FAST);
    for (left = MAX_READS; left; left--) {
        uint32_t elapsed = READ(SLOW) - edge;
        if (elapsed == TICKS) {
            uint32_t delta = READ(DWT_CYCCNT) - cycles;
            measured_fast = READ(FAST) - counted;
            return (uint32_t)(((uint64_t)delta * 16384u + TICKS * 500u) / (TICKS * 1000u));
        }
        if (elapsed > TICKS) break;
        if (READ(FAST) - fast >= 30000) break;
    }
    return 0;
}

static void initialize(void)
{
    if (state.initialized) return;
    state.initial.cmu60 = READ(CLOCK);
    state.initial.cmu70 = READ(DIV);
    state.initial.psram = READ(PSRAM);
    state.psram = state.initial.psram & PSRAM_BITS;
    state.nor0 = state.initial.cmu60 & NOR0_BITS;
    state.nor1 = state.initial.cmu60 & NOR1_BITS;
    /* Conservatively retain the PLL for either NOR PLL selector, regardless of its PLL routing. */
    state.nor_pll = (state.nor0 & 0x04000008u) || (state.nor1 & 0x08c00000u);
    state.psram_pll = state.psram == PSRAM_PLL &&
                      (READ(PSRAM_GATE) & (1u << 13)) && (READ(PLL) & PLL_LOCK);
    if (state.psram_pll) __atomic_fetch_or(&state.pll_users, (uint16_t)PSRAM_USER, __ATOMIC_RELAXED);   /* the LCDC may have taken its users first */
    state.top = USERS;
    unsigned level = decode_clock(state.initial.cmu60);
    __atomic_store_n(&state.applied, level, __ATOMIC_RELAXED);
    state.valid_floor = level == FLOOR;
    state.initial_khz = sysfreq_measure_khz();
    state.initial_fast = measured_fast;
    __atomic_store_n(&state.initialized, true, __ATOMIC_RELEASE);
}

static void log_clock(void (*log)(const char *), uint32_t khz, uint32_t fast, unsigned level)
{
    char line[80];
    snprintf(line, sizeof line, "sysfreq clock khz=%lu fast=%lu level=%u", (unsigned long)khz, (unsigned long)fast, level);
    log(line);
}

void sysfreq_set_log(void (*log)(const char *))
{
    if (!in_thread()) return;
    io_lock(IO_LOCK_SYSFREQ);
    initialize();
    state.log = log;
    uint32_t raw = state.initial.cmu60, khz = state.initial_khz, fast = state.initial_fast;
    bool valid = state.valid_floor, psram = state.psram_pll, nor = state.nor_pll;
    io_unlock(IO_LOCK_SYSFREQ);
    if (log) {
        char line[100];
        snprintf(line, sizeof line, "sysfreq init cmu60=%08lx floor=%u psram=%u norpll=%u profile=%u",
                 (unsigned long)raw, valid ? FLOOR : 0, psram, nor, SYSFREQ_PROFILE_KNOWN);
        log(line);
        log_clock(log, khz, fast, decode_clock(raw));
    }
}

unsigned sysfreq_level(void)
{
    if (__atomic_load_n(&state.initialized, __ATOMIC_ACQUIRE))
        return __atomic_load_n(&state.applied, __ATOMIC_RELAXED);
    return decode_clock(READ(CLOCK));
}

bool sysfreq_sleep_blocked(void)
{
    /* Idle runs with interrupts masked, including across its admission and WFI. */
    return __atomic_load_n(&state.changing, __ATOMIC_ACQUIRE) ||
           sysfreq_level() > FLOOR || (__atomic_load_n(&state.pll_users, __ATOMIC_RELAXED) & (1u << SYSFREQ_PLL_SYSTEM));
    /* The LCDC's users are not counted: the display keeps them for good, as it kept its PLL before this module, and the deep path
       restores the PLL words it saved. */
}

static bool pll_locked(void)
{
    uint32_t start = READ(SLOW);
    for (unsigned left = 25000; left; left--) {
        if (READ(PLL) & PLL_LOCK) return true;
        if (READ(SLOW) - start >= 4) break;
    }
    return false;
}

static bool pll_take(unsigned user)
{
    bool unused = !state.pll_users && !state.nor_pll;
    if (unused) {
        /* A PSRAM PLL that failed qualification is still an inherited dependency. */
        if (state.psram != 0x00400000u || (READ(PLL) & (PLL_POWER | PLL_LOCK))) return false;
        WRITE(PLL, PLL_POWER);
    }
    if ((!unused || fast_wait(20)) && pll_locked()) {
        WRITE(PLL, PLL_LOCK);
        if (READ(PLL) & PLL_LOCK) {
            __atomic_fetch_or(&state.pll_users, (uint16_t)(1u << user), __ATOMIC_RELAXED);
            return true;
        }
    }
    return false;
}

static void pll_give(unsigned user)
{
    unsigned bit = 1u << user;
    if (bit == PSRAM_USER || !(state.pll_users & bit)) return;
    __atomic_fetch_and(&state.pll_users, (uint16_t)~bit, __ATOMIC_RELAXED);
    /* Deviation from hal_cmu_pll_disable 0x104050 / 0x104158: the stock powers the PLL down after its last user (CMU+0xe8 = 0x20, then 0x02).
       We never do: BOOT2 left PSRAM on this PLL, and a PSRAM user that our init could not verify is still a user. Costs power only in a state
       no known image reaches (no PSRAM on the PLL). */
}

/* The LCDC's users (pixel 6, QSPI 13) as the stock's hal_cmu_pll_enable 0x1141cc / 0x114450 takes them: from any context and never refused.
   With no user yet: power and 20 us. Set the bit, poll the lock for up to 4 slow ticks, then write 0x20 whatever the poll found: the stock has
   no failure path here, and the display before this module did the same. It does not depend on this module's floor or profile checks: the
   lens must light whatever they find. The system user goes through change_level, with our stricter lock check. */
int sysfreq_pll_take(unsigned user)
{
    if (user >= PLL_USERS || user == SYSFREQ_PLL_SYSTEM || user == SYSFREQ_PLL_PSRAM) return -EINVAL;
    uint32_t flags = io_irq_save();
    bool first = !__atomic_load_n(&state.pll_users, __ATOMIC_RELAXED) && !state.nor_pll;
    if (first) WRITE(PLL, PLL_POWER);
    __atomic_fetch_or(&state.pll_users, (uint16_t)(1u << user), __ATOMIC_RELAXED);
    io_irq_restore(flags);
    if (first) (void)fast_wait(20);
    (void)pll_locked();
    WRITE(PLL, PLL_LOCK);
    return 0;
}

void sysfreq_pll_give(unsigned user)
{
    if (user >= PLL_USERS || !in_thread()) return;
    io_lock(IO_LOCK_SYSFREQ);
    if (user != SYSFREQ_PLL_SYSTEM || state.applied <= 0x0f) pll_give(user);
    io_unlock(IO_LOCK_SYSFREQ);
}

struct rail_sample {
    struct rail_words words;
    uint16_t id[2], mode[2], fuse[TRIM_WORDS];
};

static bool rail_read(struct rail_words *words)
{
    bool good = true;
    for (unsigned i = 0; i < RAIL_REGS; i++)
        if (io_pmu_read(rail_regs[i], &words->code[i])) good = false;
    return good;
}

static bool rail_sample(struct rail_sample *sample)
{
    bool good = !io_pmu_read(0, &sample->id[0]);
    if (io_pmu_read(1, &sample->id[1])) good = false;
    if (!good || sample->id[0] >> 4 != 0x18f || sample->id[1] != 0x0650) return false;
    if (io_pmu_read(0x4a, &sample->mode[0])) good = false;
    if (io_pmu_read(0x15, &sample->mode[1])) good = false;
    if (!rail_read(&sample->words)) good = false;
    if (io_fuse(0x13, &sample->fuse[DCDC_FUSE])) good = false;
    if (!(sample->fuse[DCDC_FUSE] & 1)) {
        if (io_fuse(7, &sample->fuse[DCDC_A_FUSE])) good = false;
        if (io_fuse(8, &sample->fuse[DCDC_S_FUSE])) good = false;
    }
    if (io_fuse(0x1a, &sample->fuse[LDO_FUSE])) good = false;
    if (io_fuse(0x3c, &sample->fuse[EFF_FUSE])) good = false;
    return good;
}

#define INLINE static inline __attribute__((always_inline))
INLINE void clock_snapshot(struct clock_state *snap)
{
    snap->cmu60 = READ(CLOCK);
    snap->cmu70 = READ(DIV);
    snap->psram = READ(PSRAM);
}

/* nor: both NOR clock fields as they were when this transition began. The flash drivers move them after our start-up copy (storage.c's
   chip_open clears NOR1's field at the update receiver's start), so a transition is held only to preserving them, which the mux stores
   cannot touch anyway (P18 §2). The stock's hal_cmu_sys_set_freq has no such check: ours is read-back only. */
INLINE bool clock_matches(const struct clock_state *snap, unsigned level, uint32_t nor)
{
    uint32_t bits = level > 0x0f ? 0x1f00u : level > FLOOR ? 0x500u : 0x700u;
    return (snap->cmu60 & SYSTEM_BITS) == bits &&
           (snap->cmu70 & (DIV_BITS | 0x3000u)) == ((level & 3u) << 21 | SYSPLL_SEL) &&
           (snap->cmu60 & (NOR0_BITS | NOR1_BITS)) == nor &&
           (snap->psram & PSRAM_BITS) == state.psram;
}

INLINE void clock_write(unsigned level)
{
    WRITE(DIV, (READ(DIV) & ~DIV_BITS) | ((level & 3u) << 21));
    if (level > 0x0f) {
        WRITE(CLOCK, 0x20);
        WRITE(CLOCK, 0x1000);
        WRITE(CLOCK, 0x1b00);
        WRITE(CLEAR, 0x02000020);
    } else {
        WRITE(CLOCK, level == FLOOR ? 0x700 : 0x500);
        WRITE(CLEAR, level == FLOOR ? 0x02000800 : 0x02000a00);
        WRITE(CLEAR, 0x1000);
        WRITE(CLEAR, 0x20);
    }
    BARRIER();
}

static ITCM bool mux_switch(unsigned old, unsigned level, unsigned *samples)
{
    /* Inline the mask operations too: return to XIP only with a verified selector. */
#ifdef SYSFREQ_HOST
    uint32_t irq = io_irq_save();
#else
    uint32_t irq;
    __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(irq) :: "memory");
#endif
    unsigned i = *samples;
    clock_snapshot(&mux_samples[i].before);
    uint32_t nor = mux_samples[i].before.cmu60 & (NOR0_BITS | NOR1_BITS);
    bool good = clock_matches(&mux_samples[i].before, old, nor);
    if (good) {
        clock_write(level);
        clock_snapshot(&mux_samples[i].after);
        good = clock_matches(&mux_samples[i].after, level, nor);
        i++;
        if (!good) {
            clock_snapshot(&mux_samples[i].before);
            clock_write(old);
            clock_snapshot(&mux_samples[i].after);
            if (!clock_matches(&mux_samples[i].after, old, nor)) clock_fault(mux_samples[i].after.cmu60);
            i++;
        }
    }
    *samples = i;
#ifdef SYSFREQ_HOST
    io_irq_restore(irq);
#else
    __asm__ volatile("msr primask, %0" :: "r"(irq) : "memory");
#endif
    return good;
}

static bool profile_matches(const struct rail_sample *sample)
{
    for (unsigned i = 0; i < 2; i++)
        if (sample->id[i] != qualified.id[i] || (sample->mode[i] & 0x43) != 0x43 ||
            (sample->mode[i] & 0x43) != qualified.mode[i]) return false;
    for (unsigned i = 0; i < RAIL_REGS; i++)
        if ((sample->words.code[i] & rail_masks[i]) != qualified.rail.code[i]) return false;
    return true;
}

/* SYSPLL at 2 x 393.216 MHz, as BOOT2 and analog.c's table program it (bt.md §8: 20c4 9ba6 in 2c6f, 2c6e). */
static bool pll_words_match(const uint16_t words[4])
{
    return words[0] == 0x9ba6 && words[1] == 0x20c4 && !(words[2] & 1) && words[3] == 0;
}

static void profile_log(char lines[2][176], const struct rail_sample *s, bool reads_ok)
{
    uint16_t pll[4] = {0};
    int pll_error = io_syspll_read(pll);
    snprintf(lines[0], sizeof lines[0],
             "sysfreq refused why=profile known=%u read=%u pmu=%04x/%04x mode=%02x/%02x live=%04x/%04x/%04x/%04x/%04x trim=%04x/%04x/%04x/%04x/%04x",
             SYSFREQ_PROFILE_KNOWN, reads_ok, s->id[0], s->id[1], s->mode[0] & 0x43, s->mode[1] & 0x43,
             s->words.code[0], s->words.code[1], s->words.code[2], s->words.code[3], s->words.code[4],
             s->fuse[0], s->fuse[1], s->fuse[2], s->fuse[3], s->fuse[4]);
    snprintf(lines[1], sizeof lines[1],
             "sysfreq refused why=profile aon4c=%08lx aon184=%08lx cmu60=%08lx cmu70=%08lx cmua8=%08lx cmue4=%08lx pll=%04x/%04x/%04x/%04x/%d",
             (unsigned long)READ(PSRAM), (unsigned long)READ(PSRAM_GATE), (unsigned long)READ(CLOCK),
             (unsigned long)READ(DIV), (unsigned long)READ(CMU + 0xa8), (unsigned long)READ(PLL),
             pll[0], pll[1], pll[2], pll[3], pll_error);
}

struct transition {
    char profile[2][176];
    const char *failure;
    unsigned samples;
};

/* A raise checks what it relies on: the rail BOOT2 left (above every row the stock selects for these levels), the SYSPLL's number,
   PSRAM on the PLL, a running timer and the lock. It writes no PMU register. With PSRAM's standing vote the stock's raise to 0x13
   stays on row 4 and changes no PMU word either (part 19 §2); its step only rewrites module 6's fields 0x0d and 0x72 with the values
   they hold, which we skip (tests/sysfreq/compare.py runs it). A lowering needs none of the checks: it leaves the PLL for BOOT2's
   floor, and only the selector readback holds it, as the stock's lowering reads nothing first. */
static bool change_level(unsigned old, unsigned level, struct transition *report)
{
    struct clock_state current;
    clock_snapshot(&current);
    bool up = level > old, take = old <= 0x0f && level > 0x0f, give = old > 0x0f && level <= 0x0f;
    if (up) {
        struct rail_sample sample = {0};
        uint16_t pll[4];
        bool read = rail_sample(&sample);
        if (!SYSFREQ_PROFILE_KNOWN || !read || !profile_matches(&sample) || io_syspll_read(pll) || !pll_words_match(pll) ||
            !state.psram_pll || !state.initial_khz || !clock_matches(&current, old, current.cmu60 & (NOR0_BITS | NOR1_BITS))) {
            profile_log(report->profile, &sample, read);
            return false;
        }
        if (!fast_wait(1)) {
            report->failure = "timer";
            return false;
        }
        if (!pll_locked()) {
            report->failure = "lock";
            return false;
        }
    }

    bool held = state.pll_users & (1u << SYSFREQ_PLL_SYSTEM);
    if (take && !pll_take(SYSFREQ_PLL_SYSTEM)) {
        report->failure = "lock";
        return false;
    }
    if (!mux_switch(old, level, &report->samples)) {
        report->failure = "mux";
        if (take && !held) pll_give(SYSFREQ_PLL_SYSTEM);
        return false;
    }
    if (give && state.system_taken) pll_give(SYSFREQ_PLL_SYSTEM);
    if (take) state.system_taken = !held;
    if (give) state.system_taken = false;
    return true;
}

static unsigned revise(unsigned raw)
{
    unsigned level = raw ? raw : 7;
    return level < FLOOR ? FLOOR : level;
}

int sysfreq_request(unsigned user, unsigned level)
{
    if (user >= USERS || level > SYSFREQ_LEVEL_RECORDER) return -EINVAL;
    if (!in_thread()) return -EBUSY;

    struct transition report = {0};
    char mux_lines[2][128];
    uint32_t khz = 0, fast = 0;
    bool moved = false;
    int result = 0;
    io_lock(IO_LOCK_SYSFREQ);
    initialize();

    if (!state.valid_floor) result = -EIO;
    else {
        unsigned top = state.top;
        unsigned raw = top == USERS ? 0 : state.votes[top];
        if (level >= raw) {
            top = user;
            raw = level;
        } else if (user == top) {
            top = 0;
            raw = 0;
            for (unsigned i = 0; i < USERS; i++) {
                unsigned vote = i == user ? level : state.votes[i];
                if (vote > raw) {
                    raw = vote;
                    top = i;
                }
            }
        }
        unsigned old = state.applied, next = revise(raw);
        if (old != next) {
            __atomic_store_n(&state.changing, true, __ATOMIC_RELEASE);
            moved = change_level(old, next, &report);
            if (!moved) result = -EIO;
        }
        if (!result) {
            state.votes[user] = level;
            state.top = top;
            __atomic_store_n(&state.applied, next, __ATOMIC_RELAXED);
        }
        if (moved || report.samples) {
            khz = sysfreq_measure_khz();
            fast = measured_fast;
        }
        __atomic_store_n(&state.changing, false, __ATOMIC_RELEASE);
    }
    unsigned applied = state.applied;
    void (*log)(const char *) = state.log;
    if (log)
        for (unsigned i = 0; i < report.samples; i++)
            snprintf(mux_lines[i], sizeof mux_lines[i],
                     "sysfreq mux cmu60=%08lx->%08lx cmu70=%08lx->%08lx aon4c=%08lx->%08lx",
                     (unsigned long)mux_samples[i].before.cmu60, (unsigned long)mux_samples[i].after.cmu60,
                     (unsigned long)mux_samples[i].before.cmu70, (unsigned long)mux_samples[i].after.cmu70,
                     (unsigned long)mux_samples[i].before.psram, (unsigned long)mux_samples[i].after.psram);
    io_unlock(IO_LOCK_SYSFREQ);
    if (log) {
        for (unsigned i = 0; i < 2 && report.profile[i][0]; i++) log(report.profile[i]);
        for (unsigned i = 0; i < report.samples; i++) log(mux_lines[i]);
        if (report.failure) {
            char line[80];
            snprintf(line, sizeof line, "sysfreq refused why=%s level=%u", report.failure, applied);
            log(line);
        }
        if (moved || report.samples) log_clock(log, khz, fast, applied);
    }
    return result;
}

int sysfreq_release(unsigned user)
{
    return sysfreq_request(user, 0);
}
