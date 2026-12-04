/**
 * VoiceCommandManager.h — Intent parsing from STT text.
 * See: docs/FIRMWARE_DESIGN.md §4.9
 */
#pragma once

#include <Arduino.h>

// ─── Intent types ────────────────────────────────────────────────────────────
enum class Intent {
  PLAY,
  SCHEDULE,        // "schedule the English lesson for 6:30 pm tomorrow" —
                   // one-time media playback schedule (requires backend)
  STOP,
  PAUSE,
  RESUME,
  REPEAT,
  NEXT,
  PREVIOUS,
  LOUDER,
  QUIETER,
  SET_VOLUME,      // "set volume 50" — explicit numeric level (target = level)
  BRIGHTER,        // "brighter" / "brightness up"
  DIMMER,          // "dimmer" / "brightness down"
  SET_BRIGHTNESS,  // "set brightness 80" — explicit numeric level (target = level)
  UNKNOWN,
};

// ─── Parsed voice intent ─────────────────────────────────────────────────────
struct VoiceIntent {
  Intent intent;
  String target;       // e.g., "abc song" for "play abc song"
  String matchedPath;  // matched media file path on SD
  /**
   * The RESOLVED media identity from the SD index — the matched file's
   * display name WITHOUT extension (MediaEntry::name), e.g. "cindrella"
   * for /sdcard/Quran/cindrella.mp3. This is the canonical identity the
   * whole scheduling contract uses: it goes to the backend's media
   * verification (matched against the library Media row the file was
   * downloaded from), the dashboard row, the heartbeat echo and the
   * local schedule-cache/playback path — never the raw spoken title,
   * which may differ in spelling from the real file (fuzzy match).
   */
  String matchedName;
  /**
   * True ONLY when the utterance itself explicitly asked for loop playback
   * (e.g. "play the lesson in a loop", "keep repeating this lesson",
   * Hindi "लूप में चलाओ" / "दोहराओ" / "बार बार"). It is parsed fresh from
   * every utterance — never derived from device state, button presses, a
   * stale flag or a previous session — so looping stays opt-in and applies
   * to this playback session only.
   */
  bool loop;

  /// True ONLY when the utterance explicitly contained a scheduling phrase
  /// (a schedule verb, or a time phrase + a day qualifier). Ordinary
  /// "play XYZ" NEVER schedules. Parsed fresh every utterance — no stale
  /// scheduling state is ever carried between intents.
  bool schedule;

  /// Scheduled wall-clock time parsed from the utterance (24-hour local).
  /// hasTime=true guarantees 0..23 / 0..59; false = no time phrase found
  /// (the utterance was schedule-flavoured but incomplete → the device asks
  /// a short clarification question instead of guessing).
  bool hasTime;
  int hour;
  int minute;

  /// Day offset for the scheduled date: 0 = today, 1 = tomorrow, 2 = day
  /// after tomorrow. Applies to the device's own NTP-synced local clock.
  /// A scheduled time that already passed today is pushed to tomorrow.
  int dayOffset;

  /// True when the utterance named a RELATIVE delay instead of a clock time
  /// ("play the science lesson after 2 minutes", "in 5 minutes", Hindi
  /// "2 minute baad"). hasTime stays false; the caller computes the absolute
  /// moment as device-local now + delaySeconds, so a delay crossing midnight
  /// still lands on the correct target date.
  bool relative;

  /// Parsed delay in seconds when relative=true (always > 0).
  int delaySeconds;

  /// True only when the utterance explicitly asked for a repeat-every-day
  /// schedule ("at 7 PM every day", "daily", Hindi "हर रोज़" / "रोज़").
  /// One-time playback is the default; recurring rows use the platform
  /// scheduler's existing DAILY semantics.
  bool recurring;
};

class VoiceCommandManager {
public:
  /**
   * Parse STT text into a VoiceIntent.
   * Matches keywords against SD media index.
   */
  static VoiceIntent parse(const String &text);

  /**
   * True when the whole utterance is a farewell/cancel phrase ("bye",
   * "okay thank you", "never mind", ...). Whole-utterance match only, so a
   * longer request that merely contains a phrase is never treated as an exit.
   */
  static bool isExitPhrase(const String &text);

  /**
   * (Req 1) True when the utterance itself clearly ENDS the conversation:
   * an optional courtesy prefix ("okay", "hey nonu"), then optional
   * gratitude ("thank you so much"), then the entire remainder must be a
   * goodbye ("bye", "bye-bye", "goodbye", "see you", "see you later",
   * "good night") — or the utterance is bare gratitude ("thank you"),
   * which is treated as a polite session end and answered with a natural
   * farewell. A thanks followed by a request ("thank you, can you explain
   * one more thing?") leaves a non-goodbye remainder and NEVER matches, so
   * the conversation continues. Understood from the USER's words only —
   * never a substring match, never the assistant's response.
   */
  static bool isFarewellPhrase(const String &text);

  /** Convert intent enum to string for logging. */
  static String intentToString(Intent intent);
};
