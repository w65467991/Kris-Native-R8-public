/*
 * The update receiver. The messages and their order are stock's (OtaTransferRnLinkMsgProcessor, docs/hw/storage.md section 6).
 */
#include "ota_receive.h"
#include "boot.h"
#include "ota_json.h"
#include "ota_stage.h"
#include "storage.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef STORAGE_HOST
uint32_t port_ms(void);
static inline void queue_lock(void) { }
static inline void queue_unlock(void) { }
static inline void queue_wake(void) { }
#else
#  include <nuttx/clock.h>
#  include <nuttx/kthread.h>
#  include <nuttx/mutex.h>
#  include <nuttx/semaphore.h>
#  include <syslog.h>

static mutex_t g_lock = NXMUTEX_INITIALIZER;
static sem_t g_wake = SEM_INITIALIZER(0);

static inline uint32_t port_ms(void) { return (uint32_t)TICK2MSEC(clock_systime_ticks()); }
static inline void queue_lock(void) { nxmutex_lock(&g_lock); }
static inline void queue_unlock(void) { nxmutex_unlock(&g_lock); }
static inline void queue_wake(void) { nxsem_post(&g_wake); }
#endif

enum kind
{
  K_VERSION = 1, K_BATTERY, K_SPACE, K_START,                    /* the phone asks */
  K_OTA_VERSION, K_LIST, K_SLICE,                                /* we ask, the answer has the same number */
  K_PROGRESS, K_INSTALLING, K_FAILED,                            /* we tell */
  K_IDLE                                                         /* the phone asks */
};

enum { E_STORAGE = 2, E_VERSION = 4, E_LIST = 5, E_NO_ANSWER = 8 };     /* stock's numbers for kind 10 */

#define ANSWER_MS   20000u               /* stock waits so long for an answer, */
#define REPEATS     3                    /* and asks again so often */
#define RESTART_MS  5000u                /* from kind 9 to the reset, so that the message gets out */
#define TELL_MS     5000u                /* the app gives up after 60 s of silence */
#define QUEUE_LIMIT 160000u              /* a slice, a list and some questions */

struct message
{
  struct message *next;
  size_t size;
  uint8_t data[];
};

static const struct ota_receive_port *g_port;

static struct                            /* shared with the link thread */
{
  struct message *first, *last;
  size_t bytes;
  bool lost;
} g_queue;

static struct
{
  enum ota_receive_phase phase;
  bool open;                             /* ota_stage has a run */
  bool kept;                             /* see ota_receive_kept() */
  enum kind waiting;                     /* for which answer; 0 = none */
  int repeats, percent;
  uint32_t asked_ms, told_ms, restart_ms;
  char version[48];                      /* of the package, as the phone wrote it */
  uint32_t mode;
  struct ota_stage_request slice;
  char slice_name[64];
} g;

/* ---------------------------------------------------------------------------------------- envelope --- */

/* 08 01, 10 <kind>, 1a <length> <JSON>, 22 <length> <bytes>: protobuf. Empty fields are left out. */
static int tell(enum kind kind, const char *json)
{
  uint8_t message[768] = { 0x08, 1, 0x10, (uint8_t)kind };
  size_t used = 4, size = strlen(json);
  if (size > sizeof(message) - 8)
    return -EMSGSIZE;
  if (size)
    {
      message[used++] = 0x1a;
      if (size > 127)
        message[used++] = (uint8_t)(size | 0x80);
      message[used++] = (uint8_t)(size > 127 ? size >> 7 : size);
      memcpy(message + used, json, size);
      used += size;
    }

  g.told_ms = port_ms();
  return g_port->send(message, used);
}

static bool take_varint(const uint8_t **at, const uint8_t *end, uint32_t *value)
{
  uint64_t sum = 0;
  for (int shift = 0; *at < end && shift < 35; shift += 7)
    {
      uint8_t byte = *(*at)++;
      sum |= (uint64_t)(byte & 0x7f) << shift;
      if (!(byte & 0x80))
        {
          *value = (uint32_t)sum;
          return sum <= UINT32_MAX;
        }
    }

  return false;
}

struct envelope { uint32_t kind; struct text json; const uint8_t *data; uint32_t size; };

static bool open_envelope(const uint8_t *at, size_t size, struct envelope *out)
{
  const uint8_t *end = at + size;
  memset(out, 0, sizeof(*out));
  while (at < end)
    {
      uint32_t key, value;
      if (!take_varint(&at, end, &key) || !take_varint(&at, end, &value))
        return false;
      if ((key & 7) == 0)
        {
          if (key >> 3 == 2)
            out->kind = value;
          continue;
        }

      if ((key & 7) != 2 || value > (size_t)(end - at))
        return false;
      if (key >> 3 == 3)
        out->json = (struct text){ (const char *)at, (const char *)at, (const char *)at + value };
      else if (key >> 3 == 4)
        {
          out->data = at;
          out->size = value;
        }

      at += value;
    }

  return out->kind != 0;
}

/* Moves to a member of the object the text is, or returns false. */
static bool member(struct text json, const char *name, struct text *value)
{
  char key[32];
  if (!json.start || !take(&json, '{') || peek(&json) == '}')
    return false;
  do
    {
      if (!take_string(&json, key, sizeof(key)) || !take(&json, ':'))
        return false;
      if (!strcmp(key, name))
        {
          *value = json;
          return true;
        }

      if (!skip_value(&json, 0))
        return false;
    }
  while (take(&json, ','));
  return false;
}

static bool number(struct text json, const char *name, uint32_t *value)
{
  struct text at;
  return member(json, name, &at) && take_number(&at, value);
}

static bool string(struct text json, const char *name, char *value, size_t size)
{
  struct text at;
  return member(json, name, &at) && take_string(&at, value, size);
}

static void plain(char *to, size_t size, const char *from)
{
  size_t used = 0;
  for (; *from && used + 1 < size; from++)
    if ((unsigned char)*from >= 0x20 && *from != '"' && *from != '\\')
      to[used++] = *from;
  to[used] = 0;
}

/* --------------------------------------------------------------------------------------------- run --- */

/* Never falls: a file that has to come again keeps the number where it was, as in stock. */
static int percent(void)
{
  uint32_t received, total;
  ota_stage_progress(&received, &total);
  int part = g.phase == OTA_RECEIVE_CHECKING ? 99 : total ? (int)((uint64_t)received * 100 / total) : 0;
  if (part > g.percent)
    g.percent = part < 99 ? part : 99;
  return g.percent;
}

static void show(enum ota_receive_phase phase, const char *text)
{
  g.phase = phase;
  if (g_port->show)
    g_port->show(phase, phase == OTA_RECEIVE_RESTART ? 100 : percent(), text);
}

static void tell_progress(int value)
{
  char json[32];
  snprintf(json, sizeof(json), "{\"Progress\":%d}", value);
  tell(K_PROGRESS, json);
}

/* Called by ota_stage while it reads and writes. */
static void working(void)
{
  if (g_port->alive)
    g_port->alive();
  if (g.phase >= OTA_RECEIVE_PREPARING && g.phase <= OTA_RECEIVE_CHECKING && port_ms() - g.told_ms >= TELL_MS)
    tell_progress(percent());
}

static void end_run(const char *why)
{
  char text[64];
  plain(text, sizeof(text), why);
  if (g.open)
    ota_stage_clear();
  g.open = false;
  g.waiting = 0;
  show(OTA_RECEIVE_FAILED, text);
}

static void fail(int code, const char *why)
{
  char json[128], text[64];
  plain(text, sizeof(text), why);
  snprintf(json, sizeof(json), "{\"errcode\":%d,\"Reason\":\"%s\"}", code, text);
  tell(K_FAILED, json);
#ifndef STORAGE_HOST
  syslog(LOG_ERR, "update failed: %s (%d)\n", text, code);
#endif
  end_run(text);
}

/* The package is complete, but the recovery must not rewrite the firmware on an empty battery. It stays in the folder, and when the phone sends the
 * same one again ota_stage asks for nothing. Our app shows of kind 10 what stands in `errcode`, number or text, and nothing else. */
static void keep_for_later(int battery)
{
  char json[256];
  snprintf(json, sizeof(json),
           "{\"errcode\":\"%d，%s %d%%，固件已收好。充电后再刷一次，不用重传\",\"Reason\":\"battery: %s, package kept\"}",
           E_STORAGE, battery < 0 ? "读不到电量，要有" : "电量不到", OTA_STAGE_MIN_BATTERY, battery < 0 ? "unknown" : "too low");
  tell(K_FAILED, json);
#ifndef STORAGE_HOST
  syslog(LOG_WARNING, "update: battery %d %%, the package is complete and stays\n", battery);
#endif
  g.kept = true;
  g.waiting = 0;
  show(OTA_RECEIVE_FAILED, "battery too low, package kept");
}

bool ota_receive_kept(void) { return g.kept; }

static void ask(enum kind kind)
{
  char json[160] = "";
  if (kind == K_LIST)
    snprintf(json, sizeof(json), "{\"OtaVersion\":\"%s\"}", g.version);
  else if (kind == K_SLICE)
    snprintf(json, sizeof(json), "{\"Name\":\"%s\",\"Start\":%u,\"Size\":%u}", g.slice_name, (unsigned)g.slice.start,
             (unsigned)g.slice.size);
  if (g.waiting != kind)
    g.repeats = 0;
  g.waiting = kind;
  g.asked_ms = port_ms();
  tell(kind, json);
}

static void next_slice(void)
{
  int result = ota_stage_next(&g.slice);
  if (result < 0)
    {
      fail(E_STORAGE, ota_stage_problem());
      return;
    }

  if (result > 0)
    {
      plain(g.slice_name, sizeof(g.slice_name), g.slice.name);
      g.waiting = 0;                     /* a new question, with its own repeats */
      ask(K_SLICE);
      return;
    }

  g.waiting = 0;
  show(OTA_RECEIVE_CHECKING, "");
  result = ota_stage_finish(g_port->wall_ms ? g_port->wall_ms() : 0);
  g.open = false;                        /* finish closes the run either way */
  if (result)
    {
      fail(E_STORAGE, ota_stage_problem());
      return;
    }

  int battery = g_port->battery_percent();
  if (ota_stage_ready(battery) == -EAGAIN)          /* before the app hears that the installation begins */
    {
      keep_for_later(battery);
      return;
    }

  show(OTA_RECEIVE_RESTART, "");
  tell_progress(100);
  tell(K_INSTALLING, "");
  g.restart_ms = port_ms();
}

static void on_start(struct text json)
{
  const char *why = NULL;
  g.mode = 0;
  number(json, "Mode", &g.mode);
  if (g.phase == OTA_RECEIVE_RESTART)
    why = "restarting to install";
  else if (g.mode < 1 || g.mode > 3)     /* 4 only shows a hint in stock */
    why = "mode not supported";
  else if (ota_stage_ready(g_port->battery_percent()))
    why = ota_stage_problem();
  else if (!boot_may(BOOT_ALLOW_RECOVERY) || !g_port->reset)
    why = "this build cannot start the installer";
  else if (g_port->idle && !g_port->idle())
    why = "recording or in a call";
  if (why)
    {
      char answer[128], text[64];
      plain(text, sizeof(text), why);
      snprintf(answer, sizeof(answer), "{\"Result\":false,\"Reason\":\"%s\"}", text);
      tell(K_START, answer);
      if (g.phase != OTA_RECEIVE_RESTART && !g.open)
        show(OTA_RECEIVE_FAILED, text);
      return;
    }

  if (g.open)                            /* the phone begins again */
    ota_stage_clear();
  g.open = false;
  g.waiting = 0;
  g.percent = 0;
  g.kept = false;
  show(OTA_RECEIVE_PREPARING, "");
  tell(K_START, "{\"Result\":true}");
  ask(K_OTA_VERSION);
}

static void on_list(struct text json)
{
  struct ota_stage_env env =
  {
    .battery_percent = g_port->battery_percent(),
    .language = g_port->language,
    .os_version = g_port->os_version,
    .ota_version = g.version,
    .ota_mode = (int)g.mode,
    .now_ms = g_port->wall_ms ? g_port->wall_ms() : 0,
    .without_backup = g_port->without_backup || boot_stuck(),     /* a broken backup is the likeliest reason for being stuck */
  };

  g.waiting = 0;
  int result = ota_stage_begin(json.start ? json.start : "", (size_t)(json.end - json.start), &env);
  if (result)
    {
      fail(result == -EINVAL || result == -ENOTSUP ? E_LIST : E_STORAGE, ota_stage_problem());
      return;
    }

  g.open = true;
  char first[128], backup[64];
  plain(backup, sizeof(backup), ota_stage_backup());
#ifndef STORAGE_HOST
  syslog(LOG_INFO, "update: backup in nand_ota: %s\n", backup);
#endif
  snprintf(first, sizeof(first), "{\"Progress\":%d,\"Backup\":\"%s\"}", percent(), backup);
  tell(K_PROGRESS, first);
  show(OTA_RECEIVE_FILES, "");
  next_slice();
}

static void on_slice(const struct envelope *message)
{
  char name[64];
  uint32_t start, size;

  /* Whatever is not the slice asked for is late or broken; the repeat brings the right one. */
  if (!string(message->json, "Name", name, sizeof(name)) || strcmp(name, g.slice_name) ||
      !number(message->json, "Start", &start) || start != g.slice.start ||
      !number(message->json, "Size", &size) || size != g.slice.size || message->size != size)
    return;

  int result = ota_stage_data(name, start, message->data, size);
  if (result == -ESTALE)
    return;
  if (result)
    {
      g.open = false;                    /* the stager has dropped the run and emptied the folder */
      fail(E_STORAGE, ota_stage_problem());
      return;
    }

  tell_progress(percent());
  show(OTA_RECEIVE_FILES, "");
  next_slice();
}

static void on_version(void)
{
  char json[320];
  uint32_t state = storage_validation_state();
  if (boot_stuck())
    {
      /* The app sends nothing while the state is another than idle or not confirmed, and takes an update for done only when it is
       * confirmed. Neither would be true here, so both fields are missing: it goes on, and never calls this image a success. */
      snprintf(json, sizeof(json),
               "{\"OsVersion\":\"%s\",\"OtaValidationStateCode\":%u,\"Reason\":\"no way back to the old firmware, waiting for an update\","
               "\"PackageInfoVersions\":[1],\"PackageTypes\":[\"files\"]}",
               g_port->os_version, state ? (unsigned)state : 0xffffffffu);
      tell(K_VERSION, json);
      return;
    }

  const char *name = !state ? "idle" : state == STORAGE_VALIDATION_PENDING ? "pending" :
                     state == 0x52424b21 ? "rollback" : state == 0x41444f50 ? "adopting" : "unknown";
  snprintf(json, sizeof(json),
           "{\"OsVersion\":\"%s\",\"OtaValidationStateCode\":%u,\"OtaValidationState\":\"%s\",\"OtaValidationConfirmed\":%s,"
           "\"PackageInfoVersions\":[1],\"PackageTypes\":[\"files\"]}",
           g_port->os_version, state ? (unsigned)state : 0xffffffffu, name, (BOOT_TRIAL || state) ? "false" : "true");
  tell(K_VERSION, json);
}

static void on_battery(void)
{
  char json[48] = "{\"Reason\":\"battery level unknown\"}";
  int level = g_port->battery_percent();
  if (level >= 0)
    snprintf(json, sizeof(json), "{\"BatteryLevel\":%d}", level);
  tell(K_BATTERY, json);
}

static void handle(const uint8_t *data, size_t size)
{
  struct envelope message;
  uint32_t bytes = UINT32_MAX;
  if (!open_envelope(data, size, &message))
    return;
  switch (message.kind)
    {
      case K_VERSION:
        on_version();
        break;

      case K_BATTERY:
        on_battery();
        break;

      case K_SPACE:
        number(message.json, "OtaSize", &bytes);
        tell(K_SPACE, ota_stage_room(bytes) ? "{\"Result\":true}" : "{\"Result\":false}");
        break;

      case K_IDLE:
        tell(K_IDLE, (!g_port->idle || g_port->idle()) && (g.phase == OTA_RECEIVE_IDLE || g.phase == OTA_RECEIVE_FAILED)
             ? "{\"Result\":true}" : "{\"Result\":false}");
        break;

      case K_START:
        on_start(message.json);
        break;

      case K_OTA_VERSION:
        if (g.waiting != K_OTA_VERSION)
          break;
        if (string(message.json, "OtaVersion", g.version, sizeof(g.version)) && g.version[0])
          {
            char text[sizeof(g.version)];
            plain(text, sizeof(text), g.version);
            memcpy(g.version, text, sizeof(text));
            ask(K_LIST);
          }
        else
          fail(E_VERSION, "no package version");
        break;

      case K_LIST:
        if (g.waiting == K_LIST)
          on_list(message.json);
        break;

      case K_SLICE:
        if (g.waiting == K_SLICE)
          on_slice(&message);
        break;

      default:
        break;
    }
}

/* ------------------------------------------------------------------------------------- queue, thread --- */

void ota_receive_message(const uint8_t *payload, size_t size)
{
  struct message *message = g_port && size ? malloc(sizeof(*message) + size) : NULL;
  if (!message)
    return;
  message->next = NULL;
  message->size = size;
  memcpy(message->data, payload, size);

  queue_lock();
  bool room = g_queue.bytes + size <= QUEUE_LIMIT;
  if (room)
    {
      if (g_queue.last)
        g_queue.last->next = message;
      else
        g_queue.first = message;
      g_queue.last = message;
      g_queue.bytes += size;
    }

  queue_unlock();
  if (room)
    queue_wake();
  else
    free(message);
}

static struct message *take_all(bool *lost, bool set_lost)
{
  queue_lock();
  struct message *first = g_queue.first;
  g_queue.first = g_queue.last = NULL;
  g_queue.bytes = 0;
  if (lost)
    *lost = g_queue.lost;
  g_queue.lost = set_lost;
  queue_unlock();
  return first;
}

void ota_receive_reset(void)
{
  struct message *message = take_all(NULL, true);
  while (message)
    {
      struct message *next = message->next;
      free(message);
      message = next;
    }

  queue_wake();
}

uint32_t ota_receive_step(void)
{
  bool lost;
  struct message *message = take_all(&lost, false);
  if (lost && g.phase >= OTA_RECEIVE_PREPARING && g.phase <= OTA_RECEIVE_FILES)
    end_run("the phone is gone");
  while (message)
    {
      struct message *next = message->next;
      handle(message->data, message->size);
      free(message);
      message = next;
    }

  uint32_t now = port_ms();
  if (g.phase == OTA_RECEIVE_RESTART)
    {
      if (now - g.restart_ms < RESTART_MS)
        return RESTART_MS - (now - g.restart_ms);
      int battery = g_port->battery_percent();
      if (ota_stage_enter_recovery(battery, g_port->reset) == -EAGAIN)
        keep_for_later(battery);
      else
        fail(E_STORAGE, ota_stage_problem());       /* only a refusal comes back */
    }

  if (!g.waiting)
    return UINT32_MAX;
  if (now - g.asked_ms >= ANSWER_MS)
    {
      if (g.repeats++ == REPEATS)
        {
          fail(E_NO_ANSWER, "no answer from the phone");
          return UINT32_MAX;
        }

      ask(g.waiting);
    }

  now = port_ms();
  return now - g.asked_ms < ANSWER_MS ? ANSWER_MS - (now - g.asked_ms) : 0;
}

#ifndef STORAGE_HOST
static int receive_thread(int argc, char **argv)
{
  for (;;)
    {
      uint32_t wait = ota_receive_step();
      if (wait == UINT32_MAX)
        nxsem_wait_uninterruptible(&g_wake);
      else
        nxsem_tickwait_uninterruptible(&g_wake, MSEC2TICK(wait) + 1);
    }

  return 0;
}
#endif

int ota_receive_start(const struct ota_receive_port *port)
{
  if (!port->send || !port->battery_percent || !port->os_version)
    return -EINVAL;
  memset(&g, 0, sizeof(g));
  g_port = port;
  ota_stage_set_alive(working);
#ifdef STORAGE_HOST
  return 0;
#else
  /* Below the threads that feed the watchdog (100): a check of 14 MB computes for seconds without waiting for anything. */
  int pid = kthread_create("ota", 80, 12288, receive_thread, NULL);
  return pid < 0 ? pid : 0;
#endif
}
