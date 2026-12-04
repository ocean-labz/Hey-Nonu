/**
 * PowerManager.cpp — Lightweight power-saving implementation.
 * See: PowerManager.h for design notes.
 */
#include "PowerManager.h"
#include "DisplayManager.h"
#include "AudioManager.h"
#include "EventBus.h"
#include "src/utils/logger.h"

// ─── Static members ──────────────────────────────────────────────────────────
volatile bool PowerManager::s_powerSaving = false;
volatile unsigned long PowerManager::s_lastActivityMs = 0;
volatile int PowerManager::s_normalBrightness = -1;

// ─── Activity events ─────────────────────────────────────────────────────────
// Any of these means the user is engaging with the device (or media is about
// to demand attention), so the display must be bright. The EventBus dispatches
// synchronously on the publisher's task; notifyActivity() only writes a couple
// of volatile fields and (rarely) one LEDC write, so it is safe from any task.
static void onActivityEvent(const void *payload) {
  (void)payload;
  PowerManager::notifyActivity();
}

void PowerManager::begin() {
  s_lastActivityMs = millis();
  s_powerSaving = false;
  s_normalBrightness = -1;

  // BOOT button press (published by SpeechManager on the mic task).
  EventBus::subscribe(EventTopic::ButtonPressed, onActivityEvent);
  // Media playback / scheduling.
  EventBus::subscribe(EventTopic::PlaybackStarted, onActivityEvent);
  EventBus::subscribe(EventTopic::ScheduleTrigger, onActivityEvent);
  EventBus::subscribe(EventTopic::TrackChanged, onActivityEvent);
  // Voice commands and remote (dashboard/MQTT) interaction.
  EventBus::subscribe(EventTopic::VoiceIntent, onActivityEvent);
  EventBus::subscribe(EventTopic::SettingsChanged, onActivityEvent);
  EventBus::subscribe(EventTopic::CommandFromCloud, onActivityEvent);
  // State transitions that change what the display shows (pairing, OTA).
  EventBus::subscribe(EventTopic::PairingSuccess, onActivityEvent);
  EventBus::subscribe(EventTopic::OtaStart, onActivityEvent);

  LOG_I(LOG_TAG_POWER, "PowerManager ready (idle=%lus, dim=%d%%)",
    (unsigned long)(IDLE_TIMEOUT_MS / 1000UL), POWER_SAVE_BRIGHTNESS);
}

void PowerManager::tick() {
  // An active audio session counts as engagement: the screen shows Now Playing
  // with progress and must stay bright. This also recovers instantly if media
  // was resumed (via voice/MQTT, which publish no event) while dimmed.
  if (AudioManager::isRunning()) {
    s_lastActivityMs = millis();
    if (s_powerSaving) exitPowerSave();
    return;
  }

  // Exits are event-driven via notifyActivity() — nothing to poll here.
  if (s_powerSaving) return;

  if ((unsigned long)(millis() - s_lastActivityMs) >= IDLE_TIMEOUT_MS) {
    enterPowerSave();
  }
}

void PowerManager::notifyActivity() {
  s_lastActivityMs = millis();
  if (s_powerSaving) exitPowerSave();
}

bool PowerManager::isPowerSaving() {
  return s_powerSaving;
}

void PowerManager::enterPowerSave() {
  if (s_powerSaving) return;

  // Capture the user's configured brightness so we can restore it exactly on
  // exit (the device's normal level is the dashboard setting, e.g. 80% — not
  // necessarily 100%). The backlight is dimmed, the content stays visible.
  s_normalBrightness = DisplayManager::getBrightness();
  s_powerSaving = true;
  DisplayManager::setBrightness(POWER_SAVE_BRIGHTNESS);

  LOG_I(LOG_TAG_POWER, "Idle %lus — Power Saving ON (backlight %d%%)",
    (unsigned long)(IDLE_TIMEOUT_MS / 1000UL), POWER_SAVE_BRIGHTNESS);
}

void PowerManager::exitPowerSave() {
  if (!s_powerSaving) return;

  s_powerSaving = false;
  int restore = s_normalBrightness != -1 ? s_normalBrightness : 100;
  s_normalBrightness = -1;

  // If the brightness was changed while dimmed (e.g. a dashboard setting via
  // SettingsChanged → notifyActivity), respect the newer value instead of
  // restoring the stale pre-dim capture.
  int current = DisplayManager::getBrightness();
  if (current != POWER_SAVE_BRIGHTNESS) restore = current;

  DisplayManager::setBrightness(restore);

  LOG_I(LOG_TAG_POWER, "Power Saving OFF — backlight restored to %d%%", restore);
}
