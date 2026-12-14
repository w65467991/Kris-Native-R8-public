/* What the radio driver and the host read from the flash of the device: who it is, and the stock's pairing keys.
   The layouts are written down again here from docs/hw/bt.md, sections 4 and 7. */
#include <string.h>

#include "bt.h"
#include "check.h"

int checks;
void bt_port_delay_us(uint32_t us) { (void)us; }
uint32_t bt_port_lock(void) { return 0; }
void bt_port_unlock(uint32_t state) { (void)state; }
void bt_port_interrupt(int irq, void (*handler)(void)) { (void)irq; (void)handler; }
void bt_port_map(uintptr_t start, size_t size, bool device) { (void)start; (void)size; (void)device; }
bool bt_port_fuse(unsigned word, uint16_t *value) { (void)word; *value = 0; return false; }
void bt_port_copy(uintptr_t to, const void *from, size_t size) { (void)to; (void)from; (void)size; }
const uint8_t bt_radio_program[4], bt_radio_program_end[4];

static uint8_t flash[BT_IDENTITY_SIZE];
static const uint8_t classic[6] = {1, 2, 3, 0x4e, 0x52, 2}, le[6] = {1, 2, 3, 0x4e, 0x52, 0xf2};
static const uint8_t trial_classic[6] = {0x01, 0xAA, 0x00, 0x00, 0x00, 0x02};
static const uint8_t fallback[6] = {1, 0, 0, 0, 0x4e, 0x52};

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t crc(const uint8_t *p, size_t n)         /* zlib's, with a table as a second opinion */
{
    static uint32_t table[256];
    uint32_t c = ~0u;
    for (uint32_t i = 0; i < 256; i++) { uint32_t v = i; for (int k = 0; k < 8; k++) v = v & 1 ? v >> 1 ^ 0xedb88320u : v >> 1; table[i] = v; }
    while (n--) c = table[(c ^ *p++) & 255] ^ c >> 8;
    return ~c;
}

static uint8_t *factory(unsigned copy, unsigned version, const char *name, uint32_t crystal)
{
    uint8_t *s = flash + 0xe000 + 0x2000 * copy;
    memset(s, 0xff, 0x800);
    if (version == 2)
    {
        put32(s, 0x0002ba80);
        put32(s + 0x12c, 0x144);
        memset(s + 0x13c, 0, 32);
        strcpy((char *)s + 0x13c, name);
        memcpy(s + 0x238, classic, 6);
        memcpy(s + 0x240, le, 6);
        put32(s + 0x250, crystal);
        put32(s + 0x130, crc(s + 0x134, 0x144));
    }
    else
    {
        put32(s, 0x0001ba80);
        strcpy((char *)s + 0x10, name);
        memcpy(s + 0x10c, classic, 6);
        memcpy(s + 0x114, le, 6);
        put32(s + 0x124, crystal);
        put32(s + 4, crc(s + 8, 0x120));
    }
    return s;
}

static void wifi(unsigned copy, unsigned crystal, uint8_t marker, uint8_t flag)
{
    uint8_t *s = flash + 0xe800 + 0x2000 * copy;
    memset(s, 0, 0x2c8);
    put32(s, 0x0002ba80);
    s[0xe] = (uint8_t)crystal; s[0xf] = (uint8_t)(crystal >> 8);
    s[0x18] = marker;
    s[0x19] = flag;
    put32(s + 4, crc(s + 8, 0x2c0));
}

static void user(unsigned offset, uint32_t version, bool bond, const char *name)
{
    uint8_t *s = flash + offset;
    memset(s, 0, 0x2000);
    put32(s + 0x1ef4, 0x013500c2);
    put32(s + (offset ? 0x1eec : 0x1ef0), version);
    if (bond)
    {
        put32(s + 0x1cec, 0x8c1a8968);
        memcpy(s + 0x1cec + 10, "\xa1\xa2\xa3\xa4\xa5\xa6", 6);
        s[0x1cec + 16] = 2;
    }
    if (name) { put32(s + 0x1d70, 0x8c1a8968); strcpy((char *)s + 0x1d74, name); }
}

static void identity(void)
{
    struct bt_identity me;
    memset(flash, 0xff, sizeof flash);
    bt_identity_parse(flash, &me);                      /* an empty chip */
    CHECK(!me.factory && !me.bound && !me.trimmed && me.crystal == 0x100 && me.model == 6 && me.colour == 1);
    CHECK(!memcmp(me.classic, fallback, 6) && !memcmp(me.le, fallback, 6) && !strcmp(me.name, "RayNeo"));
    memset(flash, 0, sizeof flash);
    bt_identity_parse(flash, &me);
    CHECK(!me.factory && !me.bound);

    for (unsigned version = 1; version <= 2; version++)
    {
        memset(flash, 0xff, sizeof flash);
        factory(1, version, "Second", 0x143);           /* only the second copy */
        bt_identity_parse(flash, &me);
        CHECK(me.factory && !memcmp(me.classic, classic, 6) && !memcmp(me.le, le, 6) && me.crystal == 0x143 && me.trimmed);
        CHECK(!strcmp(me.name, "Second"));
        factory(0, 2, "First", 0);
        bt_identity_parse(flash, &me);
        CHECK(me.factory && !strcmp(me.name, "First") && !me.trimmed && me.crystal == 0x100);
        flash[0xe000 + 0x240] ^= 1;                     /* a damaged first copy */
        bt_identity_parse(flash, &me);
        CHECK(me.factory && me.crystal == 0x143 && !strcmp(me.name, "Second"));
    }
    memset(flash, 0xff, sizeof flash);
    factory(0, 2, "cust_bt", 0x120);
    wifi(0, 0x0d7, 0, 1);
    bt_identity_parse(flash, &me);
    CHECK(me.crystal == 0xd7 && me.trimmed);            /* the Wi-Fi record goes before */
    CHECK(strcmp(me.name, "cust_bt") && me.name[0]);    /* the factory's default is no name to show */
    wifi(1, 0x0d8, 0, 1);
    wifi(0, 0x0d7, 0, 0);
    bt_identity_parse(flash, &me);
    CHECK(me.crystal == 0x120 && me.trimmed);          /* valid primary Wi-Fi with no trim */
    wifi(0, 0x0d7, 0xba, 0);
    factory(1, 1, "Calibrated backup", 0);
    bt_identity_parse(flash, &me);
    CHECK(!strcmp(me.name, "Calibrated backup") && me.crystal == 0xd8 && me.trimmed);

    uint8_t *device = flash + 0x4000;
    memset(device, 0, 0x2000);
    put32(device + 0x1ffc, 0x0135011b);
    strcpy((char *)device + 0xf, "X1-EU-2C");
    memcpy(device + 0x32, "ABC1234567890XYZ", 16);
    memcpy(device + 0x1e5, "1,", 2);
    bt_identity_parse(flash, &me);
    CHECK(me.model == 7 && me.colour == 2 && me.lens_data && !strcmp(me.serial, "ABC1234567890XY"));
    device[0x32 + 4] = 0xff;
    bt_identity_parse(flash, &me);
    CHECK(!strcmp(me.serial, "ABC1"));

    user(0x2000, 5, true, "Mine");
    bt_identity_parse(flash, &me);
    CHECK(me.bound && !memcmp(me.phone, "\xa1\xa2\xa3\xa4\xa5\xa6", 6) && !strcmp(me.name, "Mine"));
    user(0, 6, false, "Newer");
    bt_identity_parse(flash, &me);
    CHECK(!me.bound && !strcmp(me.name, "Newer"));
    user(0, 5, false, "Same age");
    bt_identity_parse(flash, &me);
    CHECK(me.bound && !strcmp(me.name, "Mine"));
    flash[0x2000 + 0x1cec + 16] = 1;                    /* pairing was begun and not finished */
    bt_identity_parse(flash, &me);
    CHECK(!me.bound);
}

static void trial_identity(void)
{
    struct bt_identity me;
    memset(flash, 0xff, sizeof flash);
    user(0x2000, 9, false, "RayNeo iO-DE01");
    put32(flash + 0x4000 + 0x1ffc, 0x0135011b);
    memcpy(flash + 0x4000 + 0x1e5, "1,", 2);
    bt_identity_parse(flash, &me);
    CHECK(!me.factory && !me.bound && !strcmp(me.name, "RayNeo iO-DE01") && me.lens_data);

    uint8_t *s = factory(0, 2, "Factory", 0x143);
    factory(1, 1, "Backup", 0x144);
    memcpy(s + 0x238, trial_classic, sizeof trial_classic);
    for (unsigned i = 0; i < 2; i++)
    {
        /* 108's classic bytes are known. Its LE bytes are unknown, so try both values 201 refused. */
        memset(s + 0x240, i ? 0xff : 0, 6);
        put32(s + 0x130, crc(s + 0x134, 0x144));
        bt_identity_parse(flash, &me);
        CHECK(me.factory && !memcmp(me.classic, trial_classic, 6) && !memcmp(me.le, s + 0x240, 6));
        CHECK(!me.bound && !strcmp(me.name, "RayNeo iO-DE01") && me.model == 6 && me.colour == 1 && me.lens_data);
    }
    memcpy(s + 0x240, le, sizeof le);
    memset(flash + 0x2000, 0xff, 0x2000);
    strcpy((char *)s + 0x13c, "RayNeo iO-DE01");
    /* A CRC-valid length can end just after the two addresses, before crystal and the other fields. */
    put32(s + 0x12c, 0x112);
    put32(s + 0x130, crc(s + 0x134, 0x112));
    bt_identity_parse(flash, &me);
    CHECK(me.factory && !memcmp(me.classic, trial_classic, 6) && !memcmp(me.le, le, 6));
    CHECK(!strcmp(me.name, "RayNeo iO-DE01") && me.crystal == 0x143);
    for (unsigned length = 0x264; length <= 0x265; length++)
    {
        put32(s + 0x12c, length);
        put32(s + 0x130, crc(s + 0x134, length));
        bt_identity_parse(flash, &me);
        CHECK(me.factory && !memcmp(me.classic, length == 0x264 ? trial_classic : classic, 6));
    }
    put32(s + 0x12c, UINT32_MAX);
    memset(flash + 0x10000, 0xff, 0x2000);
    bt_identity_parse(flash, &me);
    CHECK(!me.factory && !strcmp(me.name, "RayNeo") && !memcmp(me.classic, fallback, 6));
}

static void zero_length_record(void)
{
    /* The shape of the record on the owner's glasses (their NOR tail was read on 2026-12-10; its bytes are not here): version 2, length 0,
       stored CRC 0. The CRC of nothing is 0, so the stock takes it, addresses and all. 201 refused it and advertised 52:4E:00:00:00:01. */
    struct bt_identity me;
    memset(flash, 0xff, sizeof flash);
    uint8_t *s = factory(0, 2, "Synthetic", 0x143);
    put32(s + 0x12c, 0);
    put32(s + 0x130, 0);
    CHECK_IS(crc(s + 0x134, 0), 0u);
    bt_identity_parse(flash, &me);
    CHECK(me.factory && !memcmp(me.classic, classic, 6) && !memcmp(me.le, le, 6));
    CHECK(!strcmp(me.name, "Synthetic") && me.crystal == 0x143);
    put32(s + 0x130, 1);                                /* the same with a CRC that is not the one of nothing: no record */
    bt_identity_parse(flash, &me);
    CHECK(!me.factory && !memcmp(me.classic, fallback, 6) && !memcmp(me.le, fallback, 6));
}

static void bonds(void)
{
    static uint8_t file[0x2000];
    struct bt_bond bond[BT_BONDS];
    for (unsigned record = 0x1bb; record <= 0x1d0; record += 0x15)      /* 1.0.4.12's and a longer one */
    {
        size_t size = 0x5a + 8 * record + 4;
        memset(file, 0, sizeof file);
        put32(file, (uint32_t)size);
        CHECK_IS(bt_bonds_parse(file, size, bond), 0);
        uint8_t *r = file + 0x5a + 2 * record;
        memcpy(r, "\1\2\3\4\5\6", 6);                   /* an iPhone: Secure Connections, random number and EDIV zero */
        memset(r + 0x150, 0x77, 16);
        memset(r + 0x1a4, 0x99, 16);
        r = file + 0x5a + 5 * record;
        memcpy(r, "\1\2\3\4\5\7", 6);                   /* classic only */
        r = file + 0x5a + 7 * record;
        memcpy(r, "\1\2\3\4\5\x08", 6);
        r[6] = 1;
        memset(r + 0x150, 0x55, 16);
        memcpy(r + 0x160, "\1\2\3\4\5\6\7\x08\x0a\x0b", 10);
        CHECK_IS(bt_bonds_parse(file, size, bond), 2);
        CHECK(bond[0].address[5] == 6 && !bond[0].address_type && bond[0].ltk[0] == 0x77 && bond[0].irk[15] == 0x99 && !bond[0].ediv[0]);
        CHECK(bond[1].address[5] == 8 && bond[1].address_type == 1 && !bond[1].irk[0] && bond[1].rand[7] == 8 && bond[1].ediv[1] == 11);
        CHECK_IS(bt_bonds_parse(file, size - 1, bond), 0);              /* cut short */
        put32(file, (uint32_t)size - 1);
        CHECK_IS(bt_bonds_parse(file, size, bond), 0);
        put32(file, 0xffffffff);
        CHECK_IS(bt_bonds_parse(file, size, bond), 0);
        CHECK(!bond[0].ltk[0]);
    }
    for (size_t size = 0; size < sizeof file; size += 13)               /* anything at any length stays inside */
    {
        uint8_t *copy = malloc(size + 1);
        for (size_t i = 0; i < size; i++) copy[i] = (uint8_t)(i * 7 + size);
        if (size > 4) put32(copy, (uint32_t)size);
        int count = bt_bonds_parse(copy, size, bond);
        CHECK(count >= 0 && count <= BT_BONDS);
        free(copy);
    }
}

int main(void)
{
    identity();
    trial_identity();
    zero_length_record();
    bonds();
    printf("device: %d checks\n", checks);
    return 0;
}
