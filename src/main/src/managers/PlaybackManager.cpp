/**
 * PlaybackManager.cpp — Orchestrates AudioManager + SDManager + VoiceCommandManager.
 * See: docs/FIRMWARE_DESIGN.md §4.8
 */
#include "PlaybackManager.h"
#include "AudioManager.h"
#include "SDManager.h"
#include "VoiceCommandManager.h"
#include "EventBus.h"
#include "src/utils/logger.h"

// ─── Static members ──────────────────────────────────────────────────────────
String PlaybackManager::s_currentName = "";
String PlaybackManager::s_currentCategory = "";
unsigned long PlaybackManager::s_playStartMs = 0;

bool PlaybackManager::begin() {
  LOG_I(LOG_TAG_MAIN, "PlaybackManager initialized");
  return true;
}

bool PlaybackManager::playByName(const String &name, const String &mode) {
  // Resolve via SDManager: exact → partial → fuzzy
  const MediaEntry *entry = SDManager::findMedia(name);
  if (!entry) {
    entry = SDManager::findMediaFuzzy(name, 60);
  }

  if (!entry) {
    LOG_W(LOG_TAG_MAIN, "No media found for '%s'", name.c_str());
    return false;
  }

  s_currentName = entry->name;
  s_currentCategory = entry->category;
  s_playStartMs = millis();

  LOG_I(LOG_TAG_MAIN, "Playing: %s (%s) mode=%s",
    entry->name.c_str(), entry->path.c_str(), mode.c_str());

  bool ok = AudioManager::playFile(entry->path);
  if (ok) {
    // playFile() resets the mode to SINGLE, so apply the requested mode
    // afterwards. The audio task re-reads the mode when the file ends, so a
    // "loop" schedule repeats the file until stopped (e.g. by the BOOT button).
    AudioManager::setMode(parseMode(mode));
    EventBus::publish(EventTopic::PlaybackStarted);
  }
  return ok;
}

PlaybackMode PlaybackManager::parseMode(const String &mode) {
  if (mode == "loop") return PlaybackMode::LOOP;
  if (mode == "playlist") return PlaybackMode::PLAYLIST;
  if (mode == "repeat") return PlaybackMode::REPEAT;
  if (mode == "random") return PlaybackMode::RANDOM;
  return PlaybackMode::SINGLE;
}

bool PlaybackManager::playByCategory(const String &category) {
  auto items = SDManager::getMediaByCategory(category);
  if (items.empty()) {
    LOG_W(LOG_TAG_MAIN, "No media in category '%s'", category.c_str());
    return false;
  }

  std::vector<String> paths;
  for (const auto *e : items) {
    paths.push_back(e->path);
  }

  s_currentName = items[0]->name;
  s_currentCategory = category;
  s_playStartMs = millis();

  LOG_I(LOG_TAG_MAIN, "Playing category '%s' (%d tracks)", category.c_str(), paths.size());

  bool ok = AudioManager::playPlaylist(paths, PlaybackMode::PLAYLIST);
  if (ok) {
    EventBus::publish(EventTopic::PlaybackStarted);
  }
  return ok;
}

bool PlaybackManager::playFile(const String &path) {
  s_currentName = path;
  s_currentCategory = "";
  s_playStartMs = millis();

  bool ok = AudioManager::playFile(path);
  if (ok) {
    EventBus::publish(EventTopic::PlaybackStarted);
  }
  return ok;
}

void PlaybackManager::stop() {
  AudioManager::stop();
  if (s_playStartMs > 0) {
    unsigned long duration = (millis() - s_playStartMs) / 1000;
    LOG_I(LOG_TAG_MAIN, "Playback stopped: %s (%lus)", s_currentName.c_str(), duration);
    s_playStartMs = 0;
  }
  EventBus::publish(EventTopic::PlaybackStopped);
}

void PlaybackManager::pause() {
  AudioManager::pause();
}

void PlaybackManager::resume() {
  AudioManager::resume();
}

bool PlaybackManager::next() {
  return AudioManager::next();
}

bool PlaybackManager::prev() {
  return AudioManager::prev();
}

void PlaybackManager::setVolume(int volume) {
  AudioManager::setVolume(volume);
}

int PlaybackManager::getVolume() {
  return AudioManager::getVolume();
}

void PlaybackManager::setMode(PlaybackMode mode) {
  AudioManager::setMode(mode);
}

PlaybackMode PlaybackManager::getMode() {
  return AudioManager::getMode();
}

bool PlaybackManager::isPlaying() {
  return AudioManager::isRunning();
}

String PlaybackManager::getCurrentName() {
  return s_currentName;
}
