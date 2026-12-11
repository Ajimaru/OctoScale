#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <esp_attr.h>
#include <esp_private/esp_clk.h>
#include <esp_sntp.h>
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
// happens before NTP answers can estimate its start from the retained RTC clock,
// including time spent in setup before the first tick. resetLogTick() replaces that
// estimate (or fills in an unknown timestamp) after this boot synchronizes.
// 0 / null in the JSON means "not known".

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

// Updated in setup(), the loop and /resetlog/clear, all on the same task.
static ResetLog g_resetLog;
static bool g_resetLogAwaitingSync;
static bool g_resetLogPending;
static bool g_resetLogNeedsLoad;
static uint32_t g_resetLogLastFailure;
static const uint32_t RESETLOG_RETRY_MS = 30000;

RTC_NOINIT_ATTR static uint32_t g_rtcUptime;
RTC_NOINIT_ATTR static uint32_t g_rtcUptimeCheck;  // ~g_rtcUptime while valid
RTC_NOINIT_ATTR static volatile uint64_t g_rtcEpochTime;  // RTC counter in us at the sample
RTC_NOINIT_ATTR static volatile uint32_t g_rtcEpoch;      // UTC at that sample
RTC_NOINIT_ATTR static volatile uint32_t g_rtcEpochCheck; // ~g_rtcEpoch while valid

inline uint32_t resetLogWallEpoch() {
  // Widen time_t before comparing: the 2100 bound does not fit signed 32-bit time_t.
  const int64_t now = (int64_t)time(nullptr);
  return now >= RESETLOG_EPOCH_MIN && now <= RESETLOG_EPOCH_MAX ? (uint32_t)now : 0;
}

inline void resetLogSaveRtcEpoch(uint32_t ep, uint64_t rtcTime) {
  // Leave the sample invalid if a reset interrupts the writes.
  g_rtcEpochCheck = 0;
  g_rtcEpochTime = rtcTime;
  g_rtcEpoch = ep;
  g_rtcEpochCheck = ~ep;
}

inline bool resetLogLoadHistory(Preferences &p) {
  ResetLog saved = {};
  const size_t len = p.getBytesLength("log");
  if (len == sizeof(saved)) {
    if (p.getBytes("log", &saved, sizeof(saved)) != sizeof(saved)) return false;
  } else if (len == sizeof(ResetLogV1)) {
    ResetLogV1 old;
    if (p.getBytes("log", &old, sizeof(old)) != sizeof(old)) return false;
    saved.boots = old.boots;
    for (int i = 0; i < RESETLOG_LEN; i++) {
      saved.e[i].boot = old.e[i].boot;
      saved.e[i].prevUptime = old.e[i].prevUptime;
      saved.e[i].reason = old.e[i].reason;
    }
  }
  // Before the first successful read, slot zero holds this boot's entry.
  ResetLogEntry current = g_resetLog.e[0];
  current.boot = ++saved.boots;
  saved.e[(current.boot - 1) % RESETLOG_LEN] = current;
  g_resetLog = saved;
  return true;
}

inline void resetLogPersist() {
  Preferences p;
  g_resetLogPending = true;
  if (p.begin("resetlog", false)) {
    // If opening or reading failed on boot, recover the old history before rewriting.
    if (g_resetLogNeedsLoad) g_resetLogNeedsLoad = !resetLogLoadHistory(p);
    if (!g_resetLogNeedsLoad)
      g_resetLogPending = p.putBytes("log", &g_resetLog, sizeof(g_resetLog)) != sizeof(g_resetLog);
    p.end();
  }
  if (g_resetLogPending) g_resetLogLastFailure = millis();
}

// Once, early in setup(): before WiFi starts, whose start-up current is a classic
// brownout trigger, so a boot that dies there has already been counted.
inline void resetLogBoot() {
  const bool rtcValid = g_rtcUptimeCheck == ~g_rtcUptime;
  const uint32_t prev = rtcValid ? g_rtcUptime : RESETLOG_UNKNOWN;
  const uint32_t up = millis() / 1000;
  const uint64_t rtcTime = esp_clk_rtc_time();
  uint64_t ep = resetLogWallEpoch();
  if (ep) {
    // The system clock can survive reset, even if the previous boot synced during
    // setup and never reached its first tick.
    resetLogSaveRtcEpoch((uint32_t)ep, rtcTime);
  } else if (g_rtcEpochCheck == ~g_rtcEpoch &&
             g_rtcEpoch >= RESETLOG_EPOCH_MIN && g_rtcEpoch <= RESETLOG_EPOCH_MAX &&
             g_rtcEpochTime && rtcTime >= g_rtcEpochTime) {
    ep = g_rtcEpoch + (rtcTime - g_rtcEpochTime) / 1000000;
  } else {
    g_rtcEpochCheck = 0;
  }
  const uint32_t estEpoch = ep >= RESETLOG_EPOCH_MIN + up && ep <= RESETLOG_EPOCH_MAX
                                ? (uint32_t)ep - up : 0;
  g_rtcUptime = up;
  g_rtcUptimeCheck = ~up;
  g_resetLogAwaitingSync = true;

  g_resetLog.boots = 1;
  g_resetLog.e[0] = {1, prev, estEpoch, (uint8_t)esp_reset_reason(), {}};
  g_resetLogNeedsLoad = true;
  resetLogPersist();
}

// Once a second from loop().
inline void resetLogTick() {
  const uint32_t up = millis() / 1000;
  const bool synced = g_resetLogAwaitingSync &&
                      sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED;
  const uint32_t ep = resetLogWallEpoch();
  g_rtcUptime = up;
  g_rtcUptimeCheck = ~up;
  bool epochChanged = false;
  if (synced && ep >= RESETLOG_EPOCH_MIN + up) {
    g_resetLogAwaitingSync = false;
    if (g_resetLog.boots) {
      ResetLogEntry &e = g_resetLog.e[(g_resetLog.boots - 1) % RESETLOG_LEN];
      epochChanged = e.epoch != ep - up;
      e.epoch = ep - up;
    }
  }
  if (ep && !g_resetLogAwaitingSync) resetLogSaveRtcEpoch(ep, esp_clk_rtc_time());

  if (g_resetLogPending ? (uint32_t)(millis() - g_resetLogLastFailure) >= RESETLOG_RETRY_MS
                        : epochChanged)
    resetLogPersist();
}

inline void resetLogClear() {
  memset(&g_resetLog, 0, sizeof(g_resetLog));
  g_resetLogPending = false;  // The pending log was explicitly discarded.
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
