/**
 * OTAManager.cpp — Firmware over-the-air updates.
 * See: docs/FIRMWARE_DESIGN.md §4.16
 */
#include "OTAManager.h"
#include "ConfigManager.h"
#include "src/config/defaults.h"
#include "src/assets/isrg_root_x1.h"
#include "src/utils/logger.h"
#include "EventBus.h"
#include "WebApiClient.h"
#include "MqttClient.h"

#include <Update.h>
#include <HTTPClient.h>
#include <memory>
#include <WiFi.h>
#include <WiFiClientSecure.h>

// ─── Static members ──────────────────────────────────────────────────────────
OtaState OTAManager::s_state = OtaState::IDLE;
int OTAManager::s_progress = 0;
String OTAManager::s_updateUrl = "";
String OTAManager::s_targetVersion = "";

bool OTAManager::begin() {
  LOG_I(LOG_TAG_MAIN, "OTAManager initialized (current fw: %s)", FW_VERSION);
  return true;
}

bool OTAManager::checkForUpdate() {
  s_state = OtaState::CHECKING;

  String currentVersion = getCurrentVersion();
  String url, version;

  bool available = WebApiClient::checkOtaUpdate(currentVersion, url, version);

  if (!available) {
    s_state = OtaState::IDLE;
    LOG_I(LOG_TAG_MAIN, "No OTA update available");
    return false;
  }

  s_updateUrl = url;
  s_targetVersion = version;
  s_state = OtaState::PENDING;

  LOG_I(LOG_TAG_MAIN, "OTA update available: %s (current: %s)",
    version.c_str(), currentVersion.c_str());

  return true;
}

bool OTAManager::startUpdate(const String &url, const String &version) {
  s_updateUrl = url;
  s_targetVersion = version;
  s_state = OtaState::DOWNLOADING;
  s_progress = 0;

  EventBus::publish(EventTopic::OtaStart);
  MqttClient::publishOtaStatus("downloading", 0);

  LOG_I(LOG_TAG_MAIN, "Starting OTA update: %s", url.c_str());

  // HTTPS-aware transport: firmware can be served from the production
  // backend (https://heynonu.com, CA-pinned) or a LAN backend (plain http).
  // Clients are HEAP-allocated, not stack locals: loopTask's stack is only
  // 8 KB and OTA runs on it — embedding the TLS client on the stack risks
  // the same overflow the media download hit (see HttpConn in
  // WebApiClient.cpp). They are freed AFTER http's destructor has closed
  // the connection, so the HTTPClient never sees a dangling client.
  std::unique_ptr<WiFiClient> plainClient(new WiFiClient());
  std::unique_ptr<WiFiClientSecure> secureClient(new WiFiClientSecure());
  secureClient->setCACert(ISRG_ROOT_X1_PEM);
  secureClient->setHandshakeTimeout(15);
  WiFiClient &transport =
    url.startsWith("https://")
      ? static_cast<WiFiClient &>(*secureClient)
      : static_cast<WiFiClient &>(*plainClient);

  HTTPClient http;
  if (!http.begin(transport, url)) {
    LOG_E(LOG_TAG_MAIN, "OTA: HTTP begin failed");
    s_state = OtaState::FAILED;
    EventBus::publish(EventTopic::OtaFail);
    MqttClient::publishOtaStatus("failed", 0);
    return false;
  }

  int code = http.GET();
  if (code != 200) {
    LOG_E(LOG_TAG_MAIN, "OTA: HTTP GET failed: %d", code);
    http.end();
    s_state = OtaState::FAILED;
    EventBus::publish(EventTopic::OtaFail);
    MqttClient::publishOtaStatus("failed", 0);
    return false;
  }

  int totalSize = http.getSize();
  WiFiClient *stream = http.getStreamPtr();

  if (!Update.begin(totalSize > 0 ? totalSize : UPDATE_SIZE_UNKNOWN)) {
    LOG_E(LOG_TAG_MAIN, "OTA: Update.begin failed");
    http.end();
    s_state = OtaState::FAILED;
    EventBus::publish(EventTopic::OtaFail);
    MqttClient::publishOtaStatus("failed", 0);
    return false;
  }

  // Heap buffer, not stack: loopTask has only 8 KB and OTA runs on it —
  // same overflow the media download hit (see HttpConn in WebApiClient.cpp).
  static const size_t kBufSize = 4096;
  std::unique_ptr<uint8_t[]> buf(new uint8_t[kBufSize]);
  int written = 0;

  while (http.connected() && (totalSize > 0 || totalSize == -1)) {
    size_t avail = stream->available();
    if (avail) {
      int readLen = stream->readBytes(buf.get(), min(avail, (size_t)kBufSize));
      if (Update.write(buf.get(), readLen) != readLen) {
        LOG_E(LOG_TAG_MAIN, "OTA: write failed");
        Update.abort();
        http.end();
        s_state = OtaState::FAILED;
        EventBus::publish(EventTopic::OtaFail);
        MqttClient::publishOtaStatus("failed", s_progress);
        return false;
      }
      written += readLen;
      if (totalSize > 0) {
        totalSize -= readLen;
        setProgress((written * 100) / (written + totalSize));
      }
    } else {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }

  http.end();

  if (!Update.end(true)) {
    LOG_E(LOG_TAG_MAIN, "OTA: Update.end failed");
    s_state = OtaState::FAILED;
    EventBus::publish(EventTopic::OtaFail);
    MqttClient::publishOtaStatus("failed", s_progress);
    return false;
  }

  if (!Update.isFinished()) {
    LOG_E(LOG_TAG_MAIN, "OTA: Update not finished");
    s_state = OtaState::FAILED;
    EventBus::publish(EventTopic::OtaFail);
    MqttClient::publishOtaStatus("failed", s_progress);
    return false;
  }

  s_progress = 100;
  s_state = OtaState::DONE;
  EventBus::publish(EventTopic::OtaDone);
  MqttClient::publishOtaStatus("done", 100);

  LOG_I(LOG_TAG_MAIN, "OTA update complete! Rebooting...");

  // Update firmware version in NVS
  ConfigManager::setString(ConfigManager::KEY_FW_VERSION, s_targetVersion);

  vTaskDelay(pdMS_TO_TICKS(1000));
  ESP.restart();

  return true;
}

OtaState OTAManager::getState() {
  return s_state;
}

int OTAManager::getProgress() {
  return s_progress;
}

String OTAManager::getCurrentVersion() {
  return ConfigManager::getString(ConfigManager::KEY_FW_VERSION, FW_VERSION);
}

void OTAManager::setProgress(int percent) {
  s_progress = constrain(percent, 0, 100);
  publishProgress();
}

void OTAManager::publishProgress() {
  EventBus::publish(EventTopic::OtaProgress, &s_progress);
  MqttClient::publishOtaStatus("downloading", s_progress);
}
