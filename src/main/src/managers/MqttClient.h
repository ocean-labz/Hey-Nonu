/**
 * MqttClient.h — MQTT client for cloud commands + device status.
 * See: docs/FIRMWARE_DESIGN.md §4.11, docs/BACKEND_DESIGN.md §3
 *
 * Topics (device-scoped, d/<deviceId>/...):
 *   Subscribe: cmd/play, cmd/stop, cmd/volume, cmd/sync, cmd/schedule,
 *              cmd/ota, cmd/settings, cmd/tts
 *   Publish:   status/online, status/heartbeat, status/playing, status/sync,
 *              status/ota, event/analytics, event/notification
 *
 * QoS 1 for commands; LWT = status/offline.
 */
#pragma once

#include <Arduino.h>
#include <PubSubClient.h>
#include <WiFiClient.h>

class MqttClient {
public:
  /** Initialize with MQTT host from ConfigManager. */
  static bool begin();

  /** Start the network FreeRTOS task (MQTT loop + async HTTPS). */
  static void startTask();

  /** Task entry point. */
  static void taskLoop(void *params);

  /** Call periodically from main loop (if not using task). */
  static void loop();

  /** Returns true if connected to MQTT broker. */
  static bool isConnected();

  // ─── Publishing ───────────────────────────────────────────────────────────

  /** Publish status/online. */
  static void publishOnline();

  /** Publish status/heartbeat with device metrics. */
  static void publishHeartbeat(int rssi, int heapFree, uint64_t uptimeSec);

  /** Publish status/playing. */
  static void publishPlaying(const String &mediaName, const String &mode);

  /** Publish event/analytics. */
  static void publishAnalytics(const String &jsonEvents);

  /** Publish status/ota. */
  static void publishOtaStatus(const String &state, int progress);

private:
  // Plain WiFiClient — the local mosquitto broker (docker-compose) listens on
  // plaintext 1883. A TLS client can never handshake with it.
  static WiFiClient s_wifiClient;
  static PubSubClient s_mqttClient;
  static String s_deviceId;
  static String s_mqttHost;
  static int s_mqttPort;
  static String s_deviceToken;
  static bool s_initialized;
  static unsigned long s_lastReconnectMs;

  static void connect();
  static void onMessage(char *topic, byte *payload, unsigned int length);
  static void handleCommand(const String &cmd, const String &payload);
  static String topicFor(const String &suffix);
};
