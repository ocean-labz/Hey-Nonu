/**
 * NotificationManager.cpp — Device-side event notifications.
 * See: docs/FIRMWARE_DESIGN.md §4.17
 */
#include "NotificationManager.h"
#include "src/utils/logger.h"
#include "EventBus.h"
#include "DisplayManager.h"
#include "MqttClient.h"
#include "WebApiClient.h"

// ─── Static members ──────────────────────────────────────────────────────────

bool NotificationManager::begin() {
  // Subscribe to events that generate notifications
  EventBus::subscribe(EventTopic::SdFull, [](const void *) { onSdFull(); });
  EventBus::subscribe(EventTopic::SdRemoved, [](const void *) { onSdRemoved(); });
  EventBus::subscribe(EventTopic::SyncComplete, [](const void *) { onSyncComplete(); });
  EventBus::subscribe(EventTopic::OtaDone, [](const void *) { onOtaDone(); });
  EventBus::subscribe(EventTopic::OtaFail, [](const void *) { onOtaFail(); });

  LOG_I(LOG_TAG_MAIN, "NotificationManager initialized");
  return true;
}

void NotificationManager::notify(NotificationType type, const String &message) {
  String typeStr = typeToString(type);

  LOG_I(LOG_TAG_MAIN, "Notification: [%s] %s", typeStr.c_str(), message.c_str());

  // Show toast on TFT
  showToast(message);

  // Publish via MQTT
  if (MqttClient::isConnected()) {
    String payload = "{\"type\":\"" + typeStr + "\",\"message\":\"" + message + "\"}";
    // Publish to event/notification topic
    // MqttClient handles the topic prefix
    // TODO: add publishNotification method to MqttClient
  }
}

void NotificationManager::showToast(const String &message) {
  DisplayManager::showToast(message);
}

String NotificationManager::typeToString(NotificationType type) {
  switch (type) {
    case NotificationType::SD_FULL:           return "storage_full";
    case NotificationType::SD_REMOVED:        return "storage_full";
    case NotificationType::SYNC_DONE:         return "sync_done";
    case NotificationType::SYNC_FAILED:       return "sync_done";
    case NotificationType::OTA_AVAILABLE:     return "firmware_available";
    case NotificationType::OTA_DONE:          return "firmware_available";
    case NotificationType::OTA_FAILED:        return "firmware_available";
    case NotificationType::PAIRING_REQUEST:   return "pairing_request";
    case NotificationType::DEVICE_OFFLINE:    return "device_offline";
    case NotificationType::ERROR:             return "device_offline";
    default: return "device_offline";
  }
}

// ─── Event handlers ──────────────────────────────────────────────────────────

void NotificationManager::onSdFull() {
  notify(NotificationType::SD_FULL, "SD card is full. Please remove old media.");
}

void NotificationManager::onSdRemoved() {
  notify(NotificationType::SD_REMOVED, "SD card removed.");
}

void NotificationManager::onSyncComplete() {
  notify(NotificationType::SYNC_DONE, "Media sync complete.");
}

void NotificationManager::onOtaDone() {
  notify(NotificationType::OTA_DONE, "Firmware update complete.");
}

void NotificationManager::onOtaFail() {
  notify(NotificationType::OTA_FAILED, "Firmware update failed.");
}
