/**
 * AnalyticsManager.h — Play event logging + local aggregation + upload.
 * See: docs/FIRMWARE_DESIGN.md §4.14
 *
 * Events logged: play start, play end, track id, topic, duration, source.
 * Local aggregation: most played, favourite topic, listening time, streaks.
 * Upload: batch every few minutes or on Wi-Fi; offline buffer in NVS/SD.
 * Privacy: only metadata, never audio.
 */
#pragma once

#include <Arduino.h>
#include <map>
#include <vector>

// ─── Play event ──────────────────────────────────────────────────────────────
struct PlayEvent {
  String mediaName;
  String topic;
  int durationSec;
  String source;     // voice|schedule|manual
  unsigned long startedAtMs;
  unsigned long endedAtMs;
};

class AnalyticsManager {
public:
  /** Initialize. */
  static bool begin();

  /** Log a play event. */
  static void logPlay(const String &mediaName, const String &topic,
                      int durationSec, const String &source);

  /** Start tracking a play session. */
  static void startPlay(const String &mediaName, const String &topic,
                        const String &source);

  /** End the current play session and log it. */
  static void endPlay();

  /**
   * Tick — called from main loop.
   * Uploads buffered events to backend periodically.
   */
  static void tick();

  // ─── Local aggregation ───────────────────────────────────────────────────

  /** Get total listening time today (seconds). */
  static int getListeningTimeToday();

  /** Get most played topic. */
  static String getMostPlayedTopic();

  /** Get current streak (days). */
  static int getStreak();

  /** Get preferred listening hour (0-23). */
  static int getPreferredHour();

  /** Get play count for a topic. */
  static int getTopicPlayCount(const String &topic);

private:
  static std::vector<PlayEvent> s_buffer;
  static PlayEvent s_currentSession;
  static bool s_sessionActive;
  static unsigned long s_lastUploadMs;

  // Aggregation maps
  static std::map<String, int> s_topicCounts;
  static std::map<String, int> s_topicDurations;
  static std::map<int, int> s_hourCounts;
  static int s_totalDurationToday;
  static int s_streak;

  static void uploadBuffer();
  static void updateAggregations(const PlayEvent &event);
};
