/* Independent AP recovery for the Renode BEST1700 model. Not a device image. */
#include <stdbool.h>
#include <stdint.h>

#define REG(base, offset) (*(volatile uint32_t *)((uintptr_t)(base) + (offset)))

enum {
    UART = 0x4000b000,
    FLASH_CONTROLLER = 0x40190000,
    NOR = 0x30000000,
    AP_OFFSET = 0x190000,
    AP_LIMIT = 9600000,
    SOURCE = 0x19000000,
    PAGE = 512,
    SECTOR = 8192,
    STAGE_MAGIC = 0x52415031,
};

struct stage {
    uint32_t magic;
    uint32_t bytes;
    uint32_t crc;
    uint32_t reserved;
    uint8_t image[];
};

static void uart(const char *s)
{
    while (*s) {
        while (REG(UART, 0x18) & 32) { }
        REG(UART, 0) = (uint8_t)*s++;
    }
}

static uint32_t crc32(const uint8_t *data, uint32_t bytes)
{
    static const uint32_t table[16] = {
        0, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4,
        0x4db26158, 0x5005713c, 0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c,
        0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c,
    };
    uint32_t crc = ~0u;
    for (uint32_t i = 0; i < bytes; ++i) {
        crc ^= data[i];
        crc = (crc >> 4) ^ table[crc & 15];
        crc = (crc >> 4) ^ table[crc & 15];
    }
    return ~crc;
}

static void program(uint32_t offset, const uint8_t *data, uint32_t size)
{
    REG(FLASH_CONTROLLER, 4) = size << 12;
    REG(FLASH_CONTROLLER, 0) = 0x06;
    REG(FLASH_CONTROLLER, 0) = (offset << 8) | 0x02;
    uint32_t i = 0;
    for (; i + 4 <= size; i += 4) {
        uint32_t word = (uint32_t)data[i] | ((uint32_t)data[i + 1] << 8) |
                        ((uint32_t)data[i + 2] << 16) | ((uint32_t)data[i + 3] << 24);
        REG(FLASH_CONTROLLER, 8) = word;
    }
    for (; i < size; ++i) {
        *(volatile uint8_t *)(FLASH_CONTROLLER + 8) = data[i];
    }
}

static bool install(const struct stage *pending)
{
    if (pending->magic != STAGE_MAGIC || pending->bytes < 128 || pending->bytes > AP_LIMIT ||
        crc32(pending->image, pending->bytes) != pending->crc) {
        uart("LAB-RECOVERY: invalid stage\r\n");
        return false;
    }
    /* Use the board model's interleaved mode. Commit the boot word last. */
    REG(FLASH_CONTROLLER, 0x204) = 1u << 19;
    REG(FLASH_CONTROLLER, 0x1c) = 2;
    for (uint32_t i = 0; i < pending->bytes; i += SECTOR) {
        REG(FLASH_CONTROLLER, 0) = 0x06;
        REG(FLASH_CONTROLLER, 0) = ((AP_OFFSET + i) << 8) | 0x20;
    }
    for (uint32_t i = 0; i < pending->bytes;) {
        uint32_t size = pending->bytes - i;
        if (size > PAGE) size = PAGE;
        uint32_t first = i == 0 ? 4 : 0;
        program(AP_OFFSET + i + first, pending->image + i + first, size - first);
        i += size;
    }
    const volatile uint8_t *installed = (const volatile uint8_t *)(NOR + AP_OFFSET);
    for (uint32_t i = 4; i < pending->bytes; ++i) {
        if (installed[i] != pending->image[i]) {
            uart("LAB-RECOVERY: readback mismatch\r\n");
            return false;
        }
    }
    static const uint8_t boot_word[] = {0x1c, 0xec, 0x57, 0xbe};
    program(AP_OFFSET, boot_word, sizeof(boot_word));
    return REG(NOR, AP_OFFSET) == 0xbe57ec1c;
}

__attribute__((section(".text.entry"), noreturn)) void recovery_main(void)
{
    REG(UART, 0x2c) = 3u << 5;
    REG(UART, 0x30) = 0x101;
    uart("LAB-RECOVERY: ROM handoff\r\n");
    if (install((const struct stage *)SOURCE)) uart("LAB-RECOVERY: commit complete\r\n");
    for (;;) { __asm volatile ("wfi"); }
}
