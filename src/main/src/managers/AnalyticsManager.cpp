/**
 * AnalyticsManager.cpp — Play event logging + local aggregation + upload.
 * See: docs/FIRMWARE_DESIGN.md §4.14
 */
#include "AnalyticsManager.h"
#include "src/utils/logger.h"
#include "src/utils/time_utils.h"
#include "src/config/defaults.h"
#include "EventBus.h"
#include "WebApiClient.h"

// ─── Static members ──────────────────────────────────────────────────────────
std::vector<PlayEvent> AnalyticsManager::s_buffer;
PlayEvent AnalyticsManager::s_currentSession;
bool AnalyticsManager::s_sessionActive = false;
unsigned long AnalyticsManager::s_lastUploadMs = 0;
std::map<String, int> AnalyticsManager::s_topicCounts;
std::map<String, int> AnalyticsManager::s_topicDurations;
std::map<int, int> AnalyticsManager::s_hourCounts;
int AnalyticsManager::s_totalDurationToday = 0;
int AnalyticsManager::s_streak = 0;

bool AnalyticsManager::begin() {
  LOG_I(LOG_TAG_MAIN, "AnalyticsManager initialized");
  return true;
}

void AnalyticsManager::logPlay(const String &mediaName, const String &topic,
                                int durationSec, const String &source) {
  PlayEvent event;
  event.mediaName = mediaName;
  event.topic = topic;
  event.durationSec = durationSec;
  event.source = source;
  event.startedAtMs = millis() - (durationSec * 1000);
  event.endedAtMs = millis();

  s_buffer.push_back(event);
  updateAggregations(event);

  LOG_D(LOG_TAG_MAIN, "Analytics logged: %s (%s) %ds via %s",
    mediaName.c_str(), topic.c_str(), durationSec, source.c_str());

  EventBus::publish(EventTopic::AnalyticsPlay, &event);
}

void AnalyticsManager::startPlay(const String &mediaName, const String &topic,
                                  const String &source) {
  s_currentSession.mediaName = mediaName;
  s_currentSession.topic = topic;
  s_currentSession.source = source;
  s_currentSession.startedAtMs = millis();
  s_currentSession.durationSec = 0;
  s_sessionActive = true;
}

void AnalyticsManager::endPlay() {
  if (!s_sessionActive) return;

  s_currentSession.endedAtMs = millis();
  s_currentSession.durationSec = (s_currentSession.endedAtMs - s_currentSession.startedAtMs) / 1000;

  if (s_currentSession.durationSec > 0) {
    logPlay(s_currentSession.mediaName, s_currentSession.topic,
            s_currentSession.durationSec, s_currentSession.source);
  }

  s_sessionActive = false;
}

void AnalyticsManager::tick() {
  // Upload buffer every 5 minutes or when buffer is large
  unsigned long now = millis();
  if (s_buffer.empty()) return;

  bool shouldUpload = false;
  if (now - s_lastUploadMs > 5 * 60 * 1000) shouldUpload = true;  // 5 min
  if (s_buffer.size() >= 20) shouldUpload = true;

  if (shouldUpload) {
    uploadBuffer();
    s_lastUploadMs = now;
  }
}

// ─── Local aggregation ───────────────────────────────────────────────────────

int AnalyticsManager::getListeningTimeToday() {
  return s_totalDurationToday;
}

String AnalyticsManager::getMostPlayedTopic() {
  String best = "";
  int maxCount = 0;
  for (const auto &p : s_topicCounts) {
    if (p.second > maxCount) {
      maxCount = p.second;
      best = p.first;
    }
  }
  return best;
}

int AnalyticsManager::getStreak() {
  return s_streak;
}

int AnalyticsManager::getPreferredHour() {
  int bestHour = -1;
  int maxCount = 0;
  for (const auto &p : s_hourCounts) {
    if (p.second > maxCount) {
      maxCount = p.second;
      bestHour = p.first;
    }
  }
  return bestHour;
}

int AnalyticsManager::getTopicPlayCount(const String &topic) {
  auto it = s_topicCounts.find(topic);
  return it != s_topicCounts.end() ? it->second : 0;
}

// ─── Private ────────────────────────────────────────────────────────────────

void AnalyticsManager::updateAggregations(const PlayEvent &event) {
  s_topicCounts[event.topic]++;
  s_topicDurations[event.topic] += event.durationSec;
  s_totalDurationToday += event.durationSec;

  if (TimeUtils::isSynced()) {
    int hour = TimeUtils::nowHHMM().substring(0, 2).toInt();
    s_hourCounts[hour]++;
  }
}

void AnalyticsManager::uploadBuffer() {
  if (s_buffer.empty()) return;

  // Convert to WebApiClient format
  std::vector<AnalyticsEventPayload> payloads;
  for (const auto &e : s_buffer) {
    AnalyticsEventPayload p;
    p.mediaName = e.mediaName;
    p.topic = e.topic;
    p.durationSec = e.durationSec;
    p.source = e.source;
    // Convert millis to ISO 8601 (simplified)
    p.startedAt = "2024-01-01T00:00:00Z";  // TODO: use TimeUtils for real timestamps
    payloads.push_back(p);
  }

  bool ok = WebApiClient::sendAnalytics(payloads);
  if (ok) {
    LOG_I(LOG_TAG_MAIN, "Analytics uploaded: %d events", s_buffer.size());
    s_buffer.clear();
  } else {
    LOG_W(LOG_TAG_MAIN, "Analytics upload failed, keeping buffer");
  }
}
