/**
 * SchedulerManager.cpp — Local schedule cache + time-based triggering.
 * See: docs/FIRMWARE_DESIGN.md §4.12
 */
#include "SchedulerManager.h"
#include "src/utils/logger.h"
#include "src/utils/time_utils.h"
#include "EventBus.h"
#include "src/config/defaults.h"
#include <algorithm>

// ─── Static members ──────────────────────────────────────────────────────────
std::vector<ScheduleEntry> SchedulerManager::s_schedules;
int SchedulerManager::s_lastCheckedMinute = -1;

bool SchedulerManager::begin() {
  LOG_I(LOG_TAG_MAIN, "SchedulerManager initialized");
  return true;
}

void SchedulerManager::loadSchedules() {
  // Schedules are now synced from the backend heartbeat response via
  // syncSchedules(). This is kept for compatibility / manual loading.
  LOG_I(LOG_TAG_MAIN, "Schedules loaded: %d", s_schedules.size());
}

void SchedulerManager::syncSchedules(const std::vector<ScheduleItem> &items) {
  // Preserve the `fired` flag of one-time schedules that already fired this
  // session so they are not re-triggered when the cache is refreshed.
  std::vector<ScheduleEntry> prev;
  prev.swap(s_schedules);

  s_schedules.reserve(items.size());
  for (const auto &item : items) {
    ScheduleEntry entry;
    entry.id = item.id;
    entry.time = item.time;
    for (int i = 0; i < 7; i++) entry.days[i] = item.days[i];
    entry.type = parseType(item.type);
    entry.mediaName = item.mediaName;
    entry.reminderSubject = item.reminderSubject;
    entry.mode = item.mode;
    entry.targetDate = item.targetDate;   // "" on older backends
    entry.enabled = item.enabled;

    // Preserve fired state from the previous cache (one-time schedules).
    entry.fired = false;
    for (const auto &p : prev) {
      if (p.id == entry.id) {
        entry.fired = p.fired;
        break;
      }
    }

    s_schedules.push_back(entry);
  }

  // ─── Same-day retention for dated one-time schedules ───────────────────
  // The backend worker claims (disables) a one-time schedule the moment its
  // wall-clock time is due — independent of whether the DEVICE actually got
  // to fire it. If that claim lands while the device is between heartbeats,
  // the next heartbeat's list omits the row and a plain replace would
  // silently drop the schedule at the exact wrong minute (no playback, no
  // notice). Retain any un-fired dated one-time schedule whose target date
  // is TODAY so it still fires once; it disappears again on the next sync
  // after firing (fired=true), so repetition is never introduced.
  const String today = TimeUtils::nowDate();
  if (today.length() == 10) {
    for (const auto &p : prev) {
      if (p.fired || !p.enabled) continue;
      if (p.type != ScheduleType::ONE_TIME || p.targetDate.length() != 10 ||
          p.targetDate != today) {
        continue;
      }
      bool stillListed = false;
      for (const auto &s : s_schedules) {
        if (s.id == p.id) { stillListed = true; break; }
      }
      if (!stillListed) {
        s_schedules.push_back(p);
        LOG_I(LOG_TAG_MAIN, "Retained due one-time schedule (not in sync): %s @ %s",
          p.id.c_str(), p.time.c_str());
      }
    }
  }

  LOG_I(LOG_TAG_MAIN, "Schedules synced from backend: %d (was %d)",
    (int)s_schedules.size(), (int)prev.size());
}

void SchedulerManager::upsertSchedule(const ScheduleEntry &entry) {
  // Find and replace, or add new
  for (auto &s : s_schedules) {
    if (s.id == entry.id) {
      s = entry;
      LOG_D(LOG_TAG_MAIN, "Schedule updated: %s", entry.id.c_str());
      return;
    }
  }
  s_schedules.push_back(entry);
  LOG_D(LOG_TAG_MAIN, "Schedule added: %s @ %s", entry.id.c_str(), entry.time.c_str());
}

void SchedulerManager::removeSchedule(const String &id) {
  s_schedules.erase(
    std::remove_if(s_schedules.begin(), s_schedules.end(),
      [&id](const ScheduleEntry &s) { return s.id == id; }),
    s_schedules.end()
  );
  LOG_D(LOG_TAG_MAIN, "Schedule removed: %s", id.c_str());
}

void SchedulerManager::clearSchedules() {
  s_schedules.clear();
  LOG_I(LOG_TAG_MAIN, "All schedules cleared");
}

const std::vector<ScheduleEntry> &SchedulerManager::getSchedules() {
  return s_schedules;
}

int SchedulerManager::getActiveCount() {
  int count = 0;
  for (const auto &s : s_schedules) {
    if (s.enabled && !s.fired) count++;
  }
  return count;
}

void SchedulerManager::tick() {
  if (!TimeUtils::isSynced()) {
    // Log once every ~30 seconds so the user can see the clock isn't set.
    static unsigned long lastNotSyncedLog = 0;
    if (millis() - lastNotSyncedLog > 30000UL || lastNotSyncedLog == 0) {
      lastNotSyncedLog = millis();
      LOG_W(LOG_TAG_SCHED, "tick: clock not synced — schedules will NOT fire. "
        "Waiting for NTP or server-time fallback from heartbeat.");
    }
    return;
  }

  // Only check once per minute
  String hhmm = TimeUtils::nowHHMM();
  int currentMinute = hhmm.substring(0, 2).toInt() * 60 + hhmm.substring(3, 5).toInt();
  if (currentMinute == s_lastCheckedMinute) return;
  s_lastCheckedMinute = currentMinute;

  int hour = currentMinute / 60;
  int minute = currentMinute % 60;
  int dow = TimeUtils::dayOfWeek();

  // Log the current time + active schedule count once per minute so the user
  // can verify the clock is correct and see what the scheduler is checking.
  int activeCount = 0;
  for (const auto &s : s_schedules) {
    if (s.enabled && !s.fired) activeCount++;
  }
  LOG_I(LOG_TAG_SCHED, "tick: now=%s (dow=%d) — %d schedule(s), %d active",
    hhmm.c_str(), dow, (int)s_schedules.size(), activeCount);

  for (auto &s : s_schedules) {
    if (!s.enabled || s.fired) continue;

    bool fireToday = shouldFireToday(s, dow);
    bool matches = timeMatches(s, hour, minute);
    LOG_D(LOG_TAG_SCHED, "  sched %s @ %s type=%d enabled=%d fired=%d "
      "fireToday=%d timeMatch=%d -> %s",
      s.id.c_str(), s.time.c_str(), (int)s.type, s.enabled, s.fired,
      fireToday, matches, (fireToday && matches) ? "FIRE" : "skip");

    // Dated one-time schedules (voice-created, dashboard one-time with a
    // target date) fire by DATE + catch-up instead of the exact-minute
    // match: a schedule for "tomorrow 22:00" must not fire today (all-days
    // expansion would match every day), the exact minute may be missed by a
    // reboot/reconnect (in which case we catch up the SAME day once), and a
    // schedule whose date has passed must never re-fire after a reboot.
    const bool datedOneTime = (s.type == ScheduleType::ONE_TIME &&
                               s.targetDate.length() == 10);
    if (datedOneTime) {
      const String todayDate = TimeUtils::nowDate();
      if (todayDate.length() != 10) return;   // clock invalid — do nothing
      const int schedMinOfDay = s.time.substring(0, 2).toInt() * 60 +
                                s.time.substring(3, 5).toInt();
      if (todayDate < s.targetDate) {
        continue;    // future date — hold until the day arrives
      }
      if (todayDate > s.targetDate) {
        // Stale: its window passed without playback (device offline all
        // day / worker already disabled it server-side). Retire locally so
        // a later reboot NEVER re-plays it, and log honestly — no fake
        // "played" marker exists here; the dashboard row already says
        // completed via the worker's claim (reminder semantics).
        LOG_I(LOG_TAG_SCHED, "Stale dated schedule (target %s, now %s) — retiring without playback",
          s.targetDate.c_str(), todayDate.c_str());
        s.fired = true;
        s.enabled = false;
        continue;
      }
      // today == targetDate: fire when the scheduled minute is reached OR
      // has already passed today (same-day catch-up; runs at most once
      // because fired latches below). This covers the missed exact minute
      // after a reboot/reconnect on the right day.
      if (currentMinute < schedMinOfDay) continue;
      matches = true;
    }

    if (fireToday && matches) {
      LOG_I(LOG_TAG_SCHED, "Schedule triggered: %s -> %s (mode=%s)",
        s.id.c_str(), s.mediaName.c_str(), s.mode.c_str());

      // Publish the media name AND the playback mode so the handler can
      // honor "loop" (or playlist/repeat/random) — previously only the media
      // name was passed and playback always fell back to single-shot.
      ScheduleTriggerPayload payload;
      payload.mediaName = s.mediaName;
      payload.reminderSubject = s.reminderSubject;
      payload.type = s.type;
      payload.mode = s.mode;
      EventBus::publish(EventTopic::ScheduleTrigger, &payload);

      // One-time schedules auto-disable after firing
      if (s.type == ScheduleType::ONE_TIME) {
        s.fired = true;
        s.enabled = false;
      }
    }
  }
}

bool SchedulerManager::shouldFireToday(const ScheduleEntry &entry, int dayOfWeek) {
  switch (entry.type) {
    case ScheduleType::DAILY:
      return true;
    case ScheduleType::WEEKDAYS:
      return dayOfWeek >= 1 && dayOfWeek <= 5;
    case ScheduleType::WEEKENDS:
      return dayOfWeek == 0 || dayOfWeek == 6;
    case ScheduleType::CUSTOM:
    case ScheduleType::LOOP:
      if (dayOfWeek < 0 || dayOfWeek > 6) return false;
      return entry.days[dayOfWeek] == 1;
    case ScheduleType::ONE_TIME:
      return true;  // fires once on the next matching time
    default:
      return false;
  }
}

bool SchedulerManager::timeMatches(const ScheduleEntry &entry, int hour, int minute) {
  int schedHour = entry.time.substring(0, 2).toInt();
  int schedMinute = entry.time.substring(3, 5).toInt();
  return hour == schedHour && minute == schedMinute;
}

ScheduleType SchedulerManager::parseType(const String &typeStr) {
  if (typeStr == "daily") return ScheduleType::DAILY;
  if (typeStr == "weekdays") return ScheduleType::WEEKDAYS;
  if (typeStr == "weekends") return ScheduleType::WEEKENDS;
  if (typeStr == "custom") return ScheduleType::CUSTOM;
  if (typeStr == "one-time") return ScheduleType::ONE_TIME;
  if (typeStr == "loop") return ScheduleType::LOOP;
  return ScheduleType::DAILY;
}
