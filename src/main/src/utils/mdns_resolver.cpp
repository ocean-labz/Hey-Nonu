/**
 * mdns_resolver.cpp — Resolve `.local` mDNS/Bonjour hostnames on the ESP32.
 * See: mdns_resolver.h
 */
#include "mdns_resolver.h"
#include "logger.h"

#include <ESPmDNS.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// ─── arduino-esp32 core compatibility ───────────────────────────────────────
// The per-result IP accessor of MDNS.queryService() changed names across
// core generations: cores 2.x expose MDNS.IP(i), while cores 3.x expose
// MDNS.address(i) (plus MDNS.instanceName(i)). This project must compile on
// both board-package generations — the 2.x core and the 3.x core — so select
// the accessor at compile time.
#if defined(ESP_ARDUINO_VERSION) && ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
#define MDNS_RESULT_IP(idx) MDNS.address((idx))
#else
#define MDNS_RESULT_IP(idx) MDNS.IP((idx))
#endif

static const char *LOG_TAG_MDNS = "MDNS";
static const uint16_t DISCOVERY_PORT = 4001;
static const char *BACKEND_BEACON_PREFIX = "AI_KIDS_BACKEND_V1:";
static const char *BRIDGE_BEACON_PREFIX  = "AI_KIDS_BRIDGE_V1:";

// Keep the last working address for each local service. A Wi-Fi/router outage
// can temporarily break multicast discovery even though the backend has kept
// the same DHCP lease. The cache is used only after fresh host and service
// discovery both fail.
static String s_backendIp = "";
static String s_bridgeIp = "";
static unsigned long s_lastMdnsRestartMs = 0;
static WiFiUDP s_discoveryUdp;
static bool s_discoveryListening = false;

// ─── Concurrency guard ──────────────────────────────────────────────────────
// The resolver keeps shared state (the discovery UDP socket, the last-known
// address caches, and the mDNS responder itself) and is now called from TWO
// tasks: the main loop (heartbeat HTTP / STT / TTS via WebApiClient and
// SpeechManager) and the MQTT network task (MqttClient::connect). ESPmDNS and
// WiFiUDP are not thread-safe, and the MDNS.end()/begin() restart path must
// never run while another task is mid-query, so all resolution is serialized
// through one mutex.
static SemaphoreHandle_t s_mutex = nullptr;

static void ensureMutex() {
  if (s_mutex == nullptr) {
    s_mutex = xSemaphoreCreateMutex();
  }
}

static String &cachedIpFor(const String &host) {
  return host == "ai-kids-backend.local" ? s_backendIp : s_bridgeIp;
}

static const char *beaconPrefixFor(const String &host) {
  if (host == "ai-kids-backend.local") return BACKEND_BEACON_PREFIX;
  if (host == "ai-kids-bridge.local")  return BRIDGE_BEACON_PREFIX;
  return nullptr;
}

static IPAddress queryBeacon(const String &host) {
  if (WiFi.status() != WL_CONNECTED) return IPAddress(0, 0, 0, 0);

  const char *prefix = beaconPrefixFor(host);
  if (prefix == nullptr) return IPAddress(0, 0, 0, 0);

  if (!s_discoveryListening) {
    s_discoveryListening = s_discoveryUdp.begin(DISCOVERY_PORT) == 1;
    if (!s_discoveryListening) {
      LOG_W(LOG_TAG_MDNS, "Failed to open LAN discovery listener on UDP %u",
            DISCOVERY_PORT);
      return IPAddress(0, 0, 0, 0);
    }
  }

  IPAddress discovered(0, 0, 0, 0);
  int packetSize = 0;
  while ((packetSize = s_discoveryUdp.parsePacket()) > 0) {
    char packet[64];
    int length = s_discoveryUdp.read(packet, sizeof(packet) - 1);
    if (length <= 0) continue;
    packet[length] = '\0';

    String announcement(packet);
    size_t prefixLen = strlen(prefix);
    if (!announcement.startsWith(prefix)) continue;

    int advertisedPort = announcement.substring(prefixLen).toInt();
    if (advertisedPort <= 0) continue;

    discovered = s_discoveryUdp.remoteIP();
  }

  return discovered;
}

static IPAddress queryAdvertisedService(const String &host) {
  const char *serviceType = host == "ai-kids-backend.local" ? "http" : "http";
  int count = MDNS.queryService(serviceType, "tcp");
  String expectedInstance = host.substring(0, host.length() - 6);

  for (int i = 0; i < count; ++i) {
    // hostname(i) exists in both core generations and is the advertised
    // host name ("ai-kids-bridge"). The human instance name is only
    // available on cores 3.x, so matching relies on the hostname form.
    String advertisedHost = MDNS.hostname(i);
    if (advertisedHost.equalsIgnoreCase(host) ||
        advertisedHost.equalsIgnoreCase(expectedInstance)) {
      IPAddress ip = MDNS_RESULT_IP(i);
      if (ip != IPAddress(0, 0, 0, 0)) return ip;
    }
  }
  return IPAddress(0, 0, 0, 0);
}

// The actual resolution logic. Runs with the mutex held so the shared UDP
// socket, caches and mDNS responder are never touched from two tasks at once.
static String resolveHostImpl(const String &host) {
  // Only attempt mDNS resolution for `.local` hostnames.
  if (!host.endsWith(".local")) {
    return host;  // not a local name — caller uses normal DNS / IP
  }

  // Strip the ".local" suffix to get the bare hostname.
  // e.g. "ai-kids-bridge.local" -> "ai-kids-bridge"
  String name = host.substring(0, host.length() - 6);

  String &cachedIp = cachedIpFor(host);

  // Listen for the LAN beacon (backend or bridge) before falling back to
  // mDNS. This covers access points that suppress multicast DNS between
  // wireless clients.
  IPAddress addr = queryBeacon(host);

  // First try the hostname A record.
  if (addr == IPAddress(0, 0, 0, 0)) {
    addr = MDNS.queryHost(name);
  }

  // bonjour-service primarily advertises a DNS-SD service (PTR/SRV/A). Some
  // ESP32/router combinations do not return its host A record to queryHost(),
  // so also discover the advertised _http._tcp service and read its address.
  if (addr == IPAddress(0, 0, 0, 0)) {
    addr = queryAdvertisedService(host);
  }

  if (addr != IPAddress(0, 0, 0, 0)) {
    cachedIp = addr.toString();
    LOG_I(LOG_TAG_MDNS, "Resolved %s -> %s", host.c_str(), cachedIp.c_str());
    return cachedIp;
  }

  // Recreate a stale multicast socket at most once every 30 seconds. Restarting
  // it on every five-second heartbeat can itself prevent discovery from settling.
  unsigned long now = millis();
  if (WiFi.status() == WL_CONNECTED &&
      (s_lastMdnsRestartMs == 0 || now - s_lastMdnsRestartMs >= 30000UL)) {
    s_lastMdnsRestartMs = now;
    LOG_W(LOG_TAG_MDNS, "Resolution failed for %s; restarting mDNS", host.c_str());
    MDNS.end();
    if (MDNS.begin("ai-kids-device")) {
      addr = MDNS.queryHost(name);
      if (addr == IPAddress(0, 0, 0, 0)) {
        addr = queryAdvertisedService(host);
      }
      if (addr != IPAddress(0, 0, 0, 0)) {
        cachedIp = addr.toString();
        LOG_I(LOG_TAG_MDNS, "Resolved %s after restart -> %s",
              host.c_str(), cachedIp.c_str());
        return cachedIp;
      }
    }
  }

  // mDNS queries can take long enough for a beacon to arrive, so drain the UDP
  // listener once more before using a stale cached address or failing.
  addr = queryBeacon(host);
  if (addr != IPAddress(0, 0, 0, 0)) {
    cachedIp = addr.toString();
    LOG_I(LOG_TAG_MDNS, "Discovered %s via LAN beacon -> %s",
          host.c_str(), cachedIp.c_str());
    return cachedIp;
  }

  if (cachedIp.length() > 0) {
    LOG_W(LOG_TAG_MDNS, "Discovery unavailable for %s; using cached IP %s",
          host.c_str(), cachedIp.c_str());
    return cachedIp;
  }

  LOG_W(LOG_TAG_MDNS,
        "Failed to resolve %s via LAN beacon, host, or service discovery",
        host.c_str());
  return "";
}

String MdnsResolver::resolveHost(const String &host) {
  ensureMutex();
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  String result = resolveHostImpl(host);
  xSemaphoreGive(s_mutex);
  return result;
}

String MdnsResolver::resolveUrl(const String &url) {
  // Parse: scheme://host[:port]/path
  // We only need to find the host portion between "://" and the next "/" or end.
  int schemeEnd = url.indexOf("://");
  if (schemeEnd < 0) return url;  // not a URL with scheme

  int hostStart = schemeEnd + 3;
  int hostEnd = url.indexOf('/', hostStart);
  if (hostEnd < 0) hostEnd = url.length();

  // hostPort = "host:port" or just "host"
  String hostPort = url.substring(hostStart, hostEnd);

  // Split host and port (if present)
  String host;
  int port = 0;
  int colon = hostPort.indexOf(':');
  if (colon >= 0) {
    host = hostPort.substring(0, colon);
    port = hostPort.substring(colon + 1).toInt();
  } else {
    host = hostPort;
  }

  // Only resolve `.local` hostnames.
  if (!host.endsWith(".local")) {
    return url;  // plain DNS / IP — leave unchanged
  }

  String ip = resolveHost(host);
  if (ip.length() == 0) {
    return url;  // unresolved — return original so caller can fail/retry
  }

  // Rebuild the URL with the resolved IP.
  String resolved = url.substring(0, hostStart) + ip;
  if (port > 0) {
    resolved += ":" + String(port);
  }
  resolved += url.substring(hostEnd);
  return resolved;
}
