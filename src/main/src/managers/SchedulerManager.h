/**
 * SchedulerManager.h — Local schedule cache + time-based triggering.
 * See: docs/FIRMWARE_DESIGN.md §4.12
 *
 * Holds a local cache of schedules (synced from backend via MQTT/REST).
 * Each schedule: {id, time HH:MM, days[], type, mediaRef, mode}.
 * Tick every minute (NTP-synced time); on match → busPublish(ScheduleTrigger).
 */
#pragma once

#include <Arduino.h>
#include <vector>
#include "WebApiClient.h"  // for ScheduleItem (synced from heartbeat)

// ─── Schedule types ──────────────────────────────────────────────────────────
enum class ScheduleType {
  DAILY,
  WEEKDAYS,
  WEEKENDS,
  CUSTOM,
  ONE_TIME,
  LOOP,
};

// ─── Schedule entry ──────────────────────────────────────────────────────────
struct ScheduleEntry {
  String id;
  String time;          // "HH:MM"
  int days[7];          // 0=Sun..6=Sat, 1=active, 0=inactive
  ScheduleType type;
  String mediaName;     // media to play
  String reminderSubject;  // AI reminder subject for the display ("" = none)
  String mode;          // single|loop|playlist|repeat|random
  //
  // Absolute fire date ("YYYY-MM-DD") for dated one-time schedules
  // (voice-created, dashboard one-time with a target date). "" = none.
  // The tick uses it to (a) hold the schedule until its target date,
  // (b) catch up the SAME day when the exact minute was missed (reboot,
  // reconnect) instead of silently skipping, and (c) auto-retire the
  // schedule once its date has passed without playing (stale rows are
  // never re-fired after a reboot; the backend worker disables them at
  // due time and the heartbeat sync stops carrying them).
  String targetDate;
  bool enabled;
  bool fired;           // for one-time schedules
};

// ─── Schedule trigger payload ────────────────────────────────────────────────
// Published on EventTopic::ScheduleTrigger when a schedule fires. Carries both
// the media name AND the playback mode so the handler can honor "loop" (or
// other modes) instead of always falling back to single playback.
struct ScheduleTriggerPayload {
  String mediaName;
  String reminderSubject;  // AI reminder subject for the display ("" = none)
  ScheduleType type = ScheduleType::DAILY;  // for one-time audio cleanup logic
  String mode;          // single|loop|playlist|repeat|random
};

class SchedulerManager {
public:
  /** Initialize. */
  static bool begin();

  /** Load schedules from backend (via WebApiClient) or NVS cache. */
  static void loadSchedules();

  /**
   * Replace the entire local schedule cache with the given list (synced from
   * the backend heartbeat response). Preserves the `fired` flag of one-time
   * schedules that already fired this session so they are not re-triggered.
   */
  static void syncSchedules(const std::vector<ScheduleItem> &items);

  /** Add or update a schedule in the local cache. */
  static void upsertSchedule(const ScheduleEntry &entry);

  /** Remove a schedule from the local cache. */
  static void removeSchedule(const String &id);

  /** Clear all schedules. */
  static void clearSchedules();

  /** Get all schedules. */
  static const std::vector<ScheduleEntry> &getSchedules();

  /**
   * Tick — called every minute from main loop.
   * Checks if any schedule matches the current time and fires it.
   */
  static void tick();

  /** Returns count of active schedules. */
  static int getActiveCount();

private:
  static std::vector<ScheduleEntry> s_schedules;
  static int s_lastCheckedMinute;

  static bool shouldFireToday(const ScheduleEntry &entry, int dayOfWeek);
  static bool timeMatches(const ScheduleEntry &entry, int hour, int minute);
  static ScheduleType parseType(const String &typeStr);
};
