/**
 * logger.h — Tagged serial logging with compile-time level filtering.
 * See: docs/FIRMWARE_DESIGN.md §4.18
 *
 * IMPORTANT: Never log secrets (passwords, tokens, API keys).
 */
#pragma once

#include <Arduino.h>
#include "src/config/build_flags.h"

// ─── Log levels ──────────────────────────────────────────────────────────────
#define LOG_LEVEL_NONE  0
#define LOG_LEVEL_ERROR 1
#define LOG_LEVEL_WARN  2
#define LOG_LEVEL_INFO  3
#define LOG_LEVEL_DEBUG 4

#define ACTIVE_LOG_LEVEL CONFIG_LOG_LEVEL

// ─── Macros ──────────────────────────────────────────────────────────────────
#define LOG_E(tag, fmt, ...) \
  do { \
    if (ACTIVE_LOG_LEVEL >= LOG_LEVEL_ERROR) { \
      Serial.printf("[E][%s] " fmt "\n", tag, ##__VA_ARGS__); \
    } \
  } while (0)

#define LOG_W(tag, fmt, ...) \
  do { \
    if (ACTIVE_LOG_LEVEL >= LOG_LEVEL_WARN) { \
      Serial.printf("[W][%s] " fmt "\n", tag, ##__VA_ARGS__); \
    } \
  } while (0)

#define LOG_I(tag, fmt, ...) \
  do { \
    if (ACTIVE_LOG_LEVEL >= LOG_LEVEL_INFO) { \
      Serial.printf("[I][%s] " fmt "\n", tag, ##__VA_ARGS__); \
    } \
  } while (0)

#define LOG_D(tag, fmt, ...) \
  do { \
    if (ACTIVE_LOG_LEVEL >= LOG_LEVEL_DEBUG) { \
      Serial.printf("[D][%s] " fmt "\n", tag, ##__VA_ARGS__); \
    } \
  } while (0)

// ─── Convenience tags ────────────────────────────────────────────────────────
#define LOG_TAG_MAIN     "MAIN"
#define LOG_TAG_CONFIG   "CONFIG"
#define LOG_TAG_WIFI     "WIFI"
#define LOG_TAG_PAIR     "PAIR"
#define LOG_TAG_OTP      "OTP"
#define LOG_TAG_DISPLAY  "DISPLAY"
#define LOG_TAG_SD       "SD"
#define LOG_TAG_AUDIO    "AUDIO"
#define LOG_TAG_SPEECH   "SPEECH"
#define LOG_TAG_PLAYBACK "PLAYBACK"
#define LOG_TAG_VOICE    "VOICE"
#define LOG_TAG_API      "API"
#define LOG_TAG_NET      "NET"
#define LOG_TAG_MQTT     "MQTT"
#define LOG_TAG_SCHED    "SCHED"
#define LOG_TAG_AI       "AI"
#define LOG_TAG_ANALYTICS "ANALYTICS"
#define LOG_TAG_SETTINGS "SETTINGS"
#define LOG_TAG_OTA      "OTA"
#define LOG_TAG_NOTIF    "NOTIF"
#define LOG_TAG_BUS      "BUS"
#define LOG_TAG_POWER    "POWER"
