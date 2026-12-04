/**
 * SettingsManager.h — Device settings facade (applies changes to other managers).
 * See: docs/FIRMWARE_DESIGN.md §4.15
 *
 * Exposes device settings to dashboard via MQTT cmd/settings + REST.
 * Applies changes: volume→AudioManager, brightness→DisplayManager,
 * TZ→time_utils, sensitivity→SpeechManager, sleep timer→supervisor.
 * Persists via ConfigManager; emits SettingsChanged.
 */
#pragma once

#include <Arduino.h>

class SettingsManager {
public:
  /** Initialize — loads settings from NVS and applies them. */
  static bool begin();

  /** Apply all settings to their respective managers. */
  static void applyAll();

  // ─── Individual setters (persist + apply + emit event) ───────────────────

  static void setVolume(int volume);
  static void setBrightness(int brightness);
  static void setLanguage(const String &language);
  static void setAssistantName(const String &name);
  static void setAssistantRole(const String &role);
  static void setTtsVoiceType(const String &type);
  static void setTimezone(const String &timezone);
  static void setPlaybackMode(const String &mode);
  static void setWakeSensitivity(int sensitivity);
  static void setSleepTimer(int minutes);
  static void setAutoShutdown(int minutes);
  static void setAiProvider(const String &provider);
  static void setAiEndpoint(const String &endpoint);
  static void setSttProvider(const String &provider);
  static void setTtsProvider(const String &provider);
  static void setRecAutoMode(bool autoMode);
  /** Reminder notification mode: "chime" (default) or "spoken" (AI TTS). */
  static void setReminderVoiceMode(const String &mode);

  // ─── Getters ─────────────────────────────────────────────────────────────

  static int getVolume();
  static int getBrightness();
  static String getLanguage();
  static String getAssistantName();
  static String getAssistantRole();
  static String getTtsVoiceType();
  // Maps the saved voice type to the provider's voice ID at speech time.
  // Only the Groq Orpheus English model's voice list is known (published
  // IDs); any other configured TTS model keeps the default voice unchanged.
  static String getTtsVoice();
  static String getTimezone();
  static String getPlaybackMode();
  static int getWakeSensitivity();
  static int getSleepTimer();
  static int getAutoShutdown();
  static String getAiProvider();
  static String getAiEndpoint();
  static String getSttProvider();
  static String getTtsProvider();
  static bool getRecAutoMode();
  /** Reminder notification mode: "chime" (default) or "spoken" (AI TTS). */
  static String getReminderVoiceMode();

  /**
   * Apply settings from a JSON payload (from MQTT cmd/settings).
   * Only applies fields present in the JSON.
   */
  static void applyFromJson(const String &json);

  // ─── Local-change tracking (two-way settings sync) ────────────────────────
  // Voice commands change volume/brightness directly on the device, but the
  // backend DB only learns about it if the device reports the values —
  // otherwise the next heartbeat echoes the stale DB value and undoes the
  // change (seen in the field: voice-set volume 4 jumped back to 21).
  // mark*() latch one-shot dirty flags; consumeLocalSettingsSync() hands the
  // values to the heartbeat once and clears the flags. Values changed by the
  // dashboard (applyFromJson) are never marked — those are already in the DB.
  static void markLocalVolumeChanged() { s_volumeDirty = true; }
  static void markLocalBrightnessChanged() { s_brightnessDirty = true; }

  /**
   * Fetch the locally-changed settings for the heartbeat uploader and clear
   * the dirty flags. Call once per heartbeat from the loop task (same task as
   * the intent handler, so there is no race).
   */
  static void consumeLocalSettingsSync(bool &volumeChanged, int &volume,
                                       bool &brightnessChanged, int &brightness) {
    volumeChanged = s_volumeDirty;
    s_volumeDirty = false;
    brightnessChanged = s_brightnessDirty;
    s_brightnessDirty = false;
    volume = s_volume;
    brightness = s_brightness;
  }

  // ─── Local-change grace period ─────────────────────────────────────────────
  // Until the backend has learned a device-initiated change (heartbeat report
  // + backend deploy), it keeps echoing its STALE value every beat and would
  // undo the child's choice seconds later. For 75 s after a LOCAL change,
  // remote volume/brightness commands and settings echoes are ignored. Harm
  // window is tiny (a parent editing in the dashboard within 75 s of a voice
  // command), and once the backend persists the reported value the echo
  // matches local and the guard is invisible.
  static constexpr unsigned long LOCAL_SETTINGS_GRACE_MS = 75000UL;
  static bool volumeInGracePeriod() {
    return s_volumeLocalAtMs != 0 && (millis() - s_volumeLocalAtMs) < LOCAL_SETTINGS_GRACE_MS;
  }
  static bool brightnessInGracePeriod() {
    return s_brightnessLocalAtMs != 0 && (millis() - s_brightnessLocalAtMs) < LOCAL_SETTINGS_GRACE_MS;
  }

private:
  static int s_volume;
  static int s_brightness;
  static bool s_volumeDirty;
  static bool s_brightnessDirty;
  // millis() timestamp of the last device-initiated change (0 = never).
  static unsigned long s_volumeLocalAtMs;
  static unsigned long s_brightnessLocalAtMs;
  static String s_language;
  static String s_assistantName;
  static String s_assistantRole;
  static String s_ttsVoiceType;
  static String s_timezone;
  static String s_playbackMode;
  static int s_wakeSensitivity;
  static int s_sleepTimer;
  static int s_autoShutdown;
  static String s_aiProvider;
  static String s_aiEndpoint;
  static String s_sttProvider;
  static String s_ttsProvider;
  static bool s_recAutoMode;
  // How reminders announce on the device: "chime" (default) or "spoken" (AI TTS).
  static String s_reminderVoiceMode;
};
