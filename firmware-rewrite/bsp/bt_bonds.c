/* Keys of the phones that are paired with the stock firmware: see bt.h. The stock's Bluetooth host keeps them in
   /data/bt_config.conf on the littlefs of the NOR partition "data" (docs/hw/bt.md, section 7). Only read here. */
#include "bt.h"

#include <string.h>

enum
{
    ADAPTER = 0x5a,                     /* size word and our own addresses and names come first */
    TAIL = 4,
    RECORD = 0x1bb,                     /* 1.0.4.12; later versions append to the record and keep its beginning */
    FILE_MAX_SIZE = 0x4000
};

static bool filled(const uint8_t *p, size_t size)       /* neither zero nor erased */
{
    uint8_t any = 0, all = 0xff;
    while (size--) { any |= *p; all &= *p++; }
    return any && all != 0xff;
}

int bt_bonds_parse(const uint8_t *file, size_t size, struct bt_bond *out)       /* bth_storage_load 0x10ce1c68 (apc1) */
{
    int count = 0;
    memset(out, 0, BT_BONDS * sizeof *out);
    if (size < ADAPTER + BT_BONDS * RECORD + TAIL || size > FILE_MAX_SIZE) return 0;
    uint32_t stored = file[0] | (uint32_t)file[1] << 8 | (uint32_t)file[2] << 16 | (uint32_t)file[3] << 24;
    size_t record = (stored - ADAPTER - TAIL) / BT_BONDS;
    if (stored > size || stored < ADAPTER + BT_BONDS * RECORD + TAIL || ADAPTER + BT_BONDS * record + TAIL != stored) return 0;
    for (int i = 0; i < BT_BONDS; i++)
    {
        const uint8_t *r = file + ADAPTER + (size_t)i * record;
        if (!filled(r, 6) || r[6] > 3 || !filled(r + 0x150, 16)) continue;      /* none, or classic only */
        memcpy(out[count].address, r, 6);       /* device_find 0x10ce1f70, address type 0x10ce3436 */
        out[count].address_type = r[6] & 1;
        memcpy(out[count].ltk, r + 0x150, 16);  /* bta_sec_le_ltk_reply 0x10ceaad0: key kind 1, sent as it lies */
        memcpy(out[count].rand, r + 0x160, 8);
        memcpy(out[count].ediv, r + 0x168, 2);
        if (filled(r + 0x1a4, 16)) memcpy(out[count].irk, r + 0x1a4, 16);       /* key kind 2 */
        count++;
    }
    return count;
}

/* ---- NuttX side ---------------------------------------------------------------------------------------- */

#ifdef __NuttX__
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include <nuttx/fs/fs.h>
#include <nuttx/fs/ioctl.h>
#include <nuttx/mtd/mtd.h>

#define DATA_FLASH 0x30bb0000u          /* past the cache */
#define DATA_SIZE  0x60000u
#define DATA_PAGE  256u
#define DEVICE "/dev/stock_data"
#define FOLDER "/mnt/stock_data"

static uint32_t erase_size;

static ssize_t flash_read(struct mtd_dev_s *dev, off_t offset, size_t count, uint8_t *buffer)
{
    (void)dev;
    if (offset < 0 || (size_t)offset > DATA_SIZE || count > DATA_SIZE - (size_t)offset) return -EINVAL;
    memcpy(buffer, (const void *)(uintptr_t)(DATA_FLASH + (uint32_t)offset), count);
    return (ssize_t)count;
}

static ssize_t flash_bread(struct mtd_dev_s *dev, off_t page, size_t count, uint8_t *buffer)
{
    ssize_t result = flash_read(dev, page * (off_t)DATA_PAGE, count * DATA_PAGE, buffer);
    return result < 0 ? result : (ssize_t)count;
}

static ssize_t flash_bwrite(struct mtd_dev_s *dev, off_t page, size_t count, const uint8_t *buffer)
{
    (void)dev; (void)page; (void)count; (void)buffer;
    return -EROFS;
}

static int flash_erase(struct mtd_dev_s *dev, off_t block, size_t count)
{
    (void)dev; (void)block; (void)count;
    return -EROFS;
}

static int flash_ioctl(struct mtd_dev_s *dev, int cmd, unsigned long arg)
{
    struct mtd_geometry_s *geometry = (struct mtd_geometry_s *)arg;
    (void)dev;
    if (cmd != MTDIOC_GEOMETRY) return -ENOTTY;
    memset(geometry, 0, sizeof *geometry);
    geometry->blocksize = DATA_PAGE;
    geometry->erasesize = erase_size;
    geometry->neraseblocks = DATA_SIZE / erase_size;
    return 0;
}

static bool find_file_system(void)      /* its first two blocks begin with the same words; one may be half erased */
{
    for (uint32_t size = 0x1000; size <= 0x10000; size *= 2)
        for (uint32_t block = 0; block < 2; block++)
        {
            const uint8_t *p = (const uint8_t *)(uintptr_t)(DATA_FLASH + block * size);
            uint32_t stored;
            memcpy(&stored, p + 0x18, 4);
            if (!memcmp(p + 8, "littlefs", 8) && stored == size) { erase_size = size; return true; }
        }
    return false;
}

int bt_bonds(struct bt_bond *out)
{
    static struct mtd_dev_s device = {.erase = flash_erase, .bread = flash_bread, .bwrite = flash_bwrite, .read = flash_read,
                                      .ioctl = flash_ioctl, .name = "stock_data"};
    int count = 0, result;
    memset(out, 0, BT_BONDS * sizeof *out);
    if (!find_file_system()) return -ENOENT;
    result = register_mtddriver(DEVICE, &device, 0444, NULL);
    if (result < 0 && result != -EEXIST) return result;
    if (mount(DEVICE, FOLDER, "littlefs", 0, "ro") < 0) return -errno;  /* "ro" never formats: docs/hw/storage.md */
    int file = open(FOLDER "/bt_config.conf", O_RDONLY);
    uint8_t *data = file < 0 ? NULL : malloc(FILE_MAX_SIZE);
    if (data)
    {
        size_t size = 0;
        ssize_t part;
        while (size < FILE_MAX_SIZE && (part = read(file, data + size, FILE_MAX_SIZE - size)) > 0) size += (size_t)part;
        count = bt_bonds_parse(data, size, out);
        explicit_bzero(data, FILE_MAX_SIZE);
        free(data);
    }
    if (file >= 0) close(file);
    umount(FOLDER);
    return count;
}
#endif
