/**
 * time_utils.h — NTP sync and time helpers.
 * See: docs/FIRMWARE_DESIGN.md §4.18
 */
#pragma once

#include <Arduino.h>

namespace TimeUtils {

/**
 * Configure and start NTP sync.
 * @param tzOffsetHours  Timezone offset in hours (e.g., 5.5 for IST).
 * @param ntpServer      NTP server hostname (default: pool.ntp.org).
 */
void begin(float tzOffsetHours = 5.5, const char *ntpServer = "pool.ntp.org");

/**
 * Reconfigure the timezone at runtime.
 * @param timezone  Timezone as a numeric UTC-offset string (e.g., "5.5" for IST,
 *                  "-4" for EDT). Re-applies the POSIX TZ env without re-syncing NTP.
 */
void setTimezone(const String &timezone);

/** Returns true if NTP has synced (time is valid). */
bool isSynced();

/** Returns current time as "HH:MM" string (24-hour). */
String nowHHMM();

/** Returns current time as "HH:MM:SS" string. */
String nowHHMMSS();

/** Returns current date as "YYYY-MM-DD" string. */
String nowDate();

/** Returns day of week (0=Sunday, 1=Monday, ..., 6=Saturday). */
int dayOfWeek();

/** Returns current Unix epoch time (seconds). */
time_t nowEpoch();

/**
 * Force-set the system clock from a Unix epoch value (seconds).
 * Used as a fallback when NTP is unavailable (e.g., no internet on the LAN)
 * — the backend sends its current time in the heartbeat response and the
 * firmware calls this to set the RTC so the scheduler can fire.
 * Marks the time as synced so isSynced() returns true.
 * @param epoch  Unix epoch seconds (UTC).
 */
void setTime(time_t epoch);

}  // namespace TimeUtils
