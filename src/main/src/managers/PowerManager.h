/**
 * PowerManager.h — Lightweight power-saving: dims the display backlight when
 * the device is idle and restores it instantly on any activity.
 *
 * Scope is intentionally minimal: ONLY the display backlight is affected.
 * Wi-Fi, background tasks, MQTT, and audio are never touched — no light/deep
 * sleep, no task suspension.
 *
 * Design:
 *  - Entering Power Saving Mode is driven by a cheap millis() check in the
 *    main loop (PowerManager::tick()) — no busy polling.
 *  - Exiting is fully event-driven: the manager subscribes to activity events
 *    (BOOT button, playback start, schedule trigger, voice intent, settings,
 *    cloud commands) and wakes instantly via notifyActivity().
 *
 * Future low-power features (display sleep, light/deep sleep) can be added
 * here without touching any call sites.
 */
#pragma once

#include <Arduino.h>

class PowerManager {
public:
  /** Idle threshold before dimming (10 minutes). */
  static const unsigned long IDLE_TIMEOUT_MS = 10UL * 60UL * 1000UL;

  /** Backlight level (%) while in Power Saving Mode. */
  static const int POWER_SAVE_BRIGHTNESS = 10;

  /** Initialize the idle clock and subscribe to activity events. */
  static void begin();

  /** Called from the main loop — checks the idle timeout (non-blocking). */
  static void tick();

  /**
   * Record user/device activity. Resets the idle clock and instantly exits
   * Power Saving Mode if active. Safe to call from any task.
   */
  static void notifyActivity();

  /** True while the display is dimmed. */
  static bool isPowerSaving();

private:
  static void enterPowerSave();
  static void exitPowerSave();

  static volatile bool s_powerSaving;
  static volatile unsigned long s_lastActivityMs;
  static volatile int s_normalBrightness;
};
