#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <esp_attr.h>
#include <esp_system.h>
#include <time.h>

// resetlog.h — persistent reset history. esp_reset_reason() only ever reports the LAST
// reset, so a boot loop that has settled by the time anyone looks leaves nothing behind
// except "Power-On" or "Software". Every boot appends one entry to a small ring in NVS:
// the reset reason of this boot (= how the previous boot ended), how long the previous
// boot had been running, and when this boot started. A run of short uptimes with reason
// 9 is a brownout loop; one panic after three days is something else entirely.
//
// The previous uptime comes from RTC slow memory, which keeps its content across every
// reset that leaves the chip powered (software, panic, watchdogs, the brownout
// detector's own reset). resetLogTick() writes the uptime there once a second and the
// next boot reads it back. After a real power loss the memory holds garbage; the
// inverted check word rejects that, and the entry then carries no uptime. A power-on
// entry WITH an uptime means the supply dropped too briefly to clear RTC memory.
//
// Timestamps are UTC epoch seconds from NTP (configTime() in setup()). A boot that
// happens before the clock ever synced gets its time backfilled by resetLogTick() as
// soon as time() is valid, so a later boot still shows when the earlier one started.
// The RTC also carries the last seen epoch: if a reset keeps RTC memory, the new boot
// knows its approximate start time even before NTP answers -- which matters for a boot
// loop that never survives long enough to sync. 0 / null in the JSON means "not known".

static const int RESETLOG_LEN = 20;
static const uint32_t RESETLOG_UNKNOWN = 0xFFFFFFFFu;
// Sanity window for a wall clock: anything outside 2024..2100 is treated as "not
// known" instead of being rendered as a date in 1970 or 2106.
static const uint32_t RESETLOG_EPOCH_MIN = 1704067200u;  // 2024-01-01T00:00:00Z
static const uint32_t RESETLOG_EPOCH_MAX = 4102444800u;  // 2100-01-01T00:00:00Z

struct ResetLogEntry {
  uint32_t boot;        // running boot number, 1 = first boot after the log was cleared
  uint32_t prevUptime;  // seconds the previous boot ran, RESETLOG_UNKNOWN if not known
  uint32_t epoch;       // UTC boot time (NTP or RTC estimate), 0 = not known
  uint8_t reason;       // esp_reset_reason_t of this boot
  uint8_t pad[3];
};

// Layout written by firmware <= 0.0.7 (no epoch field). Converted once by
// resetLogBoot(), so a firmware update does not wipe the history being investigated.
struct ResetLogEntryV1 {
  uint32_t boot;
  uint32_t prevUptime;
  uint8_t reason;
  uint8_t pad[3];
};
struct ResetLogV1 {
  uint32_t boots;
  ResetLogEntryV1 e[RESETLOG_LEN];
};
static_assert(sizeof(ResetLogEntryV1) == 12, "v1 entry layout changed");
static_assert(sizeof(ResetLogV1) == 244, "v1 log layout changed");
static_assert(sizeof(ResetLogEntry) == 16, "reset log entry layout changed");

struct ResetLog {
  uint32_t boots;                 // boots recorded since the log was cleared
  ResetLogEntry e[RESETLOG_LEN];  // boot n sits in slot (n - 1) % RESETLOG_LEN
};

// Written in setup() and by /resetlog/clear, read by the web handlers -- all on the
// loop task, so no lock.
static ResetLog g_resetLog;

RTC_NOINIT_ATTR static uint32_t g_rtcUptime;
RTC_NOINIT_ATTR static uint32_t g_rtcUptimeCheck;  // ~g_rtcUptime while valid
RTC_NOINIT_ATTR static uint32_t g_rtcEpoch;        // UTC at that uptime, 0 before NTP sync
RTC_NOINIT_ATTR static uint32_t g_rtcEpochCheck;   // ~g_rtcEpoch while valid

// Once, early in setup(): before WiFi starts, whose start-up current is a classic
// brownout trigger, so a boot that dies there has already been counted.
inline void resetLogBoot() {
  const bool rtcValid = g_rtcUptimeCheck == ~g_rtcUptime;
  uint32_t prev = rtcValid ? g_rtcUptime : RESETLOG_UNKNOWN;
  // The last tick is at most a second before the reset, so its wall clock is a good
  // estimate for this boot's start. Its own check word keeps first-boot-after-flash
  // garbage out -- with only the range check, half of all random values pass it.
  uint32_t estEpoch = 0;
  if (rtcValid && g_rtcEpochCheck == ~g_rtcEpoch &&
      g_rtcEpoch >= RESETLOG_EPOCH_MIN && g_rtcEpoch <= RESETLOG_EPOCH_MAX)
    estEpoch = g_rtcEpoch + 1;

  Preferences p;
  p.begin("resetlog", false);
  const size_t len = p.getBytesLength("log");
  bool loaded = false;
  if (len == sizeof(g_resetLog)) {
    loaded = p.getBytes("log", &g_resetLog, sizeof(g_resetLog)) ==
             sizeof(g_resetLog);
  } else if (len == sizeof(ResetLogV1)) {
    ResetLogV1 old;
    if (p.getBytes("log", &old, sizeof(old)) == sizeof(old)) {
      memset(&g_resetLog, 0, sizeof(g_resetLog));
      g_resetLog.boots = old.boots;
      for (int i = 0; i < RESETLOG_LEN; i++) {
        g_resetLog.e[i].boot = old.e[i].boot;
        g_resetLog.e[i].prevUptime = old.e[i].prevUptime;
        g_resetLog.e[i].reason = old.e[i].reason;
      }
      loaded = true;
    }
  }
  if (!loaded) memset(&g_resetLog, 0, sizeof(g_resetLog));
  g_resetLog.boots++;
  ResetLogEntry &e = g_resetLog.e[(g_resetLog.boots - 1) % RESETLOG_LEN];
  e.boot = g_resetLog.boots;
  e.prevUptime = prev;
  e.epoch = estEpoch;
  e.reason = (uint8_t)esp_reset_reason();
  p.putBytes("log", &g_resetLog, sizeof(g_resetLog));
  p.end();
  g_rtcUptime = 0;
  g_rtcEpoch = 0;
  g_rtcEpochCheck = ~0u;
  g_rtcUptimeCheck = ~0u;
}

// Once a second from loop(). Uptime first, epoch, check word second: a reset between
// the writes leaves a mismatch, which the next boot reads as "unknown" rather than
// wrong.
inline void resetLogTick() {
  uint32_t up = millis() / 1000;
  // int64_t, not time_t: time_t is 32-bit signed in this core, so casting the 2100
  // bound to it would overflow to a negative and reject every real timestamp.
  const int64_t now = (int64_t)time(nullptr);
  const uint32_t ep = (now >= (int64_t)RESETLOG_EPOCH_MIN &&
                       now <= (int64_t)RESETLOG_EPOCH_MAX)
                          ? (uint32_t)now
                          : 0;
  g_rtcUptime = up;
  g_rtcEpoch = ep;
  g_rtcEpochCheck = ~ep;
  g_rtcUptimeCheck = ~up;
  // First valid clock after boot: stamp the current boot's entry. An estimate from
  // RTC memory is left alone -- it is within a second, and correcting it would cost an
  // extra NVS write on every boot after NTP sync.
  if (ep && g_resetLog.boots) {
    ResetLogEntry &e = g_resetLog.e[(g_resetLog.boots - 1) % RESETLOG_LEN];
    if (e.epoch == 0) {
      e.epoch = ep - up;
      Preferences p;
      p.begin("resetlog", false);
      p.putBytes("log", &g_resetLog, sizeof(g_resetLog));
      p.end();
    }
  }
}

inline void resetLogClear() {
  memset(&g_resetLog, 0, sizeof(g_resetLog));
  Preferences p;
  p.begin("resetlog", false);
  p.remove("log");
  p.end();
}

// Newest first, at most max entries: {boot, reason, prevUptime, epoch}; prevUptime and
// epoch are null when not known.
inline void resetLogToJson(JsonArray arr, uint32_t max) {
  uint32_t n = g_resetLog.boots < (uint32_t)RESETLOG_LEN ? g_resetLog.boots : RESETLOG_LEN;
  if (n > max) n = max;
  for (uint32_t k = 0; k < n; k++) {
    const ResetLogEntry &e = g_resetLog.e[(g_resetLog.boots - 1 - k) % RESETLOG_LEN];
    JsonObject o = arr.add<JsonObject>();
    o["boot"] = e.boot;
    o["reason"] = e.reason;
    if (e.prevUptime == RESETLOG_UNKNOWN) o["prevUptime"] = nullptr;
    else o["prevUptime"] = e.prevUptime;
    if (e.epoch == 0) o["epoch"] = nullptr;
    else o["epoch"] = e.epoch;
  }
}
