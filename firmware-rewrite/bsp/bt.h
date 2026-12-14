/* Bluetooth radio core of the RayNeo iO (BEST1700): power, program, calibration, HCI transport.
   Study with the stock function behind every step: docs/hw/bt.md.

   The radio core (BTC) runs the vendor's controller program from its own RAM. This file powers it, copies
   the program in, starts it, tunes the radio and moves HCI packets. Everything above HCI is in
   nuttx/rayneo_ble.c. Nothing else touches the radio's registers or memory. */
#ifndef RAYNEO_BSP_BT_H
#define RAYNEO_BSP_BT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BT_PACKET_MAX 1560              /* H4 packet incl. type byte: size of the stock's transmit buffers */
#define BT_TX_BUFFERS 3

enum bt_event { BT_EVENT_RECEIVED = 1, BT_EVENT_SENT = 2, BT_EVENT_FAILED = 4 };

struct bt_client
{
    /* From bt_poll() in the caller's thread: one complete H4 packet (type byte first).
       The buffer is valid for the duration of the callback. */
    void (*packet)(void *context, const uint8_t *h4, size_t length);
    /* From an interrupt, only to wake the thread: RECEIVED = call bt_poll(), SENT = a buffer is free. */
    void (*event)(void *context, unsigned events);
    void *context;
};

enum bt_result
{
    BT_OK = 0,
    BT_BUSY = -1,                       /* all transmit buffers are with the radio: wait for BT_EVENT_SENT */
    BT_BAD_LENGTH = -2,
    BT_NOT_STARTED = -3,
    BT_NO_ANALOG_BUS = -4,              /* the chip id behind the analog bus is wrong: the radio cannot be tuned */
    BT_NO_ANSWER = -5,                  /* the radio program never answered: not powered, not copied or crashed */
    BT_WRONG_PROGRAM = -6,              /* build date older than the interface this file was written for */
    BT_ASLEEP = -7,                     /* bt_hold: the radio core did not wake up within 4.5 ms */
    BT_NOT_MAPPED = -8,                 /* the boot code's MPU map would cache the radio's memory or registers */
    BT_OTHER_PMU = -9                   /* a power chip the stock does not run with: nothing was written to it */
};

/* Powers and starts the radio core. Blocks for about 200 ms; needs interrupts and the scheduler.
   Call once, from a thread, before anything else here. */
int bt_start(const struct bt_client *client);
#if defined(BSP_BTH) && BSP_BTH
bool bt_start_returned(void);
#endif

/* Queues one H4 packet (copied). Any thread. */
int bt_send(const uint8_t *h4, size_t length);
unsigned bt_tx_free(void);
#if defined(BSP_DSP) && BSP_DSP
size_t bt_trial_words(char *out, size_t size);   /* one line of radio transport words for the DSP trial */
#endif

/* Hands received packets to client->packet. Returns false when there was nothing. One thread only. */
bool bt_poll(void);

/* Sleep hints. bt_idle(): nothing under way, the AP may stop its clocks. bt_resume(): after the AP's
   power-down the interrupt masks are lost; call it before interrupts are enabled again. The radio core
   sleeps on its own; bt_hold/bt_release keep it awake around accesses to its memory or registers. */
bool bt_idle(void);
void bt_resume(void);
int bt_hold(void);
void bt_release(void);

/* Every 10 s with the board temperature, as the stock does: crystal and gain settings below 5 degrees. */
void bt_temperature(int celsius);

/* Write one timestamped line to the retained BLE log. */
void bt_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* Who this device is, from the end of the NOR flash (read only). Bluetooth addresses are little endian as HCI
   wants them; the phone's id is in the order the app sends it. */
struct bt_identity
{
    uint8_t classic[6];                 /* the address our app calls the identity (there in display order) */
    uint8_t le[6];
    char name[33];                      /* the owner's name for the glasses, else the factory's */
    char serial[16];
    uint8_t model;                      /* 6 domestic, 7 overseas */
    uint8_t colour;                     /* 1 black, 2 green, 3 grey */
    bool lens_data;                     /* the factory wrote lens measurements */
    uint16_t crystal;                   /* 9-bit load trim of the 26 MHz crystal, 0x100 = untrimmed */
    bool factory;                       /* false: no valid record, the addresses are not this device's */
    bool trimmed;
    bool bound;                         /* the stock firmware is bonded with the phone below */
    uint8_t phone[6];
};
#define BT_IDENTITY_FLASH 0x30fee000u
#define BT_IDENTITY_SIZE  0x12000u
void bt_identity(struct bt_identity *out);
#if BSP_DSP
bool bt_factory_classic(uint8_t address[6]);
#endif
void bt_identity_parse(const uint8_t *flash, struct bt_identity *out);          /* BT_IDENTITY_SIZE bytes */

/* Keys of the phones paired with the stock firmware, from its own store (/data/bt_config.conf in NOR, read only):
   a paired phone meets the same keys whichever firmware runs. bsp/bt_bonds.c. */
struct bt_bond
{
    uint8_t address[6], address_type;   /* the phone's identity address */
    uint8_t irk[16];                    /* zero: the phone always uses `address` */
    uint8_t ltk[16];                    /* this, the two below and the IRK in HCI order */
    uint8_t rand[8], ediv[2];           /* zero for LE Secure Connections */
};
#define BT_BONDS 8
int bt_bonds(struct bt_bond *out);                                      /* how many of BT_BONDS */
int bt_bonds_parse(const uint8_t *file, size_t size, struct bt_bond *out);

/* Analog settings that the stock AP makes at its start, ours in analog.c. bt.c only looks at them. */
enum { BT_TRIMS = 8 };
struct bt_trim { uint16_t address, mask, stock; };     /* mask 0: another value on each chip */
extern const struct bt_trim bt_trims[BT_TRIMS];

/* For the log after a start that failed, and for bench checks. */
struct bt_status
{
    uint8_t stage;                      /* enum bt_stage in bt.c: the last step begun */
    uint8_t unanswered, refused;        /* vendor commands */
    uint8_t unmapped;                   /* ranges the boot code's memory map does not cover as needed */
    uint32_t program_date;              /* 0x260401 = 2026-04-01 */
    uint32_t received, sent, spurious;   /* spurious counts rejected receive descriptors */
    uint32_t pmu;                       /* its registers 1 and 0: 0x065018f0 */
    uint16_t fuse;                      /* word 0x32: bias of the output stage in bits 0-4, 0x20 = was measured; 0 = two readings differed */
    uint16_t trims[BT_TRIMS];           /* what was found in bt_trims[] */
    uint16_t vusb[2];                   /* level of the radio's supply VUSB as BOOT2 left it, and when it was switched on; 0 with PMU types 1 and 2 */
    bool vusb_stock;                    /* the latter is the stock's for this chip, and reads back */
    uint8_t vusb_agrees;                /* fuse word 0x19's correction gives the same: 1 yes, 2 no, 0 not read twice the same */
    uint16_t vusb_fuse;                 /* that word */
};
extern volatile struct bt_status bt_status;

/* What the board has to provide; bsp/bt.c has the NuttX versions, tests bring their own. */
void bt_port_delay_us(uint32_t microseconds);       /* may sleep when >= 1000 */
uint32_t bt_port_lock(void);                        /* interrupts off */
void bt_port_unlock(uint32_t state);
void bt_port_interrupt(int irq, void (*handler)(void));     /* attach, priority 0xa0, enable */
bool bt_port_fuse(unsigned word, uint16_t *value);  /* false: two readings differ */
void bt_port_map(uintptr_t start, size_t size, bool device);    /* make sure of it: never cached; device = registers */
void bt_port_copy(uintptr_t to, const void *from, size_t size); /* to another core's memory, past the cache */

#endif
