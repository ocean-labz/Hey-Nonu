/**
 * NotificationManager.h — Device-side event notifications.
 * See: docs/FIRMWARE_DESIGN.md §4.17
 *
 * Device-side events (SD full, sync done, errors) → WebApiClient/MQTT →
 * backend Notification Service → parent.
 * Surfaces backend notifications to TFT (brief toast) when relevant.
 */
#pragma once

#include <Arduino.h>

enum class NotificationType {
  SD_FULL,
  SD_REMOVED,
  SYNC_DONE,
  SYNC_FAILED,
  OTA_AVAILABLE,
  OTA_DONE,
  OTA_FAILED,
  PAIRING_REQUEST,
  DEVICE_OFFLINE,
  ERROR,
};

class NotificationManager {
public:
  /** Initialize (subscribes to events). */
  static bool begin();

  /**
   * Send a notification to the backend (via MQTT event/notification).
   * Also shows a brief toast on the TFT.
   */
  static void notify(NotificationType type, const String &message);

  /**
   * Show a brief toast message on the TFT display.
   */
  static void showToast(const String &message);

  /** Convert NotificationType to string for MQTT. */
  static String typeToString(NotificationType type);

private:
  static void onSdFull();
  static void onSdRemoved();
  static void onSyncComplete();
  static void onOtaDone();
  static void onOtaFail();
};
