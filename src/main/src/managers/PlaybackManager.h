/**
 * PlaybackManager.h — Orchestrates AudioManager + SDManager + VoiceCommandManager.
 * See: docs/FIRMWARE_DESIGN.md §4.8
 *
 * Resolves a media request (by name/category) → builds playlist → plays.
 * Handles modes: single/loop/playlist/repeat/random/scheduled.
 * Emits PlaybackStarted/Stopped/Ended/TrackChanged + AnalyticsPlay.
 */
#pragma once

#include <Arduino.h>
#include "AudioManager.h"

class PlaybackManager {
public:
  /** Initialize (subscribes to events). */
  static bool begin();

  /**
   * Play media by name. Resolves via SDManager (exact → partial → fuzzy).
   * `mode` is the playback mode (single|loop|playlist|repeat|random) and
   * defaults to single-shot for manual/voice playback.
   * Returns true if a match was found and playback started.
   */
  static bool playByName(const String &name, const String &mode = "single");

  /**
   * Play all media in a category.
   */
  static bool playByCategory(const String &category);

  /**
   * Play a specific file path directly.
   */
  static bool playFile(const String &path);

  /** Stop playback. */
  static void stop();

  /** Pause playback. */
  static void pause();

  /** Resume playback. */
  static void resume();

  /** Next track. */
  static bool next();

  /** Previous track. */
  static bool prev();

  /** Set volume (0–21). */
  static void setVolume(int volume);

  /** Get volume. */
  static int getVolume();

  /** Set playback mode. */
  static void setMode(PlaybackMode mode);

  /** Get playback mode. */
  static PlaybackMode getMode();

  /** Returns true if currently playing. */
  static bool isPlaying();

  /** Get currently playing media name. */
  static String getCurrentName();

private:
  static String s_currentName;
  static String s_currentCategory;
  static unsigned long s_playStartMs;

  static void onPlaybackStarted();
  static void onPlaybackEnded();

  /** Map a mode string (single|loop|playlist|repeat|random) to PlaybackMode. */
  static PlaybackMode parseMode(const String &mode);
};
