/**
 * SettingsManager.cpp — Device settings facade.
 * See: docs/FIRMWARE_DESIGN.md §4.15
 */
#include "SettingsManager.h"
#include "ConfigManager.h"
#include "src/config/defaults.h"
#include "src/utils/logger.h"
#include "src/utils/json_utils.h"
#include "EventBus.h"
#include "AudioManager.h"
#include "DisplayManager.h"
#include "SpeechManager.h"
#include "src/utils/time_utils.h"

// ─── Static members ──────────────────────────────────────────────────────────
int SettingsManager::s_volume = DEFAULT_VOLUME;
int SettingsManager::s_brightness = DEFAULT_BRIGHTNESS;

// Two-way settings sync dirty flags (see SettingsManager.h).
bool SettingsManager::s_volumeDirty = false;
bool SettingsManager::s_brightnessDirty = false;

// Last device-initiated change timestamps (grace-period anchors; 0 = never).
unsigned long SettingsManager::s_volumeLocalAtMs = 0;
unsigned long SettingsManager::s_brightnessLocalAtMs = 0;

// True while applyFromJson() is running: changes arriving from the dashboard
// (MQTT cmd/settings / heartbeat echo) must NOT latch the local-change flags,
// or the device would report the dashboard's own values straight back.
static bool s_applyingRemote = false;
String SettingsManager::s_language = DEFAULT_LANGUAGE;
// Per-device AI assistant identity ("" = compiled default personality).
String SettingsManager::s_assistantName = DEFAULT_ASSISTANT_NAME;
String SettingsManager::s_assistantRole = DEFAULT_ASSISTANT_ROLE;
// Per-device TTS voice gender: "male" | "female" | "" (provider default).
String SettingsManager::s_ttsVoiceType = "";
String SettingsManager::s_timezone = DEFAULT_TIMEZONE;
String SettingsManager::s_playbackMode = "single";
int SettingsManager::s_wakeSensitivity = VAD_AMPLITUDE_THRESHOLD;
int SettingsManager::s_sleepTimer = 0;
int SettingsManager::s_autoShutdown = 0;
String SettingsManager::s_aiProvider = "local";
String SettingsManager::s_aiEndpoint = DEFAULT_AI_ENDPOINT;
String SettingsManager::s_sttProvider = "local";
String SettingsManager::s_ttsProvider = "local";
bool SettingsManager::s_recAutoMode = false;
// How reminders announce on the device: "chime" (default) or "spoken" (AI TTS).
String SettingsManager::s_reminderVoiceMode = "chime";

bool SettingsManager::begin() {
  // Load from NVS
  s_volume = ConfigManager::getInt(ConfigManager::KEY_VOLUME, DEFAULT_VOLUME);
  s_brightness = ConfigManager::getInt(ConfigManager::KEY_BRIGHTNESS, DEFAULT_BRIGHTNESS);
  s_language = ConfigManager::getString(ConfigManager::KEY_LANGUAGE, DEFAULT_LANGUAGE);
  // Assistant identity survives reboots in NVS like every other setting; empty
  // is a valid stored role (= compiled default personality applies).
  s_assistantName = ConfigManager::getString(ConfigManager::KEY_ASSISTANT_NAME, DEFAULT_ASSISTANT_NAME);
  s_assistantRole = ConfigManager::getString(ConfigManager::KEY_ASSISTANT_ROLE, DEFAULT_ASSISTANT_ROLE);
  // Voice gender: "" (default voice) is the shipped behavior.
  s_ttsVoiceType = ConfigManager::getString(ConfigManager::KEY_TTS_VOICE_TYPE, "");
  if (s_ttsVoiceType != "male" && s_ttsVoiceType != "female") s_ttsVoiceType = "";
  // Sanitize stale/invalid NVS values (cap lengths; a missing name falls back
  // to the default so the assistant never introduces itself as empty).
  s_assistantName.trim(); s_assistantRole.trim();
  if (s_assistantName.length() > 60) s_assistantName = s_assistantName.substring(0, 60);
  if (s_assistantRole.length() > 1200) s_assistantRole = s_assistantRole.substring(0, 1200);
  if (s_assistantName.length() == 0) s_assistantName = DEFAULT_ASSISTANT_NAME;
  {
    // Supported AI spoken-language codes (mirror the dashboard's Spoken
    // Language list and buildSystemPrompt()'s name table). Unknown legacy
    // values (e.g. the old Device Settings languages ta/te/… as plain codes
    // vs this list) start with the compiled default instead of guessing.
    static const char *const AI_LANGUAGES[] = {
      "en", "hi", "ur", "bn", "ta", "te", "mr", "gu", "pa", "kn", "ml", "es", "fr", "ar",
    };
    bool known = false;
    for (const char *code : AI_LANGUAGES) {
      if (s_language == code) { known = true; break; }
    }
    if (!known) {
      LOG_W(LOG_TAG_MAIN, "Stored language '%s' not supported for AI prompts — using 'en'", s_language.c_str());
      s_language = "en";
    }
  }
  s_timezone = ConfigManager::getString(ConfigManager::KEY_TIMEZONE, DEFAULT_TIMEZONE);
  s_playbackMode = ConfigManager::getString(ConfigManager::KEY_PLAYBACK_MODE, "single");
  s_wakeSensitivity = ConfigManager::getInt(ConfigManager::KEY_WAKE_SENS, VAD_AMPLITUDE_THRESHOLD);
  s_sleepTimer = ConfigManager::getInt(ConfigManager::KEY_SLEEP_TIMER, 0);
  s_autoShutdown = ConfigManager::getInt(ConfigManager::KEY_AUTO_SHUTDOWN, 0);
  s_aiProvider = ConfigManager::getString(ConfigManager::KEY_AI_PROVIDER, "local");
  s_aiEndpoint = ConfigManager::getString(ConfigManager::KEY_AI_ENDPOINT, DEFAULT_AI_ENDPOINT);
  s_sttProvider = ConfigManager::getString(ConfigManager::KEY_STT_PROVIDER, "local");
  s_ttsProvider = ConfigManager::getString(ConfigManager::KEY_TTS_PROVIDER, "local");
  s_recAutoMode = ConfigManager::getBool(ConfigManager::KEY_REC_AUTO_MODE, false);
  s_reminderVoiceMode = ConfigManager::getString(ConfigManager::KEY_REM_VOICE_MODE, "chime");
  if (s_reminderVoiceMode != "chime" && s_reminderVoiceMode != "spoken") {
    s_reminderVoiceMode = "chime";  // sanitize stale/invalid NVS values
  }

  applyAll();
  LOG_I(LOG_TAG_MAIN, "SettingsManager initialized (vol=%d, bright=%d, lang=%s)",
    s_volume, s_brightness, s_language.c_str());
  return true;
}

void SettingsManager::applyAll() {
  AudioManager::setVolume(s_volume);
  DisplayManager::setBrightness(s_brightness);
  // SpeechManager::setWakeSensitivity(s_wakeSensitivity);  // TODO: add to SpeechManager
  TimeUtils::setTimezone(s_timezone);
}

// ─── Setters ─────────────────────────────────────────────────────────────────

void SettingsManager::setVolume(int volume) {
  s_volume = constrain(volume, 0, 21);
  ConfigManager::setInt(ConfigManager::KEY_VOLUME, s_volume);
  if (!s_applyingRemote) {
    s_volumeDirty = true;         // device-initiated → report up
    s_volumeLocalAtMs = millis(); // open the remote-echo grace window
  }
  AudioManager::setVolume(s_volume);
  EventBus::publish(EventTopic::SettingsChanged);
  LOG_I(LOG_TAG_MAIN, "Volume set to %d", s_volume);
}

void SettingsManager::setBrightness(int brightness) {
  s_brightness = constrain(brightness, 0, 100);
  ConfigManager::setInt(ConfigManager::KEY_BRIGHTNESS, s_brightness);
  if (!s_applyingRemote) {
    s_brightnessDirty = true;         // device-initiated → report up
    s_brightnessLocalAtMs = millis(); // open the remote-echo grace window
  }
  DisplayManager::setBrightness(s_brightness);
  EventBus::publish(EventTopic::SettingsChanged);
  LOG_I(LOG_TAG_MAIN, "Brightness set to %d", s_brightness);
}

void SettingsManager::setLanguage(const String &language) {
  s_language = language;
  ConfigManager::setString(ConfigManager::KEY_LANGUAGE, s_language);
  EventBus::publish(EventTopic::SettingsChanged);
}

// Per-device AI assistant identity (dashboard → AI Assistant Settings). Both
// persist to NVS like every other setting, so they are re-applied after a
// reboot (the firmware prompt builder reads the getters — no compile-time
// user data anywhere).
void SettingsManager::setAssistantName(const String &name) {
  String trimmed = name;
  trimmed.trim();
  if (trimmed.length() > 60) trimmed = trimmed.substring(0, 60);
  if (trimmed.length() == 0) trimmed = DEFAULT_ASSISTANT_NAME;  // never empty
  if (trimmed == s_assistantName) return;
  s_assistantName = trimmed;
  ConfigManager::setString(ConfigManager::KEY_ASSISTANT_NAME, s_assistantName);
  EventBus::publish(EventTopic::SettingsChanged);
  LOG_I(LOG_TAG_MAIN, "Assistant name set to '%s'", s_assistantName.c_str());
}

void SettingsManager::setTtsVoiceType(const String &type) {
  // "" (empty) clears the selection → provider default voice. Anything
  // other than male/female/"" is ignored rather than guessed.
  String trimmed = type;
  trimmed.trim();
  if (trimmed != "male" && trimmed != "female") trimmed = "";
  if (trimmed == s_ttsVoiceType) return;
  s_ttsVoiceType = trimmed;
  ConfigManager::setString(ConfigManager::KEY_TTS_VOICE_TYPE, s_ttsVoiceType);
  EventBus::publish(EventTopic::SettingsChanged);
  LOG_I(LOG_TAG_MAIN, "TTS voice type set to '%s'", s_ttsVoiceType.c_str());
}

void SettingsManager::setAssistantRole(const String &role) {
  // Empty string is VALID here: it clears the custom personality and the
  // firmware falls back to its compiled default (the dashboard's "reset" path).
  String trimmed = role;
  trimmed.trim();
  if (trimmed.length() > 1200) trimmed = trimmed.substring(0, 1200);
  if (trimmed == s_assistantRole) return;
  s_assistantRole = trimmed;
  ConfigManager::setString(ConfigManager::KEY_ASSISTANT_ROLE, s_assistantRole);
  EventBus::publish(EventTopic::SettingsChanged);
  LOG_I(LOG_TAG_MAIN, "Assistant role set (%u chars)", (unsigned)s_assistantRole.length());
}

void SettingsManager::setTimezone(const String &timezone) {
  s_timezone = timezone;
  ConfigManager::setString(ConfigManager::KEY_TIMEZONE, s_timezone);
  TimeUtils::setTimezone(s_timezone);
  EventBus::publish(EventTopic::SettingsChanged);
}

void SettingsManager::setPlaybackMode(const String &mode) {
  s_playbackMode = mode;
  ConfigManager::setString(ConfigManager::KEY_PLAYBACK_MODE, s_playbackMode);
  EventBus::publish(EventTopic::SettingsChanged);
}

void SettingsManager::setWakeSensitivity(int sensitivity) {
  s_wakeSensitivity = constrain(sensitivity, 100, 2000);
  ConfigManager::setInt(ConfigManager::KEY_WAKE_SENS, s_wakeSensitivity);
  // SpeechManager::setWakeSensitivity(s_wakeSensitivity);  // TODO
  EventBus::publish(EventTopic::SettingsChanged);
}

void SettingsManager::setSleepTimer(int minutes) {
  s_sleepTimer = constrain(minutes, 0, 1440);
  ConfigManager::setInt(ConfigManager::KEY_SLEEP_TIMER, s_sleepTimer);
  EventBus::publish(EventTopic::SettingsChanged);
}

void SettingsManager::setAutoShutdown(int minutes) {
  s_autoShutdown = constrain(minutes, 0, 1440);
  ConfigManager::setInt(ConfigManager::KEY_AUTO_SHUTDOWN, s_autoShutdown);
  EventBus::publish(EventTopic::SettingsChanged);
}

void SettingsManager::setAiProvider(const String &provider) {
  s_aiProvider = provider;
  ConfigManager::setString(ConfigManager::KEY_AI_PROVIDER, s_aiProvider);
  EventBus::publish(EventTopic::SettingsChanged);
}

void SettingsManager::setAiEndpoint(const String &endpoint) {
  s_aiEndpoint = endpoint;
  ConfigManager::setString(ConfigManager::KEY_AI_ENDPOINT, s_aiEndpoint);
  EventBus::publish(EventTopic::SettingsChanged);
}

void SettingsManager::setSttProvider(const String &provider) {
  s_sttProvider = provider;
  ConfigManager::setString(ConfigManager::KEY_STT_PROVIDER, s_sttProvider);
  EventBus::publish(EventTopic::SettingsChanged);
}

void SettingsManager::setTtsProvider(const String &provider) {
  s_ttsProvider = provider;
  ConfigManager::setString(ConfigManager::KEY_TTS_PROVIDER, s_ttsProvider);
  EventBus::publish(EventTopic::SettingsChanged);
}

void SettingsManager::setRecAutoMode(bool autoMode) {
  s_recAutoMode = autoMode;
  ConfigManager::setBool(ConfigManager::KEY_REC_AUTO_MODE, s_recAutoMode);
  EventBus::publish(EventTopic::SettingsChanged);
}

// ─── Getters ─────────────────────────────────────────────────────────────────

int SettingsManager::getVolume() { return s_volume; }
int SettingsManager::getBrightness() { return s_brightness; }
String SettingsManager::getLanguage() { return s_language; }
String SettingsManager::getAssistantName() { return s_assistantName; }
String SettingsManager::getAssistantRole() { return s_assistantRole; }
String SettingsManager::getTtsVoiceType() { return s_ttsVoiceType; }

String SettingsManager::getTtsVoice() {
  // Only the Groq Orpheus English model has a published, verified voice list
  // (autumn/diana/hannah female; austin/daniel/troy male). For any other
  // configured TTS model we keep the current default voice instead of
  // guessing provider-specific IDs — BirdBench voice names are per-model.
  String model = ConfigManager::getString(ConfigManager::KEY_TTS_MODEL, GROQ_TTS_MODEL);
  if (model.length() > 0 && model != GROQ_TTS_MODEL) return GROQ_TTS_VOICE;
  if (s_ttsVoiceType == "male") return TTS_VOICE_MALE;
  if (s_ttsVoiceType == "female") return TTS_VOICE_FEMALE;
  return GROQ_TTS_VOICE;
}
String SettingsManager::getTimezone() { return s_timezone; }
String SettingsManager::getPlaybackMode() { return s_playbackMode; }
int SettingsManager::getWakeSensitivity() { return s_wakeSensitivity; }
int SettingsManager::getSleepTimer() { return s_sleepTimer; }
int SettingsManager::getAutoShutdown() { return s_autoShutdown; }
String SettingsManager::getAiProvider() { return s_aiProvider; }
String SettingsManager::getAiEndpoint() { return s_aiEndpoint; }
String SettingsManager::getSttProvider() { return s_sttProvider; }
String SettingsManager::getTtsProvider() { return s_ttsProvider; }
bool SettingsManager::getRecAutoMode() { return s_recAutoMode; }

void SettingsManager::setReminderVoiceMode(const String &mode) {
  // Only the two defined modes are ever stored; anything else falls back to
  // the chime so a malformed dashboard payload cannot silence reminders.
  String next = (mode == "spoken") ? "spoken" : "chime";
  if (next == s_reminderVoiceMode) return;  // unchanged — skip NVS write
  s_reminderVoiceMode = next;
  ConfigManager::setString(ConfigManager::KEY_REM_VOICE_MODE, s_reminderVoiceMode);
  EventBus::publish(EventTopic::SettingsChanged);
  LOG_I(LOG_TAG_MAIN, "Reminder voice mode set to '%s'", s_reminderVoiceMode.c_str());
}

String SettingsManager::getReminderVoiceMode() { return s_reminderVoiceMode; }

// ─── JSON apply ──────────────────────────────────────────────────────────────
// Applies settings delivered from the backend (MQTT cmd/settings or the
// heartbeat response). Only fields present in the JSON are applied, and only
// when the value actually changed — this avoids needless NVS writes (wear)
// and event spam on every heartbeat.

/**
 * Map a small set of common IANA zone names (used by the dashboard) to a
 * numeric UTC offset in hours, matching what TimeUtils::setTimezone expects
 * (e.g. "5.5"). Returns false for unknown names so the caller can skip
 * applying the timezone and keep the device's working offset.
 */
static bool tzOffsetForName(const String &name, float &out) {
  if (name == "Asia/Kolkata" || name == "Asia/Calcutta") { out = 5.5f; return true; }
  if (name == "Asia/Dubai") { out = 4.0f; return true; }
  if (name == "Asia/Singapore" || name == "Asia/Kuala_Lumpur") { out = 8.0f; return true; }
  if (name == "Asia/Hong_Kong" || name == "Asia/Shanghai") { out = 8.0f; return true; }
  if (name == "Asia/Tokyo") { out = 9.0f; return true; }
  if (name == "Europe/London" || name == "UTC") { out = 0.0f; return true; }
  if (name == "Europe/Paris" || name == "Europe/Berlin") { out = 1.0f; return true; }
  if (name == "America/New_York") { out = -5.0f; return true; }
  if (name == "America/Chicago") { out = -6.0f; return true; }
  if (name == "America/Denver") { out = -7.0f; return true; }
  if (name == "America/Los_Angeles") { out = -8.0f; return true; }
  return false;
}

void SettingsManager::applyFromJson(const String &json) {
  s_applyingRemote = true;  // suppress local-change latching while applying
  JsonDocument doc;
  if (!JsonUtils::parse(json, doc)) {
    LOG_W(LOG_TAG_MAIN, "Settings JSON parse failed (%d bytes)", json.length());
    s_applyingRemote = false;
    return;
  }

  JsonObject obj = doc.as<JsonObject>();
  if (obj.isNull()) {
    LOG_W(LOG_TAG_MAIN, "Settings JSON is not an object");
    s_applyingRemote = false;
    return;
  }

  // Volume/brightness respect the local-change grace period: right after a
  // voice command, the backend's echo still carries the STALE value (the
  // device's report has not been persisted yet — or the backend predates the
  // report fields), so applying it would visibly undo the child's choice
  // (field bug: voice-set 10 → back to 21 during playback).
  if (obj["volume"].is<int>()) {
    int v = obj["volume"].as<int>();
    if (v != s_volume) {
      if (volumeInGracePeriod()) {
        LOG_I(LOG_TAG_MAIN, "Remote volume %d skipped (local grace %lus)",
              v, (unsigned long)(LOCAL_SETTINGS_GRACE_MS / 1000));
      } else {
        setVolume(v);
      }
    }
  }
  if (obj["brightness"].is<int>()) {
    int b = obj["brightness"].as<int>();
    if (b != s_brightness) {
      if (brightnessInGracePeriod()) {
        LOG_I(LOG_TAG_MAIN, "Remote brightness %d skipped (local grace %lus)",
              b, (unsigned long)(LOCAL_SETTINGS_GRACE_MS / 1000));
      } else {
        setBrightness(b);
      }
    }
  }
  if (obj["language"].is<const char *>()) {
    String lang = obj["language"].as<const char *>();
    if (lang != s_language) setLanguage(lang);
  }
  // Per-device AI assistant identity. Missing keys = keep whatever is stored
  // (a partial settings payload must never wipe the device's personality).
  if (obj["assistantName"].is<const char *>()) {
    setAssistantName(obj["assistantName"].as<const char *>());
  }
  if (obj["assistantRole"].is<const char *>()) {
    setAssistantRole(obj["assistantRole"].as<const char *>());
  }
  // Per-device TTS voice gender; absent/unknown = keep the stored value (a
  // partial payload must never silently reset the voice selection).
  if (obj["voiceType"].is<const char *>()) {
    setTtsVoiceType(obj["voiceType"].as<const char *>());
  }
  if (obj["timezone"].is<const char *>()) {
    String tz = obj["timezone"].as<const char *>();
    // The dashboard sends IANA names ("Asia/Kolkata"); the device stores a
    // numeric UTC offset. Accept both — unknown names are skipped so a
    // working offset is never corrupted.
    float offset = 0.0f;
    bool applied = false;
    if (tz.length() > 0 && (tz[0] == '-' || tz[0] == '+' ||
                            (tz[0] >= '0' && tz[0] <= '9'))) {
      offset = tz.toFloat();   // numeric offset like "5.5" or "-4"
      applied = true;
    } else {
      applied = tzOffsetForName(tz, offset);
    }
    if (applied) {
      String offsetStr = String(offset, 1);
      if (offsetStr != s_timezone) setTimezone(offsetStr);
    } else {
      LOG_W(LOG_TAG_MAIN, "Unknown timezone '%s' — keeping current offset", tz.c_str());
    }
  }
  if (obj["playbackMode"].is<const char *>()) {
    String mode = obj["playbackMode"].as<const char *>();
    if (mode != s_playbackMode) setPlaybackMode(mode);
  }
  if (obj["wakeSensitivity"].is<int>()) {
    int w = obj["wakeSensitivity"].as<int>();
    if (w != s_wakeSensitivity) setWakeSensitivity(w);
  }
  if (obj["sleepTimerMin"].is<int>()) {
    int st = obj["sleepTimerMin"].as<int>();
    if (st != s_sleepTimer) setSleepTimer(st);
  }
  if (obj["autoShutdownMin"].is<int>()) {
    int as = obj["autoShutdownMin"].as<int>();
    if (as != s_autoShutdown) setAutoShutdown(as);
  }
  if (obj["reminderVoiceMode"].is<const char *>()) {
    String vm = obj["reminderVoiceMode"].as<const char *>();
    if (vm != s_reminderVoiceMode) setReminderVoiceMode(vm);
  }

  s_applyingRemote = false;
  LOG_I(LOG_TAG_MAIN, "Settings applied from JSON");
}
