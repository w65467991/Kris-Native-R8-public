/* Bluetooth radio core: see bt.h and docs/hw/bt.md. The numbers after a step are the stock 1.0.4.12
   function it was read from. */
#include <string.h>

#include "bt.h"
#include "bt_tables.h"

#ifdef __NuttX__
#include <stdarg.h>
#include <stdio.h>
#include "boot.h"
#endif

#define REG(address) (*(volatile uint32_t *)(uintptr_t)(address))
#define BARRIER() __asm volatile("dsb sy" ::: "memory")

/* Register blocks. A "set/clear pair" is two addresses: ones written to the first set bits, to the second clear. */
#define CMU     0x40000000u             /* AP clock unit; 0x140/0x144 = mailbox flags shared with the radio core */
#define AON     0x40080000u             /* always-on clock unit */
#define GPIO0   0x40081000u
#define PSC     0x40085000u             /* power domains; 0xcafe.... = write key */
#define PADS    0x40086000u
#define ANALOG  0x4000a000u             /* SPI master to the PMU and radio analog registers */
#define RADIO   0x6e030000u             /* radio core's clock unit */

/* The radio program (bt_radio.py checks that the image holds exactly this one). */
#define PROGRAM_LOAD  0x68400000u
#define PROGRAM_ENTRY 0x60486fbdu
#define PROGRAM_STACK 0x6800c258u
#define PROGRAM_OLDEST 0x240324u        /* the stock refuses older programs: other wake-up protocol */
extern const uint8_t bt_radio_program[], bt_radio_program_end[];

/* Variables inside the running program: bt_drv_reg_op_global_symbols_init 0x105907c0. Valid for it only. */
#define PROGRAM_HOST_SELECT 0x68004090u
#define PROGRAM_GAIN_ECC    0x680046c8u
#define PROGRAM_GAIN_1M     0x680046e6u
#define PROGRAM_GAIN_2M     0x68004704u
#define PROGRAM_RSSI        0x68008f7cu

/* HCI transport. Two words per channel in the radio's RAM: receive list, and where our transmit list head is. */
#define MAILBOX(channel)    (0x68004000u + 8u * (channel))
/* Our transmit memory is in always-on RAM, where the stock AP has its own: the radio core can read it and
   no other image uses it. */
#define TX_HEAD(channel)    (0x23c0b248u + 4u * (channel))
#define TX_DESCRIPTOR(channel, i) (0x23c0b158u + 0x3cu * (channel) + 0x14u * (i))
#define TX_DATA(channel, i) (0x23c06838u + 0x1248u * (channel) + 0x618u * (i))
#define TX_DATA_SIZE 0x618u
_Static_assert(BT_PACKET_MAX == TX_DATA_SIZE, "transmit buffer size");
_Static_assert(BT_TX_BUFFERS * 0x14 == 0x3c, "transmit descriptors");

#define FLAGS_SET   (CMU + 0x140)       /* write: 0x10 tell the radio, 0x100 / 0x1000 let receive / sent interrupt */
#define FLAGS_CLEAR (CMU + 0x144)       /* write: 0x1 sent seen, 0x100 / 0x1000 hold back the interrupts */
#define RECEIVED(channel)   (0x01000000u << (channel))
#define SENT(channel)       (0x10000000u << (channel))
#define UNTAKEN(channel)    (0x10u << (channel))    /* our message is still with the radio */

enum { HCI = 0, WAKE = 1 };             /* channels; 2 and 3 are not used by the stock AP */
#define IRQ_SENT(channel)     (102 + (channel))
#define IRQ_RECEIVED(channel) (104 + (channel))

struct descriptor                       /* both directions */
{
    uint32_t next;
    uint32_t type;                      /* low byte: 0 HCI, 1 audio */
    uint32_t length;
    uint32_t data;
    uint32_t used;                      /* low byte, ours */
};

enum bt_stage
{
    STAGE_OFF, STAGE_ANALOG, STAGE_POWER, STAGE_COPY, STAGE_RUN, STAGE_RADIO, STAGE_DIGITAL, STAGE_CALIBRATION,
    STAGE_COMMANDS, STAGE_TUNING, STAGE_READY
};

volatile struct bt_status bt_status;

static struct
{
    struct bt_client client;
    uint32_t pending[2];                /* transmit descriptors waiting behind the list the radio has */
    volatile bool waiting;              /* a received list is there for bt_poll */
    bool started, short_pmu;
    uint8_t holds;
    /* start-up only */
    uint16_t expected;
    volatile bool answered;
    uint8_t status;
    /* temperature */
    bool cold;
} bt;

static void set_bits(uint32_t address, uint32_t clear, uint32_t set)
{
    uint32_t value = REG(address);
    REG(address) = (value & ~clear) | set;
}

/* ---- analog registers ------------------------------------------------------------------------------- */

/* hal_analogif_* 0x106bd4..0x106d30, hal_spi_* 0x106e18..0x107990: 32-bit frames on an SPI master, 16-bit
   registers, chip select = address bits 12-15, page = bits 10-11, chosen through register 0. The bus is
   shared with every core that uses the PMU; two hardware locks guard it.
   PMUs of type 0x18f take these 29-bit frames. All older ones, chips 0 and 3, take 25 bits with another layout:
   8 bits of register, page = address bits 8-9. The others on the bus take 29 bits with any PMU. A write in the
   wrong length would reach another register, so the length is decided in one place, bus_begin(). */
#define BUS_LOCK     (CMU + 0xc0 + 4 * 2)
#define BUS_LOCK_AON (AON + 0x100 + 4 * 2)

static void bus_settle(void)
{
    while (REG(ANALOG + 0x0c) & 0x10) {}
}

static void bus_frame(uint32_t frame)
{
    REG(ANALOG + 0x30) = 0;
    while (!(REG(ANALOG + 0x0c) & 2)) {}
    REG(ANALOG + 0x08) = frame;
    bus_settle();
}

static void bus_configure(bool is_short)
{
    REG(ANALOG + 0x00) = is_short ? 0x180100 : 0x1c0100;
    REG(ANALOG + 0x88) = 0;
    REG(ANALOG + 0x04) = 0x802;
    REG(ANALOG + 0x10) = 2;
    REG(ANALOG + 0x24) = 0;
    REG(ANALOG + 0x2c) = 0;
}

struct access { uint32_t state, select, page, number; unsigned shift; };         /* shift: 2 unused bits at the end of a 29-bit frame */

static struct access bus_begin(unsigned address)
{
    struct access a = {.state = bt_port_lock(), .select = address >> 12};
    bool is_short = bt.short_pmu && (a.select == 0 || a.select == 3);
    a.page = address >> (is_short ? 8 : 10) & 3;
    a.number = address & (is_short ? 0xff : 0x3ff);
    a.shift = is_short ? 0 : 2;
    if (a.select == 2) while (!REG(BUS_LOCK_AON)) {}
    while (!REG(BUS_LOCK)) {}
    if (bt.short_pmu) bus_configure(is_short);                  /* whoever was here before may have left the other length */
    set_bits(ANALOG + 0x04, 0x780, a.select << 7);
    if (a.page) bus_frame((0xa000 | a.page << 4) << a.shift);
    return a;
}

static void bus_end(const struct access *a)
{
    if (a->page) bus_frame(0xa000u << a->shift);
    if (!a->shift) bus_configure(false);                        /* the other drivers expect 29 bits */
    REG(BUS_LOCK) = 1;
    if (a->select == 2) REG(BUS_LOCK_AON) = 1;
    bt_port_unlock(a->state);
}

static void analog_write(unsigned address, uint16_t value)
{
    struct access a = bus_begin(address);
    bus_frame((a.number << 16 | value) << a.shift);
    bus_end(&a);
}

static uint16_t analog_read(unsigned address)
{
    struct access a = bus_begin(address);
    uint32_t value;
    while (REG(ANALOG + 0x0c) & 4) (void)REG(ANALOG + 0x08);
    REG(ANALOG + 0x20) = 0xffffffff;
    REG(ANALOG + 0x30) = 0;
    while (!(REG(ANALOG + 0x0c) & 2)) {}
    REG(ANALOG + 0x08) = (a.shift ? 1u << 28 : 1u << 24) | a.number << 16 << a.shift;
    while (!(REG(ANALOG + 0x0c) & 4)) {}
    value = REG(ANALOG + 0x08);
    bus_settle();
    bus_end(&a);
    return (uint16_t)(value >> a.shift);
}

static void analog_bits(unsigned address, uint16_t clear, uint16_t set)
{
    analog_write(address, (uint16_t)((analog_read(address) & ~clear) | set));
}

/* hal_analogif_open 0x10196130. The boot code already did this; done again because it costs nothing and an
   AP started by a debugger or the emulator has no boot code before it. */
static int analog_open(void)
{
    uint32_t state = bt_port_lock();
    while (!REG(BUS_LOCK)) {}
    REG(CMU + 0x10) = 0x2000;           /* clocks */
    REG(CMU + 0x08) = 0x400;
    REG(CMU + 0x48) = 0x2000;           /* out of reset */
    REG(CMU + 0x40) = 0x400;
    (void)REG(CMU);
    bus_configure(false);
    REG(BUS_LOCK) = 1;
    bt_port_unlock(state);
    if (analog_read(0x7000) >> 4 != 0x170) return BT_NO_ANALOG_BUS;
    bt.short_pmu = analog_read(0x0000) >> 4 != 0x18f;           /* the stock asks for the type in 29 bits, too */
    bt_status.pmu = (uint32_t)analog_read(0x0001) << 16 | analog_read(0x0000);
    /* read_hw_metal_id 0x101912c0 without 0x183 and 0x188: with those two pmu_open 0x10193b2e stops the stock AP. */
    switch (bt_status.pmu >> 4 & 0xfff)
    {
        case 0x185: case 0x186: case 0x189: case 0x18a: return BT_OK;
        case 0x18f: if (bt_status.pmu >> 16 == 0x0650 || bt_status.pmu >> 16 == 0x1050) return BT_OK;
    }
    return BT_OTHER_PMU;                /* nothing has been written to it */
}

/* VUSB, module 5 of the PMU: the supply that the stock switches on for the radio. BOOT2 leaves it lower than the stock AP, which
   raises it at its start while it is off: pmu_open 0x10193a52, pmu_module_ramp_volt 0x10ef78. With types 4 to 6
   each chip has its own correction in fuse word 0x19, at most 31 steps either way. BOOT2 has added it, too: its level is 0x40 below the stock's, or
   the stock's already with chip revision 4 and later. The two ranges do not overlap, so BOOT2's level alone says what the stock's is; no fuse is
   needed. Anything else stays as it is and is reported. The fuse word is read only to say whether it agrees. */
static void radio_supply(void)
{
    const unsigned type = bt_status.pmu >> 4 & 0xfff;
    if (type == 0x185 || type == 0x186)         /* both levels in one register: active in bits 5-9, low power in 0-4 */
        for (unsigned both = analog_read(0x000c) & 0x3ff, level = both >> 5; both != (0x15 << 5 | 0x15); both = level << 5 | 0x15)
        {
            level = level + 2 < 0x15 ? level + 2 : 0x15;
            analog_bits(0x000c, 0x3ff, (uint16_t)(level << 5 | 0x15));
            analog_bits(0x0073, 0x1f << 5, (uint16_t)(level << 5));
        }
    else
    {
        const bool type7 = type == 0x18f && bt_status.pmu >> 16 == 0x1050;
        const uint16_t stock = type != 0x18f ? 0x1be : 0x1b0;       /* without a correction; BOOT2's is 0x40 lower */
        uint16_t target = 0x1a7, fuse = 0;      /* type 7 has no correction, and no BOOT2 we know runs with it */
        uint16_t level = analog_read(0x008a) & 0x1ff, low = analog_read(0x008b) & 0x1ff;
        bool fits = type7;
        bt_status.vusb[0] = level;
        if (!type7 && level == low && level + 31 >= stock - 0x40 && level <= stock - 0x40 + 31) fits = true, target = level + 0x40;
        else if (!type7 && level == low && level + 31 >= stock && level <= stock + 31) fits = true, target = level;
        if (!type7 && bt_port_fuse(0x19, &fuse))
        {
            bt_status.vusb_fuse = fuse;
            bt_status.vusb_agrees = (uint16_t)(fuse & 0x800 ? stock - (fuse >> 6 & 31) : stock + (fuse >> 6 & 31)) == target && fits ? 1 : 2;
        }
        while (fits && (level != target || low != target))
        {
            level = level + 10 < target ? level + 10 : target;
            low = target;
            analog_bits(0x008a, 0x1ff, level);
            analog_bits(0x008b, 0x1ff, low);
            analog_bits(0x0073, 0x1ff << 5, (uint16_t)(level << 5));
        }
        bt_status.vusb[1] = analog_read(0x008a) & 0x1ff;
        bt_status.vusb_stock = fits && bt_status.vusb[1] == target && (analog_read(0x008b) & 0x1ff) == target && (analog_read(0x0073) >> 5 & 0x1ff) == target;
    }
    analog_bits(0x000c, 0, 0x7c00);             /* on: pmu_ldo_vusb_enable 0x112a5c */
    bt_port_delay_us(2000);
}

/* ---- data of this device ----------------------------------------------------------------------------- */

/* The end of the AP's paired NOR, through its uncached window. Offsets from BT_IDENTITY_FLASH.
     user data     2 copies: app settings with the bond record and the name the owner gave (user_data_init 0x10548ae0)
     device data   serial number, market, colour (fac_data_get 0x10548710)
     factory       2 copies of the Bluetooth and Wi-Fi records: factory_section_init 0x105474e0,
                   factory_section_bt_open 0x10546f54, factory_section_wifi_open 0x1054721c */
enum
{
    USER_B = 0x0000, USER_A = 0x2000, DEVICE = 0x4000, FACTORY = 0xe000, FACTORY_STEP = 0x2000, FACTORY_WIFI = 0x800,
    USER_BOND = 0x1cec, USER_NAME = 0x1d70, USER_VERSION_A = 0x1eec, USER_VERSION_B = 0x1ef0, USER_MAGIC = 0x1ef4,
    FACTORY_MAGIC = 0xba80, BT_V1_LENGTH = 0x120, BT_V2_MAX = 0x264, WIFI_LENGTH = 0x2c0
};
#define USER_VALID   0x013500c2u
#define DEVICE_VALID 0x0135011bu
#define RECORD_VALID 0x8c1a8968u
_Static_assert(FACTORY + 2 * FACTORY_STEP == BT_IDENTITY_SIZE, "end of the flash");

static uint32_t crc32(const uint8_t *data, size_t length)
{
    uint32_t crc = 0xffffffff;
    while (length--)
    {
        crc ^= *data++;
        for (int bit = 0; bit < 8; bit++) crc = crc >> 1 ^ (0xedb88320u & -(crc & 1));
    }
    return ~crc;
}

static uint32_t word_at(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static uint16_t half_at(const uint8_t *p) { return p[0] | p[1] << 8; }

static void copy_name(char out[33], const uint8_t *from)
{
    size_t size = 0;
    for (; size < 32 && from[size]; size++) out[size] = (char)from[size];
    out[size] = 0;
}

void bt_log(const char *format, ...)
{
#ifdef __NuttX__
    char line[160];
    size_t prefix = snprintf(line, sizeof line, "BLE +%lu: ", (unsigned long)boot_time_ms());
    va_list args;
    va_start(args, format);
    vsnprintf(line + prefix, sizeof line - prefix - 2, format, args);
    va_end(args);
    strcat(line, "\r\n");
    boot_write(line);
#else
    (void)format;
#endif
}

static bool factory_bt(const uint8_t *section, unsigned copy, bool log)
{
    uint32_t head = word_at(section), version = head >> 16;
    bool v1 = version == 1, format_ok = v1 || version == 2;
    uint32_t length = v1 ? BT_V1_LENGTH : word_at(section + 0x12c);
    uint32_t stored = word_at(section + (v1 ? 4 : 0x130)), computed = 0;
    bool checked = format_ok && length <= BT_V2_MAX;
    if (checked) computed = crc32(section + (v1 ? 8 : 0x134), length);
    const char *result = (head & 0xffff) != FACTORY_MAGIC ? "magic" : !format_ok ? "version" :
                         !checked ? "length" : stored != computed ? "crc" : "ok";
    const uint8_t *classic = section + (v1 ? 0x10c : 0x238), *le = classic + 8;
    if (log) bt_log("factory%u %s head %08lx len %08lx crc %08lx/%08lx%s BT %02x%02x..%02x%02x LE %02x%02x..%02x%02x",
                 copy + 1, result, (unsigned long)head, (unsigned long)length,
                 (unsigned long)stored, (unsigned long)computed, checked ? "" : " skipped",
                 classic[0], classic[1], classic[4], classic[5], le[0], le[1], le[4], le[5]);
    return (head & 0xffff) == FACTORY_MAGIC && checked && stored == computed;
}

static bool factory_wifi(const uint8_t *section, unsigned copy, bool log)
{
    uint32_t head = word_at(section);
    uint32_t stored = word_at(section + 4), computed = crc32(section + 8, WIFI_LENGTH);
    const char *result = (head & 0xffff) != FACTORY_MAGIC ? "magic" : head >> 16 != 1 && head >> 16 != 2 ? "version" :
                         stored != computed ? "crc" : "ok";
    if (log) bt_log("wifi%u %s head %08lx crc %08lx/%08lx marker %02x trim %02x/%04x",
                 copy + 1, result, (unsigned long)head, (unsigned long)stored, (unsigned long)computed,
                 section[0x18], section[0x19], half_at(section + 0xe));
    return (head == 0x0001ba80 || head == 0x0002ba80) && stored == computed;
}

static bool contains(const uint8_t *text, size_t size, const char *what)
{
    size_t length = strlen(what);
    for (size_t i = 0; i + length <= size && text[i]; i++) if (!memcmp(text + i, what, length)) return true;
    return false;
}

static void device_data(const uint8_t *device, struct bt_identity *out, bool log)    /* start_ble_advertising 0x108325a8 */
{
    const uint8_t *product = device + 0xf;
    uint32_t magic = word_at(device + 0x1ffc);
    if (log) bt_log("device %s magic %08lx", magic == DEVICE_VALID ? "ok" : "magic", (unsigned long)magic);
    if (magic != DEVICE_VALID) return;
    if (contains(product, 20, "EU")) out->model = 7;
    out->colour = contains(product, 20, "-2A") ? 1 : contains(product, 20, "-2C") ? 2 : contains(product, 20, "-2B") ? 3 : 1;
    for (int i = 0; i < 15 && device[0x32 + i] >= 0x20 && device[0x32 + i] < 0x7f; i++) out->serial[i] = (char)device[0x32 + i];
    out->lens_data = !memcmp(device + 0x1e5, "1,", 2);
}

static void user_data(const uint8_t *flash, struct bt_identity *out, const char *name_source, bool log)
{
    const uint8_t *a = flash + USER_A, *b = flash + USER_B, *user = NULL;
    uint32_t am = word_at(a + USER_MAGIC), bm = word_at(b + USER_MAGIC);
    uint32_t av = word_at(a + USER_VERSION_A), bv = word_at(b + USER_VERSION_B);
    if (am == USER_VALID && (bm != USER_VALID || av >= bv)) user = a;
    else if (bm == USER_VALID) user = b;
    uint32_t name_tag = 0, bond_tag = 0;
    unsigned bond_state = 0;
    if (user)
    {
        const uint8_t *bond = user + USER_BOND, *name = user + USER_NAME;
        bond_tag = word_at(bond);
        bond_state = bond[0x10];
        name_tag = word_at(name);
        if (bond_tag == RECORD_VALID && bond_state == 2)
        {
            out->bound = true;
            memcpy(out->phone, bond + 0xa, 6);
        }
        if (name_tag == RECORD_VALID && name[4])
        {
            copy_name(out->name, name + 4);
            name_source = user == a ? "user1" : "user2";
        }
    }
    if (log) bt_log("user %s %08lx/%08lx %08lx/%08lx name-tag %08lx bond %08lx/%02x name %s",
                 user == a ? "1" : user == b ? "2" : "magic",
                 (unsigned long)am, (unsigned long)av, (unsigned long)bm, (unsigned long)bv,
                 (unsigned long)name_tag, (unsigned long)bond_tag, bond_state, name_source);
}

static bool wifi_calibrated(const uint8_t *section)
{
    return section[0x18] != 0xba && section[0x18] != 0xff;
}

static void identity_parse(const uint8_t *flash, struct bt_identity *out, bool log)
{
    const uint8_t *bt_copy[] = {flash + FACTORY, flash + FACTORY + FACTORY_STEP};
    const uint8_t *wifi_copy[] = {bt_copy[0] + FACTORY_WIFI, bt_copy[1] + FACTORY_WIFI};
    bool wifi_ok[2], bt_ok[2];
    for (unsigned i = 0; i < 2; i++) wifi_ok[i] = factory_wifi(wifi_copy[i], i, log);
    for (unsigned i = 0; i < 2; i++) bt_ok[i] = factory_bt(bt_copy[i], i, log);

    unsigned bt_index = bt_ok[0] ? 0 : 1, wifi_index = wifi_ok[0] ? 0 : 1;
    /* Stock refreshes the default primary from a calibrated backup (0x10547620).
       Select its valid records here without erasing a sector. */
    if (wifi_ok[0] && wifi_ok[1] && !wifi_calibrated(wifi_copy[0]) && wifi_calibrated(wifi_copy[1]))
    {
        wifi_index = 1;
        if (bt_ok[1]) bt_index = 1;
    }

    memset(out, 0, sizeof *out);
    out->crystal = 0x100;
    out->model = 6;
    out->colour = 1;
    const char *name_source = "default", *trim_source = "default";
    const uint8_t *wifi = wifi_copy[wifi_index];
    uint32_t crystal = 0;
    if (bt_ok[bt_index])
    {
        const uint8_t *section = bt_copy[bt_index];
        bool v1 = half_at(section + 2) == 1;
        const uint8_t *classic = section + (v1 ? 0x10c : 0x238);
        memcpy(out->classic, classic, 6);
        memcpy(out->le, classic + 8, 6);
        crystal = word_at(section + (v1 ? 0x124 : 0x250));
        copy_name(out->name, section + (v1 ? 0x10 : 0x13c));
        if (!memcmp(out->name, "cust_bt", sizeof "cust_bt")) out->name[0] = 0;
        if (out->name[0]) name_source = bt_index ? "factory2" : "factory1";
        out->factory = true;
    }
    else
    {
        /* No record: something must be advertised so that the device can still be reached and updated. It
           is the same on every device without a record, and recognisable: 52:4E:00:00:00:01. */
        static const uint8_t none[6] = {0x01, 0x00, 0x00, 0x00, 0x4e, 0x52};
        memcpy(out->classic, none, 6);
        memcpy(out->le, none, 6);
    }
    if (wifi_ok[wifi_index] && wifi[0x19] == 1)
    {
        out->trimmed = true;
        out->crystal = half_at(wifi + 0xe) & 0x1ff;
        trim_source = wifi_index ? "wifi2" : "wifi1";
    }
    else if (crystal)
    {
        out->trimmed = true;
        out->crystal = crystal & 0x1ff;
        trim_source = bt_index ? "factory2" : "factory1";
    }
    if (log) bt_log("identity %s crystal %s raw BT %08lx applied %03x",
                 out->factory ? (bt_index ? "factory2" : "factory1") : "NO RECORD",
                 trim_source, (unsigned long)crystal, out->crystal);
    device_data(flash + DEVICE, out, log);
    user_data(flash, out, name_source, log);
    if (!out->name[0]) memcpy(out->name, "RayNeo", 7);
}

void bt_identity_parse(const uint8_t *flash, struct bt_identity *out) { identity_parse(flash, out, false); }

void bt_identity(struct bt_identity *out) { bt_identity_parse((const uint8_t *)BT_IDENTITY_FLASH, out); }

#if BSP_DSP
bool bt_factory_classic(uint8_t address[6])
{
    /* factory_section_bt_open, then factory_section_get_bt_address. The
     * audio licence uses the factory Classic address before radio policy. */
    const uint8_t *primary = (const uint8_t *)(BT_IDENTITY_FLASH + FACTORY);
    const uint8_t *section = primary;
    if (!factory_bt(section, 0, false)) {
        section += FACTORY_STEP;
        if (!factory_bt(section, 1, false)) return false;
    }
    memcpy(address, section + (half_at(section + 2) == 1 ? 0x10c : 0x238), 6);
    return true;
}
#endif

/* ---- transport ---------------------------------------------------------------------------------------- */

static struct descriptor *tx_descriptor(unsigned channel, unsigned i)
{
    return (struct descriptor *)(uintptr_t)TX_DESCRIPTOR(channel, i);
}

static void store(uint32_t *at, uint32_t value) { *(volatile uint32_t *)at = value; }
static void store8(uint32_t *at, uint8_t value) { *(volatile uint8_t *)at = value; }
static bool in_use(unsigned channel, unsigned i) { return *(volatile uint8_t *)&tx_descriptor(channel, i)->used != 0; }

static void tell_radio(unsigned channel)
{
    BARRIER();
    REG(FLAGS_SET) = 0x10u << channel;
}

static int transmit(unsigned channel, const uint8_t *data, size_t length)      /* hal_intersys_send 0x105ba498 */
{
    struct descriptor *d = NULL;
    uint32_t state = bt_port_lock();
    unsigned i = 0;
    while (i < BT_TX_BUFFERS && in_use(channel, i)) i++;
    if (i == BT_TX_BUFFERS) { bt_port_unlock(state); return BT_BUSY; }
    d = tx_descriptor(channel, i);
    memcpy((void *)(uintptr_t)TX_DATA(channel, i), data, length);
    store8(&d->used, 1);
    store(&d->next, 0);
    store8(&d->type, 0);
    store(&d->length, length);
    store(&d->data, TX_DATA(channel, i));
    if (!REG(TX_HEAD(channel)))
    {
        REG(TX_HEAD(channel)) = (uint32_t)(uintptr_t)d;
        tell_radio(channel);
    }
    else if (!bt.pending[channel]) bt.pending[channel] = (uint32_t)(uintptr_t)d;
    else
    {
        struct descriptor *last = (struct descriptor *)(uintptr_t)bt.pending[channel];
        while (last->next) last = (struct descriptor *)(uintptr_t)last->next;
        store(&last->next, (uint32_t)(uintptr_t)d);
    }
    bt_port_unlock(state);
    return BT_OK;
}

static void sent(unsigned channel)              /* hal_intersys_tx_irq_handler 0x105ba16c */
{
    uint32_t at;
    if (!(REG(FLAGS_SET) & SENT(channel))) return;
    REG(FLAGS_CLEAR) = 1u << channel;
    BARRIER();
    (void)REG(FLAGS_CLEAR);
    BARRIER();
    for (at = REG(TX_HEAD(channel)); at; )
    {
        struct descriptor *d = (struct descriptor *)(uintptr_t)at;
        store8(&d->used, 0);
        at = d->next;
        if (channel == HCI) bt_status.sent++;
    }
    at = bt.pending[channel];
    bt.pending[channel] = 0;
    REG(TX_HEAD(channel)) = at;
    if (at) tell_radio(channel);
    if (channel == HCI && bt.client.event) bt.client.event(bt.client.context, BT_EVENT_SENT);
}

static void hci_sent(void) { sent(HCI); }
static void wake_sent(void) { sent(WAKE); }

static void hci_received(void)                  /* hal_intersys_rx_irq_handler 0x105ba610 */
{
    /* The stock walks the list here. We hold the interrupt back and let the thread do it: the radio keeps
       the descriptors until bt_poll is done with them, which is the flow control between the two cores. */
    if (!(REG(FLAGS_SET) & RECEIVED(HCI))) return;
    REG(FLAGS_CLEAR) = 0x100u << HCI;
    bt.waiting = true;
    if (bt.client.event) bt.client.event(bt.client.context, BT_EVENT_RECEIVED);
}

static bool in_range(uint32_t address, uint32_t length, uint32_t start, uint32_t end)
{
    return address >= start && address < end && length <= end - address;
}

static void reject_rx(uint32_t descriptor, unsigned type, uint32_t length, uint32_t data)
{
    if (++bt_status.spurious > 4) return;
    if (type > 0xff)
        bt_log("RX reject d=%08lx type=-- len=-- data=--------", (unsigned long)descriptor);
    else
        bt_log("RX reject d=%08lx type=%02x len=%lu data=%08lx",
               (unsigned long)descriptor, type, (unsigned long)length, (unsigned long)data);
}

bool bt_poll(void)
{
    uint32_t at;
    unsigned count = 0;
    if (!bt.waiting) return false;
    bt.waiting = false;
    for (at = REG(MAILBOX(HCI)); at && count < 64; count++)
    {
        const volatile struct descriptor *d = (const volatile struct descriptor *)(uintptr_t)at;
        const uint32_t descriptor = at;
        const size_t size = offsetof(struct descriptor, used);  /* the BTC descriptors have four words */
        /* Descriptors and event data anywhere in the radio's RAM, as 204 took them: events worked on the glasses. The stock checks nothing. */
        if ((at & 3) || !in_range(at, size, 0x68000000u, 0x68800000u))
        {
            reject_rx(descriptor, 0x100, 0, 0);
            at = 0;
            break;
        }
        const unsigned type = d->type & 0xff;
        const uint32_t length = d->length, data = d->data;
        at = d->next;
        /* BTC 0x604772d4–0x604772f0 and 0x60483028 prepend H4 to ACL in exchange RAM,
           whose bounds are set at 0x604870f2–0x604870fa. Channel 0 still uses type 0. */
        const bool exchange = in_range(data, length, 0x6d020000u, 0x6d03c000u);
        if (type || !length || length > 4096 ||
            !(exchange ? length <= BT_PACKET_MAX : in_range(data, length, 0x68000000u, 0x68800000u)))
        {
            reject_rx(descriptor, type, length, data);
            continue;
        }
        bt_status.received++;
        if (bt.client.packet)
        {
            const uint8_t *packet = (const uint8_t *)(uintptr_t)data;
            if (exchange)
            {
                /* Exchange RAM is Device memory. Copy with byte loads before parsing any headers. */
                static uint8_t copy[BT_PACKET_MAX];
                const volatile uint8_t *source = packet;
                for (uint32_t i = 0; i < length; i++) copy[i] = source[i];
                packet = copy;
            }
            bt.client.packet(bt.client.context, packet, length);
        }
    }
    if (at) reject_rx(at, 0x100, 0, 0);  /* a list longer than the bound may contain a loop */
    /* hal_intersys_rx_done 0x105ba5d4 */
    BARRIER();
    REG(RADIO + 0x54) = 0x40000u << HCI;
    BARRIER();
    (void)REG(RADIO + 0x54);
    BARRIER();
    REG(FLAGS_SET) = 0x100u << HCI;
    return true;
}

static void channel_open(unsigned channel, void (*on_sent)(void), void (*on_received)(void))
{                                               /* hal_intersys_open 0x105b9f44 */
    REG(FLAGS_SET) = 0x100u << channel;
    REG(FLAGS_SET) = 0x1000u << channel;
    REG(FLAGS_CLEAR) = 0x11u << channel;
    REG(MAILBOX(channel) + 4) = TX_HEAD(channel);
    REG(TX_HEAD(channel)) = 0;
    bt.pending[channel] = 0;
    for (unsigned i = 0; i < BT_TX_BUFFERS; i++) store8(&tx_descriptor(channel, i)->used, 0);
    BARRIER();
    bt_port_interrupt(IRQ_SENT(channel), on_sent);
    if (on_received) bt_port_interrupt(IRQ_RECEIVED(channel), on_received);
}

/* The wake-up message: bt_drv_oper_btcore_with_rsp 0x1058db20. The radio core takes it when it is awake. */
static int wake_message(uint8_t message)
{
    const uint8_t text[8] = {1, 0, 0, 0, message, 0, 0, 0};
    uint32_t wait;
    for (wait = 0; transmit(WAKE, text, sizeof text) == BT_BUSY; wait++)
    {
        if (wait == 10) return BT_ASLEEP;
        bt_port_delay_us(100);
    }
    for (wait = 10; REG(FLAGS_SET) & UNTAKEN(WAKE); wait += 10)
    {
        if (wait == 300) return BT_ASLEEP;
        bt_port_delay_us(wait);
    }
    return BT_OK;
}

int bt_hold(void)
{
    int result = BT_OK;
    uint32_t state = bt_port_lock();
    bool first = bt.holds++ == 0;
    bt_port_unlock(state);
    if (first) result = wake_message(1);
    if (result) { bt.holds = 0; if (bt.client.event) bt.client.event(bt.client.context, BT_EVENT_FAILED); }
    return result;
}

void bt_release(void)
{
    uint32_t state = bt_port_lock();
    bool last = bt.holds && --bt.holds == 0;
    bt_port_unlock(state);
    if (last) (void)wake_message(2);
}

int bt_send(const uint8_t *h4, size_t length)
{
    if (!bt.started) return BT_NOT_STARTED;
    if (!length || length > BT_PACKET_MAX) return BT_BAD_LENGTH;
    return transmit(HCI, h4, length);
}

#if defined(BSP_DSP) && BSP_DSP
/* For each `words` line of the DSP trial (the SDK session's ladder stream): the radio transport as the AP sees it. TX descriptors and data live in
   always-on RAM at 0x23c0xxxx; if a DSP step takes their bank away, `d0` stops reading back what we wrote and `free` stays at 0.
   Nothing here reads the radio core's own RAM (0x68000000), which may be gone when this is wanted most. */
size_t bt_trial_words(char *out, size_t size)
{
    const struct descriptor *d = tx_descriptor(HCI, 0);
    int n = snprintf(out, size, "bt rx=%lu tx=%lu spur=%lu free=%u flags=%08lx head=%08lx d0=%08lx/%08lx/%lu/%08lx",
                     (unsigned long)bt_status.received, (unsigned long)bt_status.sent, (unsigned long)bt_status.spurious, bt_tx_free(),
                     (unsigned long)REG(FLAGS_SET), (unsigned long)REG(TX_HEAD(HCI)),
                     (unsigned long)d->next, (unsigned long)d->type, (unsigned long)d->length, (unsigned long)d->data);
    return n < 0 ? 0 : (size_t)n < size ? (size_t)n : size ? size - 1 : 0;
}

#endif
unsigned bt_tx_free(void)
{
    unsigned count = 0;
    for (unsigned i = 0; i < BT_TX_BUFFERS; i++) count += !in_use(HCI, i);
    return count;
}

bool bt_idle(void)
{
    if (!bt.started) return true;
    return !bt.waiting && !bt.holds && !REG(TX_HEAD(HCI)) && !REG(TX_HEAD(WAKE)) &&
           !(REG(FLAGS_SET) & (RECEIVED(HCI) | SENT(HCI) | SENT(WAKE)));
}

void bt_resume(void)                            /* hal_intersys_pm_notif_handler 0x105ba140 */
{
    if (!bt.started) return;
    for (unsigned channel = HCI; channel <= WAKE; channel++)
    {
        if (channel != HCI || !bt.waiting) REG(FLAGS_SET) = 0x100u << channel;
        REG(FLAGS_SET) = 0x1000u << channel;
    }
}

/* ---- start -------------------------------------------------------------------------------------------- */

static void antenna_switch(void)                /* hal_iomux_set_rf_switch 0x10694c, user 2 = Bluetooth */
{
    volatile uint32_t *users = (volatile uint32_t *)(uintptr_t)0x23c19000u;
    *users |= 2;
    set_bits(PADS + 0x0c, 0x0f000000, 0);       /* pad 0x16 is a plain GPIO without pulls */
    set_bits(PADS + 0x64, 0x00400000, 0);
    set_bits(PADS + 0x6c, 0x00400000, 0);
    REG(GPIO0 + 0x00) = 0x00400000;             /* high, then output */
    REG(GPIO0 + 0x04) = 0x00400000;
}

static void power_on(void)
{
    uint32_t state;
    /* memory of the radio core: awake, kept in sleep. hal_psc_btc_ram_ret_sleep 0x1019563e */
    set_bits(PSC + 0x174, 0x00000040, 0);
    set_bits(AON + 0xb0, 0xff00ff00, 0x0000ff00);
    set_bits(AON + 0xe8, 0x01ff01ff, 0x000001ff);
    set_bits(PSC + 0x168, 0x003e003e, 0);
    set_bits(AON + 0x28, 0xfff8fff8, 0);
    set_bits(AON + 0x30, 0x007f007f, 0);
    set_bits(AON + 0x24, 0xfff8fff8, 0x0000fff8);
    set_bits(AON + 0x2c, 0x007f007f, 0x0000007f);
    /* power domain, switch by switch: hal_psc_bt_enable 0x10195660 */
    state = REG(PSC + 0x30);
    if (state & 8) { REG(PSC + 0x30) = 0xcafe03f7; (void)REG(PSC); BARRIER(); bt_port_delay_us(1000); }
    if (state & 0x100) { REG(PSC + 0x30) = 0xcafe02f7; (void)REG(PSC); BARRIER(); bt_port_delay_us(1000); }
    if (state & 4) REG(PSC + 0x30) = 0xcafe02f3;
    if (state & 2) REG(PSC + 0x30) = 0xcafe02f1;
    if (state & 1) REG(PSC + 0x30) = 0xcafe02f0;
    REG(PSC + 0x04) = 0;
    (void)REG(PSC);
    BARRIER();
    REG(AON + 0x180) = 0x10;                    /* clocks: hal_cmu_bt_clock_enable 0x1047d0 */
    (void)REG(AON);
    REG(AON + 0x04) = 0x100;
    REG(AON + 0xa0) = 0x2000;
    (void)REG(AON);
    bt_port_delay_us(1000);
    REG(AON + 0x194) = 0x10;                    /* out of reset, not the CPU: hal_cmu_bt_sys_reset_clear 0x1047f0 */
    (void)REG(AON);
    REG(AON + 0xcc) = 8;
    REG(CMU + 0x00) = 0x800000;
    REG(CMU + 0x38) = 0x800000;
    (void)REG(AON);
    set_bits(RADIO + 0x08, 0x200, 0x200);       /* hal_cmu_bt_module_init 0x104850 */
    set_bits(RADIO + 0x2c, 0x1c0, 0x1c0);
    set_bits(AON + 0x1c, 0x80000, 0x80000);
    set_bits(AON + 0x18, 0x2000000, 0x2000000);
    bt_port_delay_us(2000);
    set_bits(AON + 0x98, 0xffc, 0x554);         /* shared RAM blocks 1-5 to the radio core: 0x10195dc6 */
    (void)REG(AON);
    (void)REG(AON);
}

static void run_program(void)                   /* bt_controller_open 0x1059dc4c, hal_cmu_btc_start_cpu 0x104824 */
{
    uint32_t table = (PROGRAM_STACK - 0x80) & ~0x7fu;
    uint32_t old = REG(AON + 0x168);
    REG(AON + 0x168) = table | (old & 0x7f);
    REG(table) = PROGRAM_STACK;
    REG(table + 4) = PROGRAM_ENTRY;
    BARRIER();
    REG(AON + 0xcc) = 0x80;                     /* the CPU */
    (void)REG(AON);
}

/* Transmit power per level, the same for classic and LE: bt_drv_tx_pwr_init 0x1058f994 with the stock's
   default setting (the factory data has none). Registers of one level: six groups, level 1..7. */
static void transmit_power(void)
{
    static const uint16_t group[2][6] = {
        {0x23d8, 0x23f7, 0x2409, 0x2428, 0x2438, 0x2468}, {0x23e0, 0x2328, 0x2411, 0x2440, 0x2448, 0x2470}};
    static const uint16_t level[7][3] = {               /* -12, -8, -4, 0, 5, 9, 13 dBm */
        {0xc16a, 0x1b41, 0x6618}, {0xc26a, 0x1b41, 0x6618}, {0xc20a, 0x1b43, 0x6618}, {0xc2ca, 0x1b43, 0x6798},
        {0xc4ea, 0x1b43, 0x6618}, {0xc5ca, 0x1b47, 0x6618}, {0xc6ea, 0x1b7f, 0x4818}};
    for (int kind = 0; kind < 2; kind++)
        for (int i = 0; i < 7; i++)
        {
            const uint16_t *base = group[kind];
            analog_write(base[0] + i + 1, 0x46b0);
            analog_write(base[1] + i + 1, level[i][0]);
            analog_write(base[2] + i + 1, level[i][1]);
            analog_write(base[3] + i + 1, level[i][2]);
            analog_write(base[4] + i + 1, 0x0fc6);
            analog_write(base[5] + i + 1, 0);
            analog_bits(base[0] + i + 1, 0x004, 0);     /* bt_drv_rf_pa_sel 0x1058f178 */
            analog_bits(base[0] + i + 1, 0x080, 0x080);
            analog_bits(base[0] + i + 1, 0x010, 0x010);
            analog_bits(base[0] + i + 1, 0x100, 0);
        }
}

static void tune_radio(uint16_t crystal)        /* btdrv_rf_init 0x1058fb10 */
{
    uint16_t trim = 0;
    analog_bits(0x2073, 0x8000, 0);
    analog_bits(0x24a3, 0x0007, 6);
    analog_bits(0x2c43, 0x0f00, 0);
    for (size_t i = 0; i < sizeof rf_setup / sizeof *rf_setup; i++)
    {
        analog_write(rf_setup[i].address, rf_setup[i].value);
        (void)analog_read(rf_setup[i].address);
    }
    transmit_power();
    for (int bit = 0; bit < 9; bit++)           /* one capacitor at a time, so that the clock does not jump: 0x1058fa78 */
    {
        if (crystal >> bit & 1)
        {
            trim |= 1u << bit;
            analog_bits(0x2c10, 0x1ff, trim);
        }
        bt_port_delay_us(1000);
    }
}

static void calibrate(void)                     /* btdrv_pa_bias_current_calib_by_efuse 0x1058fbd4 */
{
    /* The stock raises the core supply for the read (pmu_efuse_ctrl_config 0x10191278). We leave the supplies alone and
       read twice instead: a wrong bias is worse than none. */
    uint16_t bias;
    if (!bt_port_fuse(0x32, &bias)) return;
    bt_status.fuse = bias;
    if (!(bias & 0x20)) return;                 /* this chip was not measured */
    bias = (uint16_t)(bias << 7) & 0x0f80;
    for (unsigned address = 0x2428; address < 0x2448; address++)
    {
        if (address == 0x2430) address = 0x2440;
        if (analog_read(address) == 0x4818) analog_bits(address, 0x0f80, bias);
    }
}

static void start_packet(void *context, const uint8_t *h4, size_t length)
{
    (void)context;
    if (length < 7 || h4[0] != 4 || h4[1] != 0x0e) return;      /* command complete */
    if ((h4[4] | h4[5] << 8) != bt.expected) return;
    bt.status = h4[6];
    if (bt.expected == 0x1001 && length >= 10)                  /* bt_tester_cmd_receive_evt_analyze 0x1058d98c */
    {
        unsigned date = h4[8] | h4[9] << 8, year = date >> 9, month = date >> 5 & 15, day = date & 31;
        bt_status.program_date = (year / 10 << 4 | year % 10) << 16 | (month / 10 << 4 | month % 10) << 8 |
                                 (day / 10 << 4 | day % 10);
    }
    bt.answered = true;
}

static bool command(const uint8_t *body, unsigned settle_us)   /* body: opcode, length, parameters */
{
    uint8_t packet[4 + 255];
    size_t length = 3u + body[2];
    packet[0] = 1;
    memcpy(packet + 1, body, length);
    bt.expected = body[0] | body[1] << 8;
    bt.answered = false;
    if (transmit(HCI, packet, 1 + length)) return false;
    /* The stock waits for "sent" and 1 ms, and ignores the answers. We want the answer. */
    for (unsigned wait = 0; wait < 400 && !bt.answered; wait++)
    {
        (void)bt_poll();
        if (!bt.answered) bt_port_delay_us(wait < 20 ? 50 : 1000);
    }
    if (!bt.answered) bt_status.unanswered++;
    else if (bt.status) bt_status.refused++;
    bt_port_delay_us(settle_us);
    return bt.answered;
}

static bool vendor_commands(void)               /* btdrv_hciprocess 0x1058f000 */
{
    for (size_t at = 0; at < sizeof vendor_setup; at += 3u + vendor_setup[at + 2])
    {
        bool answered = command(vendor_setup + at, 1000);
        if (at == 0 && !answered) return false; /* nobody there: do not wait 400 ms for each of the others */
    }
    for (unsigned page = 0, count = sizeof retained_registers / 4; page * 30 < count; page++)
    {                                           /* btdrv_hci_set_poweron_reg 0x1058ee58 */
        uint8_t body[3 + 6 + 30 * 4] = {0xff, 0xfc, 0, 1, 1, page == 0, 30, (uint8_t)page, (uint8_t)count};
        unsigned n = count - page * 30 < 30 ? count - page * 30 : 30;
        body[2] = (uint8_t)(6 + n * 4);
        memcpy(body + 9, retained_registers + page * 30, n * 4);
        (void)command(body, 2000);
    }
    return true;
}

static void write_program(uint32_t to, const uint8_t *from, size_t size)
{
    for (size_t i = 0; i < size; i++) *(volatile uint8_t *)(uintptr_t)(to + i) = from[i];
}

static int tune_program(void)                   /* bt_drv_reg_op_init 0x10590e8c */
{
    uint8_t *rssi = (uint8_t *)(uintptr_t)PROGRAM_RSSI;
    int result = bt_hold();
    if (result) return result;
    write_program(PROGRAM_GAIN_1M, gain_1m, sizeof gain_1m);
    write_program(PROGRAM_GAIN_2M, gain_2m, sizeof gain_2m);
    write_program(PROGRAM_GAIN_ECC, gain_ecc, sizeof gain_ecc);
    /* signal strength limits: bt_drv_reg_op_init_rssi_setting 0x10590cf4 */
    static const struct { uint8_t at, size; uint16_t value; } field[] = {
        {0x04, 4, 80}, {0x08, 4, 100}, {0x1c, 4, 80}, {0x20, 4, 100}, {0x28, 2, 80}, {0x0c, 4, 5}, {0x10, 4, 0x160},
        {0x2a, 2, 200}, {0x16, 1, 0x9c}, {0x17, 1, 0x9c}, {0x25, 1, 0x9c}, {0x2e, 2, 20}, {0x00, 1, 1}, {0x14, 1, 3},
        {0x15, 1, 3}, {0x18, 1, 0}, {0x24, 1, 3}, {0x26, 1, 0}, {0x27, 1, 0xa6}, {0x2c, 1, 1}, {0x2d, 1, 0xa6},
        {0x30, 2, 800}};
    for (size_t i = 0; i < sizeof field / sizeof *field; i++)
        switch (field[i].size)
        {
            case 1: *(volatile uint8_t *)(rssi + field[i].at) = (uint8_t)field[i].value; break;
            case 2: *(volatile uint16_t *)(void *)(rssi + field[i].at) = field[i].value; break;
            default: *(volatile uint32_t *)(void *)(rssi + field[i].at) = field[i].value;
        }
    set_bits(0x6d040c7c, 0x6000, 0x2000);       /* btdrv_reg_op_play_trig_mode_set 0x10590d68 */
#ifdef __NuttX__
    /* Snapshot the controller's startup measurement under the existing tuning hold. */
    uint32_t raw = REG(0x68009fa8), hz = REG(0x6800a348);         /* BTC 0x60486ca4–0x60486cba */
    uint32_t cmu = REG(RADIO + 0x38), cycles = REG(RADIO + 0x44) & 0xffu;
    unsigned sca = *(volatile const uint16_t *)(uintptr_t)0x6800a31c;
    unsigned pending = *(volatile const uint8_t *)(uintptr_t)0x6800a32e;
#endif
    bt_release();
#ifdef __NuttX__
    bt_log("BTC clock hz=%lu raw=%lu cycles=%lu pending=%u sca=%u cmu38=%08lx",
           (unsigned long)hz, (unsigned long)raw, (unsigned long)cycles + 1, pending, sca, (unsigned long)cmu);
#endif
    return BT_OK;
}

/* bt_temperature_comp_handler 0x1058fffc, every 10 s in the stock. Its correction of the transmit power below
   0 and above 40 degrees (btdrv_compensate_txpower) is not here; nor is its PMU part (pmu_temperature_config). */
void bt_temperature(int celsius)
{
    static const struct { uint16_t address, clear, cold, warm; } step[] = {
        {0x24a3, 0x0007, 0x0002, 0x0006}, {0x2135, 0xff00, 0x1400, 0x5400}, {0x214a, 0x0010, 0x0010, 0},
        {0x214b, 0x0040, 0x0040, 0}, {0x24a4, 0x1fc0, 0, 0x1fc0}, {0x24a5, 0x00ff, 0, 0x00ff}};
    bool cold = bt.cold ? celsius < 10 : celsius < 5;
    if (!bt.started || cold == bt.cold) return;
    bt.cold = cold;
    for (size_t i = 0; i < sizeof step / sizeof *step; i++)
        analog_bits(step[i].address, step[i].clear, cold ? step[i].cold : step[i].warm);
    for (unsigned level = 0x2439; level < 0x2440; level++)
    {
        analog_bits(level, 7, cold ? 7 : 6);
        analog_bits(level + 0x10, 7, cold ? 7 : 6);
    }
    analog_bits(0x2c11, 0xc0, cold ? 0xc0 : 0);         /* stronger crystal start: 0x1058fc7c */
}

/* The stock AP sets these at its own start (pmu_rf_ana_init 0x10190ad0, pmu_dcdc_ana_set_volt 0x10c804), on the crystal's 26 MHz and before
   PSRAM runs. BOOT2 leaves other values. analog.c does the same before the kernel starts; here it is too late for that, so we only look
   whether it did. The last two are the analog supply `vana`: ae before this chip's own correction, at most 15 either way, so not compared. */
const struct bt_trim bt_trims[BT_TRIMS] = {
    {0x2c16, 0x3e00, 0x1000}, {0x2c18, 0xf380, 0x8200}, {0x2c2b, 0x0fff, 0x0888}, {0x2c2a, 0x01ff, 0x0124},
    {0x2c15, 0xf000, 0x8000}, {0x2c28, 0x0fff, 0x0888},
    {0x0075, 0, 0x00ae}, {0x0047, 0, 0xaeae}};

#if defined(BSP_BTH) && BSP_BTH
static int start_radio(const struct bt_client *client)
#else
int bt_start(const struct bt_client *client)    /* btdrv_start_bt 0x105905b0 */
#endif
{
    struct bt_identity identity;
    int result;
    if (bt.started) return BT_OK;
    memset((void *)&bt_status, 0, sizeof bt_status);
    memset(&bt, 0, sizeof bt);
    identity_parse((const uint8_t *)BT_IDENTITY_FLASH, &identity, true);

    /* What the radio core writes must never sit in our cache, and its registers are in an address range that
       counts as cached RAM unless the MPU says otherwise (docs/hw/bt.md, section 3). */
    bt_port_map(0x68000000u, 0x00800000u, false);
    bt_port_map(0x6d000000u, 0x02000000u, true);
    bt_port_map(0x23c00000u, 0x00020000u, false);
    if (bt_status.unmapped) return BT_NOT_MAPPED;

    bt_status.stage = STAGE_ANALOG;
    result = analog_open();
    if (result) return result;
    for (size_t i = 0; i < BT_TRIMS; i++) bt_status.trims[i] = analog_read(bt_trims[i].address);
    set_bits(PADS + 0x48, 0x3000, 0);           /* the radio core may use the analog bus: 0x106660 */
    antenna_switch();
    memset((void *)(uintptr_t)0x23c1ffe0u, 0, 0x20);    /* nothing shares the antenna: coex_cfg_init 0x1059d94c */

    bt_status.stage = STAGE_POWER;
    power_on();
    bt_status.stage = STAGE_COPY;
    bt_port_copy(PROGRAM_LOAD, bt_radio_program, (size_t)(bt_radio_program_end - bt_radio_program));
    bt_status.stage = STAGE_RUN;
    run_program();
    bt_port_delay_us(100000);

    REG(0x6e102000) = 1;                        /* lets the AP read the radio core's program counter: 0x1058d5fc */
    REG(0x6e102004) = 2;
    *(volatile uint8_t *)(uintptr_t)PROGRAM_HOST_SELECT = 1;    /* HCI through the mailbox: 0x10590e7c */
    set_bits(RADIO + 0xa8, 1, 1);               /* hal_cmu_btpcm_sel_cfg 0x104880 */
    channel_open(WAKE, wake_sent, NULL);

    bt_status.stage = STAGE_RADIO;
    radio_supply();
    tune_radio(identity.crystal);
#ifdef __NuttX__
    uint16_t fcap = analog_read(0x2c10), drive = analog_read(0x2c11);
    uint16_t osc = analog_read(0x0061), select = analog_read(bt.short_pmu ? 0x0002 : 0x001b), slow_trim = analog_read(0x006f);
    bt_log("XTAL 2c10=%04x want=%03x 2c11=%04x slow 0061=%04x sel=%04x 006f=%04x vana=%04x/%04x",
           fcap, identity.crystal, drive, osc, select, slow_trim, bt_status.trims[6], bt_status.trims[7]);
#endif
    bt_status.stage = STAGE_DIGITAL;
    for (size_t i = 0; i < sizeof digital_setup / sizeof *digital_setup; i++)
        if (digital_setup[i].clear) set_bits(digital_setup[i].address, digital_setup[i].clear, digital_setup[i].set);
        else REG(digital_setup[i].address) = digital_setup[i].set;
    bt_status.stage = STAGE_CALIBRATION;
    calibrate();

    bt_status.stage = STAGE_COMMANDS;
    bt.client.packet = start_packet;
    channel_open(HCI, hci_sent, hci_received);
    if (!vendor_commands()) return BT_NO_ANSWER;
    if (bt_status.program_date <= PROGRAM_OLDEST) return BT_WRONG_PROGRAM;

    bt_status.stage = STAGE_TUNING;
    result = tune_program();
    if (result) return result;
    bt.client = *client;
    bt.started = true;
    bt_status.stage = STAGE_READY;
    return BT_OK;
}

#if defined(BSP_BTH) && BSP_BTH
static bool start_returned;

int bt_start(const struct bt_client *client)
{
    __atomic_store_n(&start_returned, false, __ATOMIC_RELEASE);
    int result = start_radio(client);
    __atomic_store_n(&start_returned, true, __ATOMIC_RELEASE);
    return result;
}

bool bt_start_returned(void)
{
    return __atomic_load_n(&start_returned, __ATOMIC_ACQUIRE);
}
#endif

/* ---- NuttX side ---------------------------------------------------------------------------------------- */

#ifdef __NuttX__
#include <nuttx/arch.h>
#include <nuttx/irq.h>
#include <nuttx/signal.h>

#include "input.h"

void bt_port_delay_us(uint32_t microseconds)
{
    uint64_t end = boot_time_us() + microseconds;
    while (microseconds >= 1000 && boot_time_us() + 1000 <= end) nxsig_usleep(1000);
    while (boot_time_us() < end) {}
}

uint32_t bt_port_lock(void) { return up_irq_save(); }
void bt_port_unlock(uint32_t state) { up_irq_restore(state); }

static int interrupt(int irq, void *context, void *handler)
{
    (void)irq;
    (void)context;
    ((void (*)(void))handler)();
    return 0;
}

void bt_port_interrupt(int irq, void (*handler)(void))
{
    irq_attach(irq + 16, interrupt, (void *)handler);
    up_prioritize_irq(irq + 16, 0xa0);
    up_enable_irq(irq + 16);
}

bool bt_port_fuse(unsigned word, uint16_t *value) { return io_fuse(word, value) == 0; }

void bt_port_map(uintptr_t start, size_t size, bool device)     /* the map itself is the boot code's */
{
    bt_status.unmapped += !boot_memory_is(start, size, device ? BOOT_DEVICE : BOOT_UNCACHED);
}

void bt_port_copy(uintptr_t to, const void *from, size_t size)
{
    volatile uint32_t *out = (volatile uint32_t *)to;
    const uint32_t *in = from;
    for (size = (size + 3) / 4; size--; ) *out++ = *in++;
    BARRIER();
}
#endif
