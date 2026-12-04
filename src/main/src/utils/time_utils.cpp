/**
 * time_utils.cpp — NTP sync and time helpers.
 * See: docs/FIRMWARE_DESIGN.md §4.18
 */
#include "time_utils.h"
#include "src/utils/logger.h"

#include <time.h>
#include <sys/time.h>

namespace TimeUtils {

static bool s_synced = false;

void begin(float tzOffsetHours, const char *ntpServer) {
  // Configure timezone as POSIX TZ string
  // For simple UTC offset: setenv TZ to "UTC<offset>"
  // Note: NTP always returns UTC; we apply offset via timezone config
  char tzBuf[16];
  int offsetMinutes = (int)(tzOffsetHours * 60);
  int hours = offsetMinutes / 60;
  int minutes = offsetMinutes % 60;
  if (minutes == 0) {
    snprintf(tzBuf, sizeof(tzBuf), "UTC%d", -hours);  // POSIX sign is inverted
  } else {
    snprintf(tzBuf, sizeof(tzBuf), "UTC%d:%02d", -hours, abs(minutes));
  }
  setenv("TZ", tzBuf, 1);
  tzset();

  configTzTime(tzBuf, ntpServer);
  LOG_I(LOG_TAG_MAIN, "NTP configured: server=%s tz=%s", ntpServer, tzBuf);
}

void setTimezone(const String &timezone) {
  // timezone is a numeric UTC-offset string (e.g., "5.5", "-4")
  float tzOffsetHours = timezone.toFloat();
  int offsetMinutes = (int)(tzOffsetHours * 60);
  int hours = offsetMinutes / 60;
  int minutes = offsetMinutes % 60;

  char tzBuf[16];
  if (minutes == 0) {
    snprintf(tzBuf, sizeof(tzBuf), "UTC%d", -hours);  // POSIX sign is inverted
  } else {
    snprintf(tzBuf, sizeof(tzBuf), "UTC%d:%02d", -hours, abs(minutes));
  }
  setenv("TZ", tzBuf, 1);
  tzset();

  LOG_I(LOG_TAG_MAIN, "Timezone updated: %s (tz=%s)", timezone.c_str(), tzBuf);
}

bool isSynced() {
  if (s_synced) return true;

  struct timeval tv;
  gettimeofday(&tv, nullptr);
  // If time is after 2024-01-01, consider it synced
  if (tv.tv_sec > 1704067200) {
    s_synced = true;
    LOG_I(LOG_TAG_MAIN, "NTP synced");
    return true;
  }
  return false;
}

String nowHHMM() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) return "--:--";
  char buf[6];
  strftime(buf, sizeof(buf), "%H:%M", &timeinfo);
  return String(buf);
}

String nowHHMMSS() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) return "--:--:--";
  char buf[9];
  strftime(buf, sizeof(buf), "%H:%M:%S", &timeinfo);
  return String(buf);
}

String nowDate() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) return "----/--/--";
  char buf[11];
  strftime(buf, sizeof(buf), "%Y-%m-%d", &timeinfo);
  return String(buf);
}

int dayOfWeek() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) return 0;
  return timeinfo.tm_wday;
}

time_t nowEpoch() {
  time_t t;
  time(&t);
  return t;
}

void setTime(time_t epoch) {
  // Force-set the system clock from a Unix epoch value (UTC seconds).
  // This is the fallback path when NTP is unavailable (e.g., the device is on
  // a LAN with no internet access). The backend sends its current time in the
  // heartbeat response; the firmware calls this to set the RTC so the
  // scheduler can fire at the right time.
  if (epoch < 1704067200) {  // before 2024-01-01 — invalid
    LOG_W(LOG_TAG_MAIN, "setTime: ignoring invalid epoch %ld", (long)epoch);
    return;
  }
  struct timeval tv;
  tv.tv_sec = epoch;
  tv.tv_usec = 0;
  settimeofday(&tv, nullptr);
  s_synced = true;  // mark as synced so isSynced() returns true
  LOG_I(LOG_TAG_MAIN, "System clock set from server time: %ld (UTC)", (long)epoch);
}

}  // namespace TimeUtils
