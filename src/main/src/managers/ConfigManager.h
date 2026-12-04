/**
 * ConfigManager.h — NVS-backed persistent configuration.
 * See: docs/FIRMWARE_DESIGN.md §4.1
 *
 * Storage: NVS namespace "kids_cfg".
 * Security: secrets stored in NVS; never printed.
 */
#pragma once

#include <Arduino.h>
#include "src/config/defaults.h"

class ConfigManager {
public:
  /**
   * Initialize NVS. Must be called before any get/set.
   * Returns false if NVS cannot be opened.
   */
  static bool begin();

  // ─── Typed getters ────────────────────────────────────────────────────────
  static String getString(const char *key, const String &defaultValue = "");
  static int    getInt(const char *key, int defaultValue = 0);
  static bool   getBool(const char *key, bool defaultValue = false);
  static float  getFloat(const char *key, float defaultValue = 0.0f);

  // ─── Typed setters ────────────────────────────────────────────────────────
  static bool setString(const char *key, const String &value);
  static bool setInt(const char *key, int value);
  static bool setBool(const char *key, bool value);
  static bool setFloat(const char *key, float value);

  // ─── Misc ─────────────────────────────────────────────────────────────────
  static bool remove(const char *key);
  static bool hasKey(const char *key);
  static void factoryReset();

  // ─── Config key constants ─────────────────────────────────────────────────
  static constexpr const char *KEY_WIFI_SSID      = "wifi_ssid";
  static constexpr const char *KEY_WIFI_PASS      = "wifi_pass";
  static constexpr const char *KEY_DEVICE_ID     = "device_id";
  static constexpr const char *KEY_DEVICE_NAME   = "device_name";
#if (HEY_NONU_ENV == ENV_LOCAL)
  static constexpr const char *KEY_PAIR_TOKEN    = "pair_tok_loc";
  static constexpr const char *KEY_PAIRED        = "paired_loc";
#else
  static constexpr const char *KEY_PAIR_TOKEN    = "pair_token";
  static constexpr const char *KEY_PAIRED        = "paired";
#endif
  static constexpr const char *KEY_BACKEND_URL   = "backend_url";
  static constexpr const char *KEY_MQTT_HOST     = "mqtt_host";
  static constexpr const char *KEY_MQTT_PORT     = "mqtt_port";
  static constexpr const char *KEY_AI_PROVIDER   = "ai_provider";
  static constexpr const char *KEY_AI_API_KEY    = "ai_api_key";
  static constexpr const char *KEY_AI_ENDPOINT   = "ai_endpoint";
  static constexpr const char *KEY_AI_MODEL      = "ai_model";
  static constexpr const char *KEY_STT_MODEL     = "stt_model";
  static constexpr const char *KEY_TTS_MODEL     = "tts_model";
  // Per-device TTS voice gender ("male" | "female" | "" = default voice).
  // Mapped to the provider's voice IDs at speech time (SettingsManager::getTtsVoice).
  static constexpr const char *KEY_TTS_VOICE_TYPE = "tts_voice_type";
  static constexpr const char *KEY_STT_PROVIDER  = "stt_provider";
  static constexpr const char *KEY_TTS_PROVIDER  = "tts_provider";
  static constexpr const char *KEY_VOLUME        = "volume";
  static constexpr const char *KEY_BRIGHTNESS    = "brightness";
  static constexpr const char *KEY_LANGUAGE      = "language";
  // Per-device AI assistant identity (dashboard → AI Assistant Settings →
  // heartbeat → NVS). The LLM system prompt is composed from these.
  static constexpr const char *KEY_ASSISTANT_NAME = "ai_assistant_name";
  static constexpr const char *KEY_ASSISTANT_ROLE = "ai_assistant_role";
  static constexpr const char *KEY_TIMEZONE      = "timezone";
  static constexpr const char *KEY_TZ_OFFSET     = "tz_offset";
  static constexpr const char *KEY_PLAYBACK_MODE = "playback_mode";
  static constexpr const char *KEY_WAKE_SENS     = "wake_sens";
  static constexpr const char *KEY_SLEEP_TIMER   = "sleep_timer";
  static constexpr const char *KEY_AUTO_SHUTDOWN = "auto_shutdown";
  static constexpr const char *KEY_REM_VOICE_MODE = "rem_voice_mode";  // chime|spoken
  static constexpr const char *KEY_FW_VERSION    = "fw_version";
  static constexpr const char *KEY_REC_AUTO_MODE = "rec_auto_mode";

private:
  static bool s_initialized;
};
