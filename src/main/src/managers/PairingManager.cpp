/**
 * PairingManager.cpp — Device pairing via OTP.
 * See: docs/FIRMWARE_DESIGN.md §4.3, docs/SECURITY.md
 */
#include "PairingManager.h"
#include "ConfigManager.h"
#include "EventBus.h"
#include "src/config/defaults.h"
#include "src/utils/logger.h"

#include <esp_system.h>
#include <esp_mac.h>   // esp_read_mac, ESP_MAC_WIFI_STA (ESP32 core 3.x)

String PairingManager::s_deviceId = "";
String PairingManager::s_deviceName = "";
String PairingManager::s_otp = "";
unsigned long PairingManager::s_otpGeneratedAt = 0;

void PairingManager::begin() {
  // Generate or load device ID
  s_deviceId = ConfigManager::getString(ConfigManager::KEY_DEVICE_ID);
  if (s_deviceId.length() == 0) {
    s_deviceId = generateDeviceId();
    ConfigManager::setString(ConfigManager::KEY_DEVICE_ID, s_deviceId);
    LOG_I(LOG_TAG_PAIR, "Generated new device ID: %s", s_deviceId.c_str());
  }

  // Load or generate device name
  s_deviceName = ConfigManager::getString(ConfigManager::KEY_DEVICE_NAME);
  if (s_deviceName.length() == 0) {
    s_deviceName = String(DEVICE_NAME_PREFIX) + "-" + s_deviceId.substring(s_deviceId.length() - 4);
    ConfigManager::setString(ConfigManager::KEY_DEVICE_NAME, s_deviceName);
  }

  LOG_I(LOG_TAG_PAIR, "Device: %s (ID: %s, paired: %s)",
    s_deviceName.c_str(), s_deviceId.c_str(),
    isPaired() ? "yes" : "no");
}

bool PairingManager::isPaired() {
  return ConfigManager::getBool(ConfigManager::KEY_PAIRED, false);
}

void PairingManager::startPairing() {
  s_otp = generateOTP();
  s_otpGeneratedAt = millis();

  LOG_I(LOG_TAG_PAIR, "Pairing started — OTP: %s (valid %lu min)",
    s_otp.c_str(), PAIRING_OTP_TTL_MS / 60000);

  EventBus::publish(EventTopic::PairingStart);
}

String PairingManager::getCurrentOTP() {
  if (!isOTPValid()) return "";
  return s_otp;
}

bool PairingManager::isOTPValid() {
  if (s_otp.length() == 0) return false;
  return (millis() - s_otpGeneratedAt) < PAIRING_OTP_TTL_MS;
}

String PairingManager::getDeviceId() {
  return s_deviceId;
}

String PairingManager::getDeviceName() {
  return s_deviceName;
}

void PairingManager::completePairing(const String &deviceToken) {
  ConfigManager::setString(ConfigManager::KEY_PAIR_TOKEN, deviceToken);
  ConfigManager::setBool(ConfigManager::KEY_PAIRED, true);

  LOG_I(LOG_TAG_PAIR, "Pairing complete! Device token stored.");

  s_otp = "";  // Clear OTP
  EventBus::publish(EventTopic::PairingSuccess);
}

void PairingManager::reset() {
  ConfigManager::remove(ConfigManager::KEY_PAIR_TOKEN);
  ConfigManager::setBool(ConfigManager::KEY_PAIRED, false);
  s_otp = "";

  LOG_W(LOG_TAG_PAIR, "Pairing reset — device unpaired");
  EventBus::publish(EventTopic::PairingFail);
}

String PairingManager::generateDeviceId() {
  // Derive from MAC address: KIDS-<last6hex>
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);

  char buf[16];
  snprintf(buf, sizeof(buf), "%s-%02X%02X%02X",
    DEVICE_ID_PREFIX, mac[3], mac[4], mac[5]);
  return String(buf);
}

String PairingManager::generateOTP() {
  // 6-digit cryptographically random OTP
  char buf[PAIRING_OTP_LENGTH + 1];
  for (int i = 0; i < PAIRING_OTP_LENGTH; i++) {
    buf[i] = '0' + (esp_random() % 10);
  }
  buf[PAIRING_OTP_LENGTH] = '\0';
  return String(buf);
}
