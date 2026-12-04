/**
 * MqttClient.cpp — MQTT client for cloud commands + device status.
 * See: docs/FIRMWARE_DESIGN.md §4.11
 */
#include "MqttClient.h"
#include "ConfigManager.h"
#include "ConversationManager.h"
#include "src/config/defaults.h"
#include "src/utils/logger.h"
#include "src/utils/mdns_resolver.h"
#include "EventBus.h"
#include "PlaybackManager.h"
#include "AudioManager.h"
#include "SettingsManager.h"
#include "DisplayManager.h"

// ─── Static members ──────────────────────────────────────────────────────────
WiFiClient MqttClient::s_wifiClient;
PubSubClient MqttClient::s_mqttClient;
String MqttClient::s_deviceId = "";
String MqttClient::s_mqttHost = "";
int MqttClient::s_mqttPort = 1883;
String MqttClient::s_deviceToken = "";
bool MqttClient::s_initialized = false;
unsigned long MqttClient::s_lastReconnectMs = 0;

bool MqttClient::begin() {
  s_deviceId = ConfigManager::getString(ConfigManager::KEY_DEVICE_ID, "");
  s_mqttHost = ConfigManager::getString(ConfigManager::KEY_MQTT_HOST, DEFAULT_MQTT_HOST);
  s_mqttPort = ConfigManager::getInt(ConfigManager::KEY_MQTT_PORT, DEFAULT_MQTT_PORT);
  s_deviceToken = ConfigManager::getString(ConfigManager::KEY_PAIR_TOKEN, "");

  s_mqttClient.setClient(s_wifiClient);
  s_mqttClient.setBufferSize(1024);
  s_mqttClient.setCallback(onMessage);
  s_mqttClient.setKeepAlive(30);

  s_initialized = true;
  LOG_I(LOG_TAG_NET, "MqttClient ready (host=%s:%d, device=%s)",
    s_mqttHost.c_str(), s_mqttPort, s_deviceId.c_str());

  return true;
}

void MqttClient::startTask() {
  xTaskCreatePinnedToCore(
    taskLoop,
    "network",
    TASK_NETWORK_STACK,
    nullptr,
    TASK_NETWORK_PRIORITY,
    nullptr,
    TASK_NETWORK_CORE
  );
  LOG_I(LOG_TAG_NET, "Network task started (stack=%d, core=%d)",
    TASK_NETWORK_STACK, TASK_NETWORK_CORE);
}

void MqttClient::taskLoop(void *params) {
  while (true) {
    loop();
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void MqttClient::loop() {
  if (!s_initialized) return;

  if (!s_mqttClient.connected()) {
    // Quiet-hours: an active Groq conversation turn shares the radio with
    // this socket. A blocking reconnect (mDNS resolve + TCP + MQTT
    // handshake) mid-sentence steals bandwidth and shows up as audio
    // cuts. Reconnects resume as soon as the turn ends.
    if (ConversationManager::isActive()) return;

    unsigned long now = millis();
    if (now - s_lastReconnectMs < 5000) return;  // 5s backoff
    s_lastReconnectMs = now;
    connect();
    return;
  }

  s_mqttClient.loop();
}

bool MqttClient::isConnected() {
  return s_mqttClient.connected();
}

// ─── Connection ──────────────────────────────────────────────────────────────

void MqttClient::connect() {
  // Resolve .local hostnames before connecting: the ESP32 lwIP DNS resolver
  // does NOT resolve `.local` names, so the raw "ai-kids-backend.local" would
  // never connect (WebApiClient does the same via MdnsResolver for HTTP).
  // Re-resolved on every (re)connect attempt so a DHCP IP change heals.
  String host = s_mqttHost;
  if (host.endsWith(".local")) {
    String resolved = MdnsResolver::resolveHost(host);
    if (resolved.length() > 0) {
      host = resolved;
    } else {
      LOG_W(LOG_TAG_NET, "MQTT host %s unresolved — using raw hostname", host.c_str());
    }
  }

  // setServer() feeds the domain/IP used by PubSubClient::connect(). Without
  // it the client would target an empty IP and never reach the broker.
  s_mqttClient.setServer(host.c_str(), s_mqttPort);
  LOG_I(LOG_TAG_NET, "Connecting to MQTT %s:%d...", host.c_str(), s_mqttPort);

  // LWT: status/offline
  String willTopic = topicFor("status/offline");
  String willPayload = "{\"deviceId\":\"" + s_deviceId + "\",\"online\":false}";

  bool ok = s_mqttClient.connect(
    s_deviceId.c_str(),
    s_deviceId.c_str(),     // username = deviceId
    s_deviceToken.c_str(),  // password = device token
    willTopic.c_str(),
    1,                      // QoS 1
    true,                   // retain
    willPayload.c_str()
  );

  if (!ok) {
    LOG_W(LOG_TAG_NET, "MQTT connect failed (state=%d)", s_mqttClient.state());
    return;
  }

  LOG_I(LOG_TAG_NET, "MQTT connected");

  // Subscribe to command topics
  String cmdTopics[] = {"cmd/play", "cmd/stop", "cmd/volume", "cmd/sync",
                        "cmd/schedule", "cmd/ota", "cmd/settings", "cmd/tts",
                        "cmd/testSound"};
  for (const auto &t : cmdTopics) {
    String topic = topicFor(t);
    s_mqttClient.subscribe(topic.c_str(), 1);
    LOG_D(LOG_TAG_NET, "Subscribed: %s", topic.c_str());
  }

  // Publish online status
  publishOnline();
}

// ─── Message handling ────────────────────────────────────────────────────────

void MqttClient::onMessage(char *topic, byte *payload, unsigned int length) {
  String topicStr(topic);
  String payloadStr;
  payloadStr.reserve(length);
  for (unsigned int i = 0; i < length; i++) {
    payloadStr += (char)payload[i];
  }

  LOG_D(LOG_TAG_NET, "MQTT msg: %s = %s", topicStr.c_str(), payloadStr.c_str());

  // Extract command from topic: d/<deviceId>/cmd/<command>
  int cmdIdx = topicStr.indexOf("/cmd/");
  if (cmdIdx < 0) return;
  String cmd = topicStr.substring(cmdIdx + 5);

  handleCommand(cmd, payloadStr);
}

void MqttClient::handleCommand(const String &cmd, const String &payload) {
  // Publish as cloud command event for main loop to handle
  String combined = cmd + ":" + payload;
  EventBus::publish(EventTopic::CommandFromCloud, &combined);

  if (cmd == "play") {
    // Extract media name from payload
    int nameIdx = payload.indexOf("\"name\":\"");
    if (nameIdx >= 0) {
      int start = nameIdx + 8;
      int end = payload.indexOf('"', start);
      String name = payload.substring(start, end);
      PlaybackManager::playByName(name);
    }
  } else if (cmd == "stop") {
    PlaybackManager::stop();
  } else if (cmd == "volume") {
    // Persist + apply (SettingsManager writes NVS and drives AudioManager);
    // PlaybackManager::setVolume only touched the running pipeline and never
    // survived a reboot.
    int volIdx = payload.indexOf("\"volume\":");
    if (volIdx >= 0) {
      int start = volIdx + 9;
      int end = payload.indexOf('}', start);
      int vol = payload.substring(start, end).toInt();
      // Same grace rule as the heartbeat echo (SettingsManager::applyFromJson):
      // a live dashboard push right after a voice command carries the stale
      // value and must not undo the child's choice.
      if (SettingsManager::volumeInGracePeriod()) {
        LOG_I(LOG_TAG_NET, "Dashboard volume %d skipped (local grace active)", vol);
      } else {
        SettingsManager::setVolume(vol);
        DisplayManager::showToast("Volume: " + String(SettingsManager::getVolume()));
      }
    }
  } else if (cmd == "testSound" || cmd == "preview") {
    // Dashboard "Test Sound" button — short preview at the current volume.
    // Plays only when the audio pipeline is idle (never interrupts media).
    LOG_I(LOG_TAG_NET, "Test sound command received");
    AudioManager::playTestSound();
  } else if (cmd == "tts") {
    // Extract text and trigger TTS via SpeechManager
    int textIdx = payload.indexOf("\"text\":\"");
    if (textIdx >= 0) {
      int start = textIdx + 8;
      int end = payload.indexOf('"', start);
      String text = payload.substring(start, end);
      // SpeechManager::synthesizeSpeech(text) → play
      LOG_I(LOG_TAG_NET, "TTS command: %s", text.c_str());
    }
  } else if (cmd == "sync") {
    LOG_I(LOG_TAG_NET, "Sync command received");
    EventBus::publish(EventTopic::SyncManifest);
  } else if (cmd == "ota") {
    LOG_I(LOG_TAG_NET, "OTA command received");
    EventBus::publish(EventTopic::OtaStart);
  } else if (cmd == "settings") {
    // Apply the settings payload (persists to NVS + applies to hardware).
    LOG_I(LOG_TAG_NET, "Settings command received (%d bytes)", payload.length());
    SettingsManager::applyFromJson(payload);
  } else if (cmd == "schedule") {
    LOG_I(LOG_TAG_NET, "Schedule command received");
  } else {
    LOG_W(LOG_TAG_NET, "Unknown command: %s", cmd.c_str());
  }
}

// ─── Publishing ──────────────────────────────────────────────────────────────

String MqttClient::topicFor(const String &suffix) {
  return "d/" + s_deviceId + "/" + suffix;
}

void MqttClient::publishOnline() {
  String topic = topicFor("status/online");
  String payload = "{\"deviceId\":\"" + s_deviceId + "\",\"online\":true,\"firmware\":\"" FW_VERSION "\"}";
  s_mqttClient.publish(topic.c_str(), payload.c_str(), true);
}

void MqttClient::publishHeartbeat(int rssi, int heapFree, uint64_t uptimeSec) {
  String topic = topicFor("status/heartbeat");
  String payload = String("{") +
    "\"rssi\":" + rssi + "," +
    "\"heapFree\":" + heapFree + "," +
    "\"uptimeSec\":" + (unsigned long)uptimeSec + "," +
    "\"firmware\":\"" FW_VERSION "\"" +
    "}";
  s_mqttClient.publish(topic.c_str(), payload.c_str(), false);
}

void MqttClient::publishPlaying(const String &mediaName, const String &mode) {
  String topic = topicFor("status/playing");
  String payload = "{\"name\":\"" + mediaName + "\",\"mode\":\"" + mode + "\"}";
  s_mqttClient.publish(topic.c_str(), payload.c_str(), false);
}

void MqttClient::publishAnalytics(const String &jsonEvents) {
  String topic = topicFor("event/analytics");
  s_mqttClient.publish(topic.c_str(), jsonEvents.c_str(), false);
}

void MqttClient::publishOtaStatus(const String &state, int progress) {
  String topic = topicFor("status/ota");
  String payload = "{\"state\":\"" + state + "\",\"progress\":" + progress + "}";
  s_mqttClient.publish(topic.c_str(), payload.c_str(), false);
}
