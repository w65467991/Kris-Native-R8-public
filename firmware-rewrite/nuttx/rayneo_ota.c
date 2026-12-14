/* Update over RNLink, business 9: the conversation with the phone, AP image only (Mode 2), for the emulator.
   Frames and registration are rayneo_link.c's. The image goes to a fixed place in PSRAM; bsp/ota_stage.h will take
   the place of `stage` and check_image(). */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <crypto/md5.h>

#include "best1700_io.h"
#include "boot.h"
#include "rayneo_link.h"
#include "rayneo_ota.h"
#include "rayneo_release.h"
#include "storage.h"

enum { SLICE = 51200, LIMIT = 9600000 };        /* the stock asks for 51,200 bytes at a time as well */

struct stage_record {
    volatile uint32_t ready;
    uint32_t bytes;
    uint8_t spare[8];
    uint8_t image[];
};

static struct stage_record *const stage = (struct stage_record *)0x19000000;
static const char *const image_name = "nuttx_ap.bin";
static struct {
    uint8_t step;
    unsigned offered;
    unsigned expected;
    unsigned received;
    char digest[33];
} session;

static void send_ota(uint8_t kind, const char *json)
{
    uint8_t msg[230] = {8, 1, 0x10, kind, 0x1a};
    size_t size = strlen(json);
    if (size > sizeof(msg) - 9) return;
    size_t start = 5;
    if (size >= 128) msg[start++] = (size & 127) | 128;
    msg[start++] = size >= 128 ? size >> 7 : size;
    memcpy(msg + start, json, size);
    msg[start + size] = 0x22;
    msg[start + size + 1] = 0;
    rayneo_link_send(RAYNEO_OTA_BUSINESS, msg, start + size + 2);
}

static bool number(const char *json, const char *key, unsigned *value)
{
    const char *at = strstr(json, key);
    if (!at) return false;
    at += strlen(key);
    if (*at < '0' || *at > '9') return false;
    char *end;
    unsigned long n = strtoul(at, &end, 10);
    if (n > LIMIT || (*end != ',' && *end != '}' && *end != ']')) return false;
    *value = n;
    return true;
}

static bool digest_field(const char *json)
{
    const char *md5 = strstr(json, "\"Md5\":\"");
    if (!md5) return false;
    md5 += sizeof("\"Md5\":\"") - 1;
    if (strspn(md5, "0123456789abcdef") != 32 || md5[32] != '"') return false;
    memcpy(session.digest, md5, 32);
    session.digest[32] = 0;
    return true;
}

static bool unroll(const uint8_t **data, size_t *left, unsigned *result)
{
    *result = 0;
    for (unsigned i = 0; i < 3 && *left; ++i) {
        uint8_t byte = *(*data)++;
        --*left;
        *result |= (byte & 127u) << (7 * i);
        if (!(byte & 128)) return true;
    }
    return false;
}

static void request_slice(void)
{
    unsigned wanted = session.expected - session.received;
    if (wanted > SLICE) wanted = SLICE;
    char json[96];
    snprintf(json, sizeof(json), "{\"Name\":\"%s\",\"Start\":%u,\"Size\":%u}",
             image_name, session.received, wanted);
    send_ota(7, json);
}

static void check_image(void)
{
    MD5_CTX md5;
    uint8_t raw[16];
    char hex[33];
    md5init(&md5);
    md5update(&md5, stage->image, session.received);
    md5final(raw, &md5);
    for (unsigned i = 0; i < sizeof(raw); ++i) snprintf(hex + i * 2, 3, "%02x", raw[i]);
    if (memcmp(hex, session.digest, sizeof(hex))) {
        send_ota(10, "{\"Result\":false,\"Reason\":\"digest\"}");
        session.step = 0;
        return;
    }
    stage->bytes = session.received;
    __asm volatile ("dmb sy" ::: "memory");
    stage->ready = 0x4f544131;
    session.step = 0;
    best1700_uart_write("LAB-OTA: BLE image staged, MD5 verified\r\n");
    send_ota(8, "{\"Progress\":100}");
    send_ota(9, "{}");
}

void rayneo_ota_receive(const uint8_t *data, size_t left)
{
    if (left < 6 || memcmp(data, "\x08\x01\x10", 3) || data[4] != 0x1a) return;
    uint8_t kind = data[3];
    data += 5;
    left -= 5;
    static char json[8192];             /* a package list; one thread only */
    unsigned count;
    if (!unroll(&data, &left, &count) || count >= sizeof(json) || count > left) return;
    memcpy(json, data, count);
    json[count] = 0;
    data += count;
    left -= count;
    unsigned bytes = 0;
    if (left > 0) {
        if (*data++ != 0x22) return;
        --left;
        if (!unroll(&data, &left, &bytes) || bytes != left) return;
    }

    switch (kind) {
    case 1: {
        bool confirmed = false;
#if !BOOT_TRIAL && defined(BSP_STORAGE)
        confirmed = storage_validation_state() == 0;
#endif
        char reply[128];
        snprintf(reply, sizeof(reply), "{\"OsVersion\":\"RayNeo Lab AP\",\"OtaValidationConfirmed\":%s,"
                 "\"PackageTypes\":[\"files\"],\"PackageInfoVersions\":[1]}", confirmed ? "true" : "false");
        send_ota(1, reply);
        break;
    }
    case 2:
        send_ota(2, "{\"BatteryLevel\":86}"); // virtual battery fixture
        break;
    case 3:
        session.offered = 0;
        if (number(json, "\"OtaSize\":", &count) && count >= 128) session.offered = count;
        send_ota(3, session.offered ? "{\"Result\":true}" : "{\"Result\":false}");
        break;
    case 11:
        send_ota(11, session.step == 0 ? "{\"Result\":true}" : "{\"Result\":false}");
        break;
    case 4:
        if (session.step != 0 || !session.offered || strcmp(json, "{\"Mode\":2}")) break;
        stage->ready = 0;
        session.received = 0;
        session.step = 5;
        send_ota(4, "{\"Result\":true}");
        send_ota(5, "{}");
        break;
    case 5:
        if (session.step != 5 || !strstr(json, "\"OtaVersion\":\"")) break;
        session.step = 6;
        send_ota(6, "{}");
        break;
    case 6:
        if (session.step != 6 || json[0] != '[' || !strstr(json, "\"Name\":\"nuttx_ap.bin\"") ||
            !number(json, "\"Size\":", &session.expected) || session.expected != session.offered ||
            !strstr(json, "\"BurnMode\":1,") || strstr(json, "},{") || !digest_field(json)) break;
        session.step = 7;
        request_slice();
        break;
    case 7: {
        unsigned offset, reported;
        if (session.step != 7 || !strstr(json, "\"Name\":\"nuttx_ap.bin\"") ||
            !number(json, "\"Start\":", &offset) || offset != session.received ||
            !number(json, "\"Size\":", &reported) || reported != bytes || !bytes ||
            bytes > SLICE || bytes > session.expected - session.received) break;
        memcpy(stage->image + session.received, data, bytes);
        session.received += bytes;
        if (session.received == session.expected) check_image();
        else request_slice();
        break;
    }
    }
}

void rayneo_ota_reset(void)
{
    memset(&session, 0, sizeof(session));
}
