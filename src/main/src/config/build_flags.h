/**
 * build_flags.h — Feature toggles mirrored in build_opt.h (Arduino IDE).
 * See: docs/FIRMWARE_DESIGN.md §1
 */
#pragma once

// ─── AI provider selection ───────────────────────────────────────────────────
#ifndef CONFIG_LOCAL_AI
#define CONFIG_LOCAL_AI 1
#endif

#ifndef CONFIG_CLOUD_AI
#define CONFIG_CLOUD_AI 0
#endif

// ─── MQTT cloud connectivity ─────────────────────────────────────────────────
#ifndef CONFIG_MQTT
#define CONFIG_MQTT 1
#endif

// ─── OTA firmware updates ────────────────────────────────────────────────────
#ifndef CONFIG_OTA
#define CONFIG_OTA 1
#endif

// ─── Compile-time log level (0=none, 1=error, 2=warn, 3=info, 4=debug) ───────
#ifndef CONFIG_LOG_LEVEL
#define CONFIG_LOG_LEVEL 3
#endif
