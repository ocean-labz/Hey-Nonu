/**
 * OTAManager.h — Firmware over-the-air updates.
 * See: docs/FIRMWARE_DESIGN.md §4.16
 *
 * checkForUpdate() → compare fw_version with backend latest.
 * startUpdate(url) → HTTPS download → Update.begin()/write()/end().
 * Report progress via MQTT status/ota.
 * Emits OtaStart/Progress/Done/Fail.
 */
#pragma once

#include <Arduino.h>

enum class OtaState {
  IDLE,
  CHECKING,
  PENDING,
  DOWNLOADING,
  APPLYING,
  DONE,
  FAILED,
};

class OTAManager {
public:
  /** Initialize. */
  static bool begin();

  /** Check for firmware updates via WebApiClient. */
  static bool checkForUpdate();

  /**
   * Start OTA update from the given URL.
   * Downloads firmware binary and writes to flash.
   */
  static bool startUpdate(const String &url, const String &version);

  /** Get current OTA state. */
  static OtaState getState();

  /** Get current progress (0-100). */
  static int getProgress();

  /** Get current firmware version. */
  static String getCurrentVersion();

private:
  static OtaState s_state;
  static int s_progress;
  static String s_updateUrl;
  static String s_targetVersion;

  static void publishProgress();
  static void setProgress(int percent);
};
