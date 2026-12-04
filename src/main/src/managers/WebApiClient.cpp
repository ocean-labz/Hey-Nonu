/**
 * WebApiClient.cpp — HTTPS REST client to backend.
 * See: docs/FIRMWARE_DESIGN.md §4.10
 */
#include "WebApiClient.h"
#include "ConfigManager.h"
#include "src/config/defaults.h"
#include "src/assets/isrg_root_x1.h"
#include "src/utils/logger.h"
#include "src/utils/json_utils.h"
#include "src/utils/time_utils.h"
#include "src/utils/mdns_resolver.h"
#include "SDManager.h"

#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <SD_MMC.h>
#include <memory>
#include <errno.h>
#include <string.h>

// ─── TLS-aware HTTP connection helper ────────────────────────────────────
// The production backend (https://heynonu.com) speaks TLS. An HTTPS request
// needs a WiFiClientSecure with the CA set BEFORE the GET/POST runs, and the
// client must outlive the HTTPClient.
//
// The transport clients are HEAP-allocated and created only when begin()
// picks one. They must NOT be plain members of this struct: the ESP32-S3
// Arduino loopTask stack is only 8 KB (CONFIG_ARDUINO_LOOP_STACK_SIZE), and
// embedding WiFiClient + WiFiClientSecure by value here put ~1.5–2 KB of
// socket/TLS state on the main-loop stack at its deepest call site — the
// media download (TLS handshake + mbedtls frames + 4 KB stream buffer +
// display callbacks) — which overflowed the loopTask stack into adjacent
// FreeRTOS/lwIP memory and crashed with cache/MMU faults. The heap clients
// are freed here in destructor order AFTER http's destructor has used them
// to close the connection, so the HTTPClient never sees a dangling client.
// (HTTPClient's destructor only stop()s an external client; it never
// deletes one passed to begin(client, url) — verified in the core source.)
struct HttpConn {
  std::unique_ptr<WiFiClient> plain;        // http:// (LAN dev backend, ai-bridge)
  std::unique_ptr<WiFiClientSecure> secure; // https:// (production backend)
  HTTPClient http;

  HttpConn() {}
  ~HttpConn() {}  // members destroyed in reverse declaration order: http first

  HttpConn(const HttpConn &) = delete;
  HttpConn &operator=(const HttpConn &) = delete;

  /** begin() — call this instead of http.begin(url). Allocates and attaches
   *  the correct transport: the CA-pinned secure client for https:// URLs,
   *  the plain client otherwise. (http.begin(url) alone would spin up an
   *  internal secure client with NO CA and the TLS handshake would fail.)
   *  For https the connect timeout is widened so the TCP + TLS handshake
   *  fits; plain-http requests keep HTTPClient's default unchanged. */
  bool begin(const String &url) {
    if (url.startsWith("https://")) {
      if (!secure) secure.reset(new WiFiClientSecure());
      // Pin the Let's Encrypt root. Certificate validation stays ON — a
      // mismatched/forged certificate fails the handshake (no setInsecure()).
      secure->setCACert(ISRG_ROOT_X1_PEM);
      secure->setHandshakeTimeout(15);  // don't stall the main loop on bad TLS
      http.setConnectTimeout(10000);    // TCP connect + TLS handshake
      return http.begin(*secure, url);
    }
    if (!plain) plain.reset(new WiFiClient());
    return http.begin(*plain, url);
  }
};

// ─── Persistent heartbeat transport ─────────────────────────────────────────
// A NEW TLS connection to the production backend costs a full mbedTLS
// handshake: ~35 KB of contiguous internal RAM for the record buffers plus the
// peer certificate chain. After a TTS/media turn that block can be
// unavailable (the field diagnostics on this device recorded maxAllocBlk
// collapsing below ~35 KB), so NetworkClientSecure::connect() fails and
// HTTPClient reports -1 — the heartbeat never reaches the server, and the
// dashboard marks the device offline after its 3-minute staleness window.
//
// The heartbeat therefore establishes its transport ONCE (at the first beat,
// when the heap is healthy) and keeps the TLS socket alive across beats
// (nginx keepalive 75 s > the 60 s beat). A steady-state heartbeat reuses the
// existing TLS session and needs no fresh handshake. Only a genuinely dead
// socket is closed and re-established on a later beat.
struct HeartbeatTransport {
  std::unique_ptr<WiFiClient> plain;
  std::unique_ptr<WiFiClientSecure> secure;

  bool begin(const String &url, HTTPClient &http) {
    http.setConnectTimeout(10000);
    http.setTimeout(10000);  // read budget — a slow backend must not look dead
    if (url.startsWith("https://")) {
      if (!secure) secure.reset(new WiFiClientSecure());
      // A dropped keep-alive leaves a stale socket; reset it before the new
      // handshake so the context is not reused half-torn-down.
      if (!secure->connected()) secure->stop();
      secure->setCACert(ISRG_ROOT_X1_PEM);
      secure->setHandshakeTimeout(15);
      return http.begin(*secure, url);
    }
    if (!plain) plain.reset(new WiFiClient());
    return http.begin(*plain, url);
  }

  bool hasLiveSession() {
    if (secure && secure->connected()) return true;
    if (plain && plain->connected()) return true;
    return false;
  }

  void close() {
    if (plain) plain->stop();
    if (secure) secure->stop();
  }
};

// File-scope so releaseBackendTls() can hand the session's ~35-40 KB of
// reserved mbedTLS memory back to the heap for the duration of an AI turn
// (a fresh STT/LLM/TTS handshake needs exactly one ~35 KB contiguous block —
// with the session held, this device idles at heapFree≈38 KB / maxAlloc≈15 KB
// and every fresh handshake dies instantly with HTTPClient -1). The next
// heartbeat beat re-establishes the session; a beat that loses its socket
// mid-request is covered by the transport-failure backoff below.
static HeartbeatTransport s_hbTLS;
// Static so the HTTPClient is never destroyed: its destructor stops the
// attached client, which would close the kept-alive TLS socket. end() calls
// clear(), so request headers do not accumulate between beats either.
static HTTPClient s_hbHttp;

// ─── Static members ──────────────────────────────────────────────────────────
String WebApiClient::s_backendUrl = "";
String WebApiClient::s_deviceToken = "";
int WebApiClient::s_lastStatusCode = 0;

// Minimal JSON string escape for fields this class embeds in request bodies
// (same contract as the jsonEscape helpers in ConversationManager /
// AiMediaMatcher / SpeechManager — tool names/values never carry control
// chars, but quotes/backslashes must still be escaped).
static String jsonEscape(const String &s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if ((unsigned char)c >= 0x20) out += c;  // drop control chars; UTF-8 passes through
  }
  return out;
}

bool WebApiClient::begin() {
  // Directly bind to the configured active environment backend URL
  s_backendUrl = ACTIVE_BACKEND_URL;
  s_deviceToken = ConfigManager::getString(ConfigManager::KEY_PAIR_TOKEN, "");
  String deviceId = ConfigManager::getString(ConfigManager::KEY_DEVICE_ID, "");

  LOG_I(LOG_TAG_NET, "WebApiClient ready (env=%s, backend=%s, deviceId=%s, paired=%s)",
    ACTIVE_ENV_NAME,
    s_backendUrl.c_str(),
    deviceId.c_str(),
    s_deviceToken.length() > 0 ? "yes" : "no");

  return true;
}

void WebApiClient::setDeviceToken(const String &token) {
  s_deviceToken = token;
  ConfigManager::setString(ConfigManager::KEY_PAIR_TOKEN, token);
}

bool WebApiClient::isPaired() {
  return s_deviceToken.length() > 0;
}

int WebApiClient::getLastStatusCode() {
  return s_lastStatusCode;
}

/**
 * Self-healing URL fallback: with centralized HEY_NONU_ENV configuration,
 * cross-environment bouncing is disabled to strictly isolate environments.
 */
String WebApiClient::backendFallback(const char *tag) {
  (void)tag;
  return "";
}

void WebApiClient::addAuthHeaders(HTTPClient &http) {
  http.addHeader("X-Device-Token", s_deviceToken);
}

bool WebApiClient::releaseBackendTls() {
  if (!s_hbTLS.hasLiveSession()) return false;
  // No request is in flight between beats; end() clears the HTTPClient state
  // (idempotent when idle) and drops the attached TLS client, close() stops
  // the transport pointers themselves.
  s_hbHttp.end();
  s_hbTLS.close();
  LOG_I(LOG_TAG_NET,
    "backend TLS released for AI turn (heapFree=%u maxAlloc=%u)",
    (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  return true;
}

// ─── Heartbeat ───────────────────────────────────────────────────────────────

bool WebApiClient::sendHeartbeat(const HeartbeatPayload &payload, bool *outRescan,
                                  std::vector<DownloadItem> *outDownloads,
                                  std::vector<DeleteItem> *outDeletes,
                                  std::vector<RenameItem> *outRenames,
                                  std::vector<ScheduleItem> *outSchedules,
                                  time_t *outServerTime,
                                  String *outSettingsJson) {
  if (!isPaired()) return false;
  if (outRescan) *outRescan = false;
  if (outDownloads) outDownloads->clear();
  if (outDeletes) outDeletes->clear();
  if (outRenames) outRenames->clear();
  if (outSchedules) outSchedules->clear();
  if (outServerTime) *outServerTime = 0;
  if (outSettingsJson) outSettingsJson->clear();

  String url = MdnsResolver::resolveUrl(s_backendUrl + "/device/heartbeat");
  LOG_D(LOG_TAG_NET, ">> POST %s", url.c_str());

  // The transport + HTTPClient live at file scope (s_hbTLS / s_hbHttp) so
  // releaseBackendTls() can free their session for an AI turn; local
  // aliases keep this function body unchanged.
  HeartbeatTransport &hbTransport = s_hbTLS;
  HTTPClient &http = s_hbHttp;
  s_lastStatusCode = 0;
  // A NEW TLS handshake needs one contiguous internal-RAM block. Field data
  // from this device brackets the real requirement: a fresh handshake FAILS
  // instantly at maxAlloc=14836 (heapFree≈38 KB, pre-release regime) but a full
  // 73 KB STT upload over a FRESH TLS connection succeeds at maxAlloc=24564 —
  // recorded live, concurrent with a beat that deferred at that exact state.
  // The former 40 KB gate therefore sat far above the true requirement: after
  // releaseBackendTls() the heap plateaus at maxAlloc≈36.8 KB and the beat was
  // deferred forever — streak climbing, dashboard marking the device offline
  // even though the STT/LLM/TTS turn at the same heap state succeeded. Defer
  // only when the heap is genuinely starved (below the proven-failure level).
  if (!hbTransport.hasLiveSession() && ESP.getMaxAllocHeap() < 20000) {
    LOG_W(LOG_TAG_NET,
      "<< heartbeat deferred: no ~20 KB heap block (maxAlloc=%u free=%u)",
      (unsigned)ESP.getMaxAllocHeap(), (unsigned)ESP.getFreeHeap());
    return false;
  }
  if (!hbTransport.begin(url, http)) {
    LOG_E(LOG_TAG_NET, "<< heartbeat http.begin() FAILED for %s", url.c_str());
    return false;
  }
  addAuthHeaders(http);
  http.addHeader("Content-Type", "application/json");

  String body = String("{") +
    "\"rssi\":" + payload.rssi + "," +
    "\"heapFree\":" + payload.heapFree + "," +
    "\"heapMin\":" + payload.heapMin + "," +
    "\"uptimeSec\":" + (unsigned long)payload.uptimeSec + "," +
    "\"firmware\":\"" + payload.firmware + "\"," +
    "\"sdCardType\":\"" + payload.sdCardType + "\"," +
    "\"sdUsedPercent\":" + payload.sdUsedPercent + "," +
    "\"sdMounted\":" + (payload.sdMounted ? "true" : "false") + "," +
    "\"nowPlaying\":\"" + payload.nowPlaying + "\"";

  // Report device-initiated settings changes (voice commands) so the backend
  // persists them before echoing settings back (two-way sync).
  if (payload.volumeChanged) {
    body += ",\"volume\":" + String(payload.volume);
  }
  if (payload.brightnessChanged) {
    body += ",\"brightness\":" + String(payload.brightness);
  }

  // Always include the SD-card media index (even if empty) so the backend
  // can distinguish "0 files on card" from "SD not mounted / not reported".
  if (payload.mediaIndex != nullptr) {
    body += ",\"mediaIndex\":[";
    for (size_t i = 0; i < payload.mediaIndex->size(); i++) {
      const MediaEntry &m = (*payload.mediaIndex)[i];
      if (i > 0) body += ",";
      body += "{\"path\":\"" + m.path + "\",";
      body += "\"name\":\"" + m.name + "\",";
      body += "\"category\":\"" + m.category + "\",";
      body += "\"sizeBytes\":" + String((unsigned long)m.sizeBytes) + "}";
    }
    body += "]";
  }

  body += "}";

  int code = http.POST(body);
  s_lastStatusCode = code;

  // Self-healing fallback: on connection-level failure, switch to the OTHER
  // known backend URL and retry once. The retry URL goes through
  // MdnsResolver (lwIP cannot resolve .local itself). The switch persists
  // only when the fallback actually responds — never while offline.
  if (code <= 0) {
    const String other = backendFallback("heartbeat");
    if (!other.isEmpty()) {
      http.end();
      hbTransport.close();
      const String prevUrl = s_backendUrl;
      s_backendUrl = other;
      if (hbTransport.begin(MdnsResolver::resolveUrl(s_backendUrl + "/device/heartbeat"), http)) {
        addAuthHeaders(http);
        http.addHeader("Content-Type", "application/json");
        code = http.POST(body);
        s_lastStatusCode = code;
      }
      if (code > 0) {
        ConfigManager::setString(ConfigManager::KEY_BACKEND_URL, s_backendUrl);
        LOG_I(LOG_TAG_NET, "<< heartbeat: fallback reachable — backend URL now %s",
          s_backendUrl.c_str());
      } else {
        s_backendUrl = prevUrl;  // both down — revert; retry both next cycle
      }
    }
  }

  if (code != 200) {
    // Transport failure (code <= 0) = the TLS session is dead or could not be
    // created; drop it so the next beat (after backoff) starts clean. An HTTP
    // error reply leaves the session usable, but closing is still safe.
    http.end();
    hbTransport.close();
    LOG_W(LOG_TAG_NET, "<< heartbeat HTTP %d (failed)", code);
    return false;
  }

  // Parse the response body for the "rescan" flag and "downloads" array.
  // Response shape: {"data":{"ok":true,"rescan":false,"downloads":[...]}}
  String response = http.getString();
  // end() keeps the socket open (reuse is negotiated by the response), so the
  // next heartbeat reuses this TLS session instead of paying for a handshake.
  http.end();

  JsonDocument doc;
  if (!JsonUtils::parse(response, doc)) {
    LOG_W(LOG_TAG_NET, "<< heartbeat: failed to parse response (%d bytes)",
      response.length());
    LOG_D(LOG_TAG_NET, "  raw: %s", response.substring(0, 200).c_str());
    // Heartbeat was accepted (HTTP 200); we just couldn't parse the response.
    return true;
  }

  JsonObject data = doc["data"].as<JsonObject>();
  if (data.isNull()) {
    LOG_W(LOG_TAG_NET, "<< heartbeat: response missing 'data' object");
    return true;
  }

  // rescan flag
  if (outRescan) {
    bool rescan = data["rescan"] | false;
    *outRescan = rescan;
    if (rescan) {
      LOG_I(LOG_TAG_NET, "<< heartbeat: rescan requested by backend");
    }
  }

  // downloads array — media assigned to this device but not yet on the SD card.
  if (outDownloads) {
    JsonArray downloads = data["downloads"].as<JsonArray>();
    if (!downloads.isNull()) {
      for (JsonObject item : downloads) {
        DownloadItem d;
        d.id = item["id"] | "";
        d.name = item["name"] | "";
        d.category = item["category"] | "";
        d.type = item["type"] | "";
        d.storageKey = item["storageKey"] | "";
        d.checksum = item["checksum"] | "";
        d.sizeBytes = item["sizeBytes"] | (size_t)0;
        outDownloads->push_back(d);
      }
      LOG_I(LOG_TAG_NET, "<< heartbeat: %d pending download(s)",
        (int)outDownloads->size());
    }
  }

  // deletes array — files the dashboard wants the device to remove from SD.
  if (outDeletes) {
    JsonArray deletes = data["deletes"].as<JsonArray>();
    if (!deletes.isNull()) {
      for (JsonObject item : deletes) {
        DeleteItem d;
        d.name = item["name"] | "";
        d.category = item["category"] | "";
        outDeletes->push_back(d);
      }
      LOG_I(LOG_TAG_NET, "<< heartbeat: %d pending delete(s)",
        (int)outDeletes->size());
    }
  }

  // renames array — files the dashboard wants the device to rename on SD.
  if (outRenames) {
    JsonArray renames = data["renames"].as<JsonArray>();
    if (!renames.isNull()) {
      for (JsonObject item : renames) {
        RenameItem r;
        r.name = item["name"] | "";
        r.category = item["category"] | "";
        r.newName = item["newName"] | "";
        outRenames->push_back(r);
      }
      LOG_I(LOG_TAG_NET, "<< heartbeat: %d pending rename(s)",
        (int)outRenames->size());
    }
  }

  // serverTime — the backend's current Unix epoch time (UTC seconds).
  // Used as a fallback when NTP is unavailable (no internet on the LAN).
  if (outServerTime) {
    time_t st = data["serverTime"] | (time_t)0;
    *outServerTime = st;
    if (st > 0) {
      LOG_D(LOG_TAG_NET, "<< heartbeat: serverTime=%ld (UTC)", (long)st);
    }
  }

  // schedules array — enabled schedules the device should cache and trigger.
  if (outSchedules) {
    JsonArray schedules = data["schedules"].as<JsonArray>();
    if (!schedules.isNull()) {
      for (JsonObject item : schedules) {
        ScheduleItem s;
        s.id = item["id"] | "";
        s.time = item["time"] | "";
        s.type = item["type"] | "daily";
        s.mediaName = item["mediaName"] | "";
        s.reminderSubject = item["reminderSubject"] | "";  // absent on older backends → ""
        s.mode = item["mode"] | "single";
        s.enabled = item["enabled"] | true;
        s.targetDate = item["targetDate"] | "";   // dated one-time ("" = none)
        // days is a 7-element array (0=Sun..6=Sat, 1=active)
        for (int i = 0; i < 7; i++) s.days[i] = 0;
        JsonArray days = item["days"].as<JsonArray>();
        if (!days.isNull()) {
          for (int i = 0; i < 7 && i < (int)days.size(); i++) {
            s.days[i] = days[i] | 0;
          }
        }
        outSchedules->push_back(s);
      }
      LOG_I(LOG_TAG_NET, "<< heartbeat: %d schedule(s)",
        (int)outSchedules->size());
    }
  }

  // settings object — the device's current settings so the firmware applies
  // dashboard changes even when MQTT was unavailable. Serialized back to a
  // compact JSON string for SettingsManager::applyFromJson().
  if (outSettingsJson) {
    JsonObject settings = data["settings"].as<JsonObject>();
    if (!settings.isNull()) {
      serializeJson(settings, *outSettingsJson);
      LOG_D(LOG_TAG_NET, "<< heartbeat: settings received (%d bytes)",
        outSettingsJson->length());
    }
  }

  LOG_D(LOG_TAG_NET, "<< heartbeat HTTP %d OK", code);
  return true;
}

// ─── Analytics ───────────────────────────────────────────────────────────────

bool WebApiClient::sendAnalytics(const std::vector<AnalyticsEventPayload> &events) {
  if (!isPaired() || events.empty()) return false;

  String url = s_backendUrl + "/device/analytics";
  HttpConn conn;
  HTTPClient &http = conn.http;
  if (!conn.begin(url)) return false;
  addAuthHeaders(http);
  http.addHeader("Content-Type", "application/json");

  // Build JSON array
  String body = "{\"events\":[";
  for (size_t i = 0; i < events.size(); i++) {
    const auto &e = events[i];
    if (i > 0) body += ",";
    body += "{";
    body += "\"mediaName\":\"" + e.mediaName + "\",";
    body += "\"topic\":\"" + e.topic + "\",";
    body += "\"durationSec\":" + String(e.durationSec) + ",";
    body += "\"source\":\"" + e.source + "\",";
    body += "\"startedAt\":\"" + e.startedAt + "\"";
    if (e.endedAt.length() > 0) {
      body += ",\"endedAt\":\"" + e.endedAt + "\"";
    }
    body += "}";
  }
  body += "]}";

  int code = http.POST(body);
  http.end();

  if (code != 200) {
    LOG_W(LOG_TAG_NET, "Analytics upload failed: HTTP %d", code);
    return false;
  }

  LOG_I(LOG_TAG_NET, "Analytics uploaded: %d events", events.size());
  return true;
}

// ─── AI config fetch ──────────────────────────────────────────────────────────

bool WebApiClient::fetchAiConfig() {
  if (!isPaired()) return false;

  String url = MdnsResolver::resolveUrl(s_backendUrl + "/device/ai-config");
  LOG_D(LOG_TAG_NET, ">> GET %s", url.c_str());

  HttpConn conn;
  HTTPClient &http = conn.http;
  s_lastStatusCode = 0;
  if (!conn.begin(url)) {
    LOG_E(LOG_TAG_NET, "<< ai-config http.begin() FAILED for %s", url.c_str());
    return false;
  }
  addAuthHeaders(http);

  int code = http.GET();
  s_lastStatusCode = code;

  // Self-healing fallback: mirrors the heartbeat fallback above (switch to
  // the other known URL on connection failure, retry once, persist only on
  // a proven response).
  if (code <= 0) {
    const String other = backendFallback("ai-config");
    if (!other.isEmpty()) {
      http.end();
      const String prevUrl = s_backendUrl;
      s_backendUrl = other;
      if (conn.begin(MdnsResolver::resolveUrl(s_backendUrl + "/device/ai-config"))) {
        addAuthHeaders(http);
        code = http.GET();
        s_lastStatusCode = code;
      }
      if (code > 0) {
        ConfigManager::setString(ConfigManager::KEY_BACKEND_URL, s_backendUrl);
        LOG_I(LOG_TAG_NET, "<< ai-config: fallback reachable — backend URL now %s",
          s_backendUrl.c_str());
      } else {
        s_backendUrl = prevUrl;
      }
    }
  }

  if (code != 200) {
    http.end();
    LOG_W(LOG_TAG_NET, "<< ai-config HTTP %d (failed)", code);
    return false;
  }

  String response = http.getString();
  http.end();

  // Parse: {"data":{"aiProvider":"local","aiEndpoint":"http://...","aiApiKey":"sk-...",
  //         "aiModel":"...","sttModel":"...","ttsModel":"...",
  //         "sttProvider":"local","ttsProvider":"local"}}
  // aiModel/sttModel/ttsModel are ADDITIVE (Groq model settings): older
  // backends omit them and the empty default keeps the firmware's compiled
  // defaults, so this stays backward compatible both ways.
  JsonDocument doc;
  if (!JsonUtils::parse(response, doc)) {
    LOG_W(LOG_TAG_NET, "<< ai-config: failed to parse response (%d bytes)",
      response.length());
    return false;
  }

  JsonObject data = doc["data"].as<JsonObject>();
  if (data.isNull()) {
    LOG_W(LOG_TAG_NET, "<< ai-config: response missing 'data' object");
    return false;
  }

  // Extract fields (empty string = not configured; we keep the existing NVS
  // value in that case so the device doesn't lose a working config).
  String aiProvider  = data["aiProvider"]  | "";
  String aiEndpoint  = data["aiEndpoint"]  | "";
  String aiApiKey    = data["aiApiKey"]    | "";
  String aiModel     = data["aiModel"]     | "";
  String sttModel    = data["sttModel"]    | "";
  String ttsModel    = data["ttsModel"]    | "";
  String sttProvider = data["sttProvider"] | "";
  String ttsProvider = data["ttsProvider"] | "";

  // Persist into NVS so SpeechManager picks them up on the next STT/TTS call.
  // Only overwrite when the backend returned a non-empty value — this lets
  // the parent clear individual fields without wiping the whole config.
  bool changed = false;

  if (aiProvider.length() > 0) {
    ConfigManager::setString(ConfigManager::KEY_AI_PROVIDER, aiProvider);
    changed = true;
  }
  if (aiEndpoint.length() > 0) {
    ConfigManager::setString(ConfigManager::KEY_AI_ENDPOINT, aiEndpoint);
    changed = true;
  }
  if (aiApiKey.length() > 0) {
    ConfigManager::setString(ConfigManager::KEY_AI_API_KEY, aiApiKey);
    changed = true;
  }
  if (sttProvider.length() > 0) {
    ConfigManager::setString(ConfigManager::KEY_STT_PROVIDER, sttProvider);
    changed = true;
  }
  if (ttsProvider.length() > 0) {
    ConfigManager::setString(ConfigManager::KEY_TTS_PROVIDER, ttsProvider);
    changed = true;
  }
  if (aiModel.length() > 0) {
    ConfigManager::setString(ConfigManager::KEY_AI_MODEL, aiModel);
    changed = true;
  }
  if (sttModel.length() > 0) {
    ConfigManager::setString(ConfigManager::KEY_STT_MODEL, sttModel);
    changed = true;
  }
  if (ttsModel.length() > 0) {
    ConfigManager::setString(ConfigManager::KEY_TTS_MODEL, ttsModel);
    changed = true;
  }

  if (changed) {
    LOG_I(LOG_TAG_NET, "<< ai-config applied (provider=%s, endpoint=%s, keyLen=%d, stt=%s, tts=%s)",
      aiProvider.c_str(),
      aiEndpoint.c_str(),
      (int)aiApiKey.length(),
      sttProvider.c_str(),
      ttsProvider.c_str());
  } else {
    LOG_D(LOG_TAG_NET, "<< ai-config: no fields to update");
  }

  return true;
}

// ─── External integration tools (Hero's on-device LLM tool loop) ─────────────

bool WebApiClient::fetchIntegrationToolsJson(String &outToolsJson) {
  outToolsJson = "";
  if (!isPaired()) return false;

  String url = MdnsResolver::resolveUrl(s_backendUrl + "/device/integration-tools");
  LOG_D(LOG_TAG_NET, ">> GET %s", url.c_str());

  HttpConn conn;
  HTTPClient &http = conn.http;
  if (!conn.begin(url)) {
    LOG_E(LOG_TAG_NET, "<< integration-tools http.begin() FAILED");
    return false;
  }
  addAuthHeaders(http);

  int code = http.GET();
  if (code != 200) {
    LOG_W(LOG_TAG_NET, "<< integration-tools HTTP %d", code);
    http.end();
    return false;
  }

  String response = http.getString();
  http.end();

  // Shape: {"data":{"count":N,"tools":[...],"toolsJson":"[{...},...]"}}
  // We consume ONLY the pre-serialized toolsJson STRING — the backend built
  // it with a real JSON serializer, so splicing it into the LLM request on
  // the device can never produce escaping bugs.
  JsonDocument doc;
  if (!JsonUtils::parse(response, doc)) {
    LOG_W(LOG_TAG_NET, "<< integration-tools: parse failed (%d bytes)", response.length());
    return false;
  }
  const char *toolsJson = doc["data"]["toolsJson"] | "";
  // '' (and a defensive '[]') both mean "no external tools" — an empty
  // list must be cached as '' so mergeToolArrays never splices the bare
  // array as an ELEMENT of the tools array (LLM providers reject that).
  if (toolsJson[0] == '\0' || (toolsJson[0] == '[' && toolsJson[1] == ']' && toolsJson[2] == '\0')) {
    return true;
  }
  outToolsJson = String(toolsJson);
  LOG_I(LOG_TAG_NET, "<< integration-tools: %d tool(s) of user integrations",
        (int)(doc["data"]["count"] | 0));
  return true;
}

bool WebApiClient::invokeIntegrationTool(const String &toolName, const String &argsJson,
                                         String &outSpoken, bool &outSuccess) {
  outSpoken = "";
  outSuccess = false;
  if (!isPaired()) return false;

  String url = MdnsResolver::resolveUrl(s_backendUrl + "/device/integration-tools/invoke");
  LOG_I(LOG_TAG_NET, ">> POST %s (tool=%s)", url.c_str(), toolName.c_str());

  String body = "{\"toolName\":\"" + jsonEscape(toolName) + "\",\"args\":" +
                (argsJson.length() > 0 ? argsJson : String("{}")) + "}";

  HttpConn conn;
  HTTPClient &http = conn.http;
  if (!conn.begin(url)) {
    LOG_E(LOG_TAG_NET, "<< invoke tool http.begin() FAILED");
    return false;
  }
  addAuthHeaders(http);
  http.addHeader("Content-Type", "application/json");
  // The gateway can take up to ~10 s waiting for the external device's
  // correlated MCP result — give the POST a matching budget.
  http.setTimeout(15000);
  http.setConnectTimeout(10000);

  int code = http.POST((uint8_t *)body.c_str(), body.length());
  String response = (code > 0) ? http.getString() : "";
  http.end();

  if (code != 200 && code != 400) {
    LOG_W(LOG_TAG_NET, "<< invoke tool HTTP %d", code);
    return false;
  }

  JsonDocument doc;
  if (!JsonUtils::parse(response, doc)) {
    LOG_W(LOG_TAG_NET, "<< invoke tool: parse failed (%d bytes)", response.length());
    return false;
  }

  // The gateway's honest outcome, verbatim for the LLM's role:"tool" turn:
  // success flag + the spokenResponse the EXTERNAL device reported.
  outSuccess = doc["data"]["success"] | false;
  const char *spoken = doc["data"]["spokenResponse"] | "";
  outSpoken = String(spoken);
  if (outSpoken.length() == 0) {
    const char *err = doc["data"]["error"] | "";
    outSpoken = err[0] != '\0' ? String("error: ") + err : String("error: device not reachable");
  }
  LOG_I(LOG_TAG_NET, "<< invoke tool: success=%d '%s'", outSuccess ? 1 : 0, outSpoken.c_str());
  return true;
}

// ─── Voice-created schedule (POST /device/schedules) ─────────────────────────

bool WebApiClient::createMediaSchedule(const String &mediaName, const String &time,
                                       const String &targetDate, const String &mode,
                                       const char *recurrence,
                                       DeviceScheduleResult *out) {
  if (out) *out = DeviceScheduleResult();
  if (!isPaired()) return false;

  String url = MdnsResolver::resolveUrl(s_backendUrl + "/device/schedules");
  LOG_I(LOG_TAG_NET, ">> POST %s (media='%s', at=%s %s, mode=%s, recurrence=%s)",
        url.c_str(), mediaName.c_str(), targetDate.c_str(), time.c_str(),
        mode.c_str(), recurrence);

  // Daily schedules omit the targetDate (the platform row has none); one-time
  // rows always carry it so the backend's past-time guard can validate it.
  String body = String("{") +
    "\"mediaName\":\"" + jsonEscape(mediaName) + "\"," +
    "\"time\":\"" + time + "\"," +
    "\"recurrence\":\"" + String(recurrence) + "\"," +
    (targetDate.length() > 0
       ? "\"targetDate\":\"" + targetDate + "\","
       : String("")) +
    "\"mode\":\"" + mode + "\"}";

  HttpConn conn;
  HTTPClient &http = conn.http;
  if (!conn.begin(url)) {
    LOG_E(LOG_TAG_NET, "<< schedule create http.begin() FAILED");
    return false;
  }
  addAuthHeaders(http);
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(15000);
  http.setConnectTimeout(10000);

  int code = http.POST((uint8_t *)body.c_str(), body.length());
  String response = (code > 0) ? http.getString() : "";
  http.end();

  if (code != 200 && code != 201) {
    LOG_W(LOG_TAG_NET, "<< schedule create HTTP %d (body=%.120s)", code, response.c_str());
    // 400 with a media-related message means the backend could NOT verify
    // the media name against this device's library — tell the caller so it
    // can give the user an honest failure instead of a false confirmation.
    if (out) {
      out->verified = false;
      out->mediaError = response;
    }
    return false;
  }

  // Response shape: {"data":{...schedule row incl. id/time/targetDate/mode}}
  JsonDocument doc;
  if (!JsonUtils::parse(response, doc)) {
    LOG_W(LOG_TAG_NET, "<< schedule create: parse failed (%d bytes)", response.length());
    return false;
  }
  JsonObject data = doc["data"].as<JsonObject>();
  if (data.isNull()) {
    LOG_W(LOG_TAG_NET, "<< schedule create: response missing 'data'");
    return false;
  }
  const String createdId = data["id"] | "";
  const String createdTime = data["time"] | "";
  const String createdDate = data["targetDate"] | "";
  if (out) {
    out->id = createdId;
    out->title = data["title"] | "";
    out->time = createdTime;
    out->targetDate = createdDate;
    out->type = data["type"] | "";
    out->mode = data["mode"] | "";
    out->verified = (createdId.length() > 0);
  }
  LOG_I(LOG_TAG_NET, "<< schedule created: id=%s time=%s date=%s type=%s",
        createdId.c_str(), createdTime.c_str(), createdDate.c_str(),
        out ? out->type.c_str() : "");
  return true;
}

// ─── Manifest ────────────────────────────────────────────────────────────────

bool WebApiClient::fetchManifest(std::vector<ManifestItem> &outItems) {
  if (!isPaired()) return false;

  String deviceId = ConfigManager::getString(ConfigManager::KEY_DEVICE_ID, "");
  String url = s_backendUrl + "/media/manifest?deviceId=" + deviceId;

  HttpConn conn;
  HTTPClient &http = conn.http;
  if (!conn.begin(url)) return false;
  addAuthHeaders(http);

  int code = http.GET();
  if (code != 200) {
    LOG_W(LOG_TAG_NET, "Manifest fetch failed: HTTP %d", code);
    http.end();
    return false;
  }

  String response = http.getString();
  http.end();

  // Parse JSON items array (simplified — use ArduinoJson in production)
  // TODO: full ArduinoJson parse
  LOG_I(LOG_TAG_NET, "Manifest fetched (%d bytes)", response.length());
  return true;
}

// ─── Media download ──────────────────────────────────────────────────────────

bool WebApiClient::downloadMedia(const String &mediaId, const String &localPath,
                                  size_t expectedSize,
                                  DownloadProgressCallback onProgress,
                                  const DownloadProgressContext *progressContext) {
  if (!isPaired()) return false;

  String url = MdnsResolver::resolveUrl(s_backendUrl + "/media/" + mediaId + "/download");

  HttpConn conn;
  HTTPClient &http = conn.http;
  http.setConnectTimeout(10000);   // 10s connect timeout
  http.setTimeout(60000);          // 60s read timeout (large files)
  if (!conn.begin(url)) return false;
  addAuthHeaders(http);

  int code = http.GET();
  if (code != 200) {
    LOG_W(LOG_TAG_NET, "Media download failed: HTTP %d", code);
    http.end();
    return false;
  }

  // Determine expected size: prefer the Content-Length header, fall back to
  // the caller-supplied expectedSize (from the heartbeat download list).
  int contentLen = http.getSize();   // -1 if unknown
  size_t want = (contentLen > 0) ? (size_t)contentLen : expectedSize;

  // Stream to SD card. localPath is firmware-facing ("/sdcard/...");
  // SD_MMC needs the card-relative form — SDManager::normalizePath maps it
  // (mountpoint + path are joined by the FS layer, so a leading "/sdcard"
  // here would otherwise become "/sdcard/sdcard/..." and fail with ENOENT).
  File file = SD_MMC.open(SDManager::normalizePath(localPath), "w");
  if (!file) {
    // open("w") fails when the parent folder is missing (the caller's mkdir
    // is best-effort) or a stale/corrupt FAT entry from a previous crash
    // occupies the path (including a same-named FILE where the folder should
    // be). Heal each cause, then retry ONCE before giving up.
    int lastSlash = localPath.lastIndexOf('/');
    if (lastSlash > 0) {
      String parentDir = localPath.substring(0, lastSlash);
      if (!SDManager::exists(parentDir)) {
        LOG_W(LOG_TAG_NET, "Download folder missing — creating %s", parentDir.c_str());
        errno = 0;
        bool made = SDManager::mkdir(parentDir);
        if (!made) {
          LOG_E(LOG_TAG_NET, "mkdir(%s) FAILED (errno=%d %s)",
                parentDir.c_str(), errno, strerror(errno));
        }
      } else {
        File d = SD_MMC.open(SDManager::normalizePath(parentDir), "r");
        bool isDir = d && d.isDirectory();
        d.close();
        if (!isDir) {
          LOG_W(LOG_TAG_NET, "%s exists but is not a folder — replacing it",
                parentDir.c_str());
          SDManager::remove(parentDir);
          SDManager::mkdir(parentDir);
        }
      }
    }
    if (SDManager::exists(localPath)) {
      LOG_W(LOG_TAG_NET, "Removing stale entry blocking download path: %s", localPath.c_str());
      SDManager::remove(localPath);
    }
    errno = 0;
    file = SD_MMC.open(SDManager::normalizePath(localPath), "w");
    if (!file) {
      LOG_E(LOG_TAG_NET, "Cannot create file: %s (errno=%d %s, free=%lu KB of %lu KB)",
            localPath.c_str(), errno, strerror(errno),
            (unsigned long)((SD_MMC.totalBytes() - SD_MMC.usedBytes()) / 1024),
            (unsigned long)(SD_MMC.totalBytes() / 1024));
      http.end();
      return false;
    }
  }

  // ─── Fixed streaming loop ───────────────────────────────────────────────
  // The previous loop used `while (http.connected() && ...)` which exited
  // immediately when the backend closed the TCP connection after streaming
  // — but data was still buffered in WiFiClient, so the file stayed 0 bytes.
  // The correct pattern: keep reading while there is data available OR the
  // stream is still connected. When the server closes the connection, the
  // remaining buffered bytes are still readable via available()/readBytes().
  WiFiClient *stream = http.getStreamPtr();
  // Heap buffer, not stack: loopTask has only 8 KB, and the HTTPS read path
  // (mbedtls decrypt frames inside readBytes) plus a 4 KB stack buffer
  // together overflowed it — "Stack canary watchpoint triggered (loopTask)".
  static const size_t kBufSize = 4096;
  std::unique_ptr<uint8_t[]> buf(new uint8_t[kBufSize]);
  size_t totalWritten = 0;

  while (true) {
    size_t avail = stream->available();
    if (avail > 0) {
      size_t toRead = (avail < kBufSize) ? avail : kBufSize;
      int readLen = stream->readBytes(buf.get(), toRead);
      if (readLen > 0) {
        size_t wr = file.write(buf.get(), readLen);
        totalWritten += wr;
        if (wr != (size_t)readLen) {
          LOG_E(LOG_TAG_NET, "SD write short: wrote %u of %d (disk full?)",
                (unsigned)wr, readLen);
          break;
        }
      }
    } else {
      // No data available right now. If the stream is no longer connected,
      // the server has finished (and flushed) — we're done.
      if (!http.connected()) break;
      // Still connected but no data yet — yield briefly.
      vTaskDelay(pdMS_TO_TICKS(10));
    }

    // Report live progress once per loop pass so the download screen tracks
    // real bytes on the wire instead of sitting at 0% until the file ends.
    // The callback throttles its own display updates; the no-data pass also
    // lets an indeterminate indicator keep animating between data bursts.
    if (onProgress) onProgress(totalWritten, want, progressContext);
  }

  // Flush any buffered writes to the SD card before closing.
  file.flush();
  file.close();
  http.end();

  // ─── Size verification ──────────────────────────────────────────────────
  // If we know the expected size, verify the written file matches. A
  // mismatch (0 bytes, partial) means the download failed — delete the
  // corrupt/empty file so the backend re-queues it on the next heartbeat.
  if (want > 0 && totalWritten != want) {
    LOG_E(LOG_TAG_NET, "Download size mismatch: got %u, expected %u — deleting partial file",
          (unsigned)totalWritten, (unsigned)want);
    SD_MMC.remove(SDManager::normalizePath(localPath));
    return false;
  }

  if (totalWritten == 0) {
    LOG_E(LOG_TAG_NET, "Downloaded 0 bytes — deleting empty file");
    SD_MMC.remove(SDManager::normalizePath(localPath));
    return false;
  }

  LOG_I(LOG_TAG_NET, "Downloaded OK: %s -> %s (%u bytes)",
        mediaId.c_str(), localPath.c_str(), (unsigned)totalWritten);
  return true;
}

// ─── AI Recordings ─────────────────────────────────────────────────────────

bool WebApiClient::uploadAiRecording(const String &recordingId,
                                       const String &datetime,
                                       uint32_t durationMs,
                                       const uint8_t *wavData, size_t wavSize) {
  if (!isPaired()) return false;
  if (!wavData || wavSize == 0) return false;

  String url = MdnsResolver::resolveUrl(s_backendUrl + "/device/ai-recordings/upload");
  LOG_I(LOG_TAG_NET, ">> POST %s (recordingId=%s, size=%u)",
        url.c_str(), recordingId.c_str(), (unsigned)wavSize);

  // Build multipart form data body in memory.
  // A 60s WAV at 16kHz 16-bit ≈ 1.92 MB + overhead ≈ 1.95 MB.
  // ESP32-S3 with 8 MB PSRAM handles this easily.
  String boundary = "----AIBoundary" + String(millis());

  // Build text field headers
  String preamble = "";
  preamble += "--" + boundary + "\r\n";
  preamble += "Content-Disposition: form-data; name=\"recordingId\"\r\n\r\n";
  preamble += recordingId + "\r\n";
  preamble += "--" + boundary + "\r\n";
  preamble += "Content-Disposition: form-data; name=\"datetime\"\r\n\r\n";
  preamble += datetime + "\r\n";
  preamble += "--" + boundary + "\r\n";
  preamble += "Content-Disposition: form-data; name=\"durationMs\"\r\n\r\n";
  preamble += String(durationMs) + "\r\n";
  // File field header
  preamble += "--" + boundary + "\r\n";
  preamble += "Content-Disposition: form-data; name=\"file\"; filename=\"" + recordingId + ".wav\"\r\n";
  preamble += "Content-Type: audio/wav\r\n\r\n";

  String epilogue = "\r\n--" + boundary + "--\r\n";

  size_t preambleLen = preamble.length();
  size_t epilogueLen = epilogue.length();
  size_t totalLen = preambleLen + wavSize + epilogueLen;

  uint8_t *fullBody = (uint8_t *)ps_malloc(totalLen);
  if (!fullBody) {
    fullBody = (uint8_t *)malloc(totalLen);
  }
  if (!fullBody) {
    LOG_E(LOG_TAG_NET, "uploadAiRecording: cannot alloc %u bytes", (unsigned)totalLen);
    return false;
  }

  memcpy(fullBody, preamble.c_str(), preambleLen);
  memcpy(fullBody + preambleLen, wavData, wavSize);
  memcpy(fullBody + preambleLen + wavSize, epilogue.c_str(), epilogueLen);

  HttpConn conn;
  HTTPClient &http = conn.http;
  s_lastStatusCode = 0;
  if (!conn.begin(url)) {
    LOG_E(LOG_TAG_NET, "<< uploadAiRecording http.begin() FAILED for %s", url.c_str());
    free(fullBody);
    return false;
  }
  addAuthHeaders(http);
  http.addHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
  http.setTimeout(30000); // 30s timeout for upload
  http.setConnectTimeout(10000);

  int code = http.POST(fullBody, totalLen);
  s_lastStatusCode = code;
  free(fullBody);

  if (code != 200 && code != 201) {
    http.end();
    LOG_W(LOG_TAG_NET, "<< uploadAiRecording HTTP %d (failed)", code);
    return false;
  }

  String response = http.getString();
  http.end();

  LOG_I(LOG_TAG_NET, "<< uploadAiRecording HTTP %d OK (%d bytes)", code, response.length());
  return true;
}

// ─── OTA ─────────────────────────────────────────────────────────────────────

bool WebApiClient::checkOtaUpdate(const String &currentVersion, String &outUrl,
                                   String &outVersion) {
  if (!isPaired()) return false;

  String url = s_backendUrl + "/ota/check?currentVersion=" + currentVersion;

  HttpConn conn;
  HTTPClient &http = conn.http;
  if (!conn.begin(url)) return false;
  addAuthHeaders(http);

  int code = http.GET();
  if (code != 200) {
    http.end();
    return false;
  }

  String response = http.getString();
  http.end();

  // Check if updateAvailable is true
  if (response.indexOf("\"updateAvailable\":true") < 0) {
    return false;
  }

  // Extract version
  outVersion = extractJsonField(response, "version");
  outUrl = s_backendUrl + "/ota/" + outVersion;

  LOG_I(LOG_TAG_NET, "OTA update available: %s", outVersion.c_str());
  return true;
}

// ─── Pairing ─────────────────────────────────────────────────────────────────

bool WebApiClient::probePairingState(const String &deviceId, bool &outPaired) {
  // Short-timeout one-shot probe: runs BEFORE any pairing attempts and must
  // never delay boot when the backend is unreachable. On a connection-level
  // failure it tries the OTHER known backend URL once (so an unpaired device
  // with a stale stored URL can still find the production backend — the
  // heartbeat/ai-config fallbacks below only run for PAIRED devices).
  String url = MdnsResolver::resolveUrl(s_backendUrl + "/device/pairing-state/" + deviceId);
  LOG_I(LOG_TAG_NET, ">> GET %s", url.c_str());

  // HTTPS-aware: the production backend (heynonu.com) is https://, so the
  // probe attaches a CA-pinned WiFiClientSecure for https URLs and a plain
  // WiFiClient otherwise — via HttpConn (heap transports, NOT stack objects:
  // this runs on the same 8 KB loopTask stack the media download overflowed).
  // The 3 s one-shot timeout semantics are unchanged.
  HttpConn conn;
  HTTPClient &http = conn.http;
  int code = 0;
  String response;
  const String prevUrl = s_backendUrl;
  for (int attempt = 0; attempt < 2; attempt++) {
    if (attempt == 1) {
      const String other = backendFallback("pairing-state");
      if (other.isEmpty()) break;
      s_backendUrl = other;
      url = MdnsResolver::resolveUrl(s_backendUrl + "/device/pairing-state/" + deviceId);
      LOG_I(LOG_TAG_NET, ">> GET %s", url.c_str());
    }
    if (!conn.begin(url)) {
      LOG_E(LOG_TAG_NET, "<< pairing-state http.begin() FAILED for %s", url.c_str());
      if (attempt == 1) s_backendUrl = prevUrl;  // fallback never answered
      continue;
    }
    // Plain http keeps the original 3 s connect budget. For https the same
    // budget must also cover the TLS handshake inside connect(), so it is
    // widened — the probe remains one-shot and bounded, just realistically so.
    http.setConnectTimeout(url.startsWith("https://") ? 8000 : 3000);

    code = http.GET();
    response = (code > 0) ? http.getString() : "";
    http.end();
    if (code > 0) {
      if (attempt == 1) {
        // Fallback proven reachable — remember it (NVS write, once).
        ConfigManager::setString(ConfigManager::KEY_BACKEND_URL, s_backendUrl);
        LOG_I(LOG_TAG_NET, "<< pairing-state: fallback reachable — backend URL now %s",
          s_backendUrl.c_str());
      }
      break;
    }
  }

  LOG_I(LOG_TAG_NET, "<< pairing-state HTTP %d (%d bytes)", code, response.length());
  if (code != 200) {
    return false;
  }

  // The envelope returns "paired" as a JSON BOOLEAN ({"data":{"paired":true}}),
  // not a quoted string. extractJsonField() is a string-only extractor — it
  // searches for a '"' after the colon, which for a boolean would swallow the
  // NEXT field's opening quote and always yield garbage (never "true"), so a
  // genuinely paired device was misread as unpaired and sent into pairing
  // mode. Parse the boolean directly instead.
  int pairedIdx = response.indexOf("\"paired\"");
  if (pairedIdx < 0) {
    LOG_W(LOG_TAG_NET, "<< pairing-state: 'paired' field missing in response");
    return false;
  }
  int colonIdx = response.indexOf(':', pairedIdx);
  if (colonIdx < 0) {
    LOG_W(LOG_TAG_NET, "<< pairing-state: malformed response (no colon after 'paired')");
    return false;
  }
  // Skip whitespace between ':' and the value (manual check — no ctype dep).
  int valIdx = colonIdx + 1;
  while (valIdx < (int)response.length()) {
    char c = response.charAt(valIdx);
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
    valIdx++;
  }
  outPaired = response.substring(valIdx, valIdx + 4) == "true";
  LOG_I(LOG_TAG_NET, "<< pairing-state: backend says paired=%s",
    outPaired ? "true" : "false");
  return true;
}

bool WebApiClient::registerDevice(const String &deviceId, const String &deviceName,
                                    const String &otp, const String &firmware,
                                    String *outToken) {
  // Resolve the .local hostname first: the ESP32's lwIP DNS stack cannot
  // resolve mDNS/.local names on its own, and every other backend call here
  // goes through MdnsResolver for exactly that reason. Skipping it made the
  // pairing endpoints fail with HTTP -1 (connection error) even though the
  // backend was reachable — the device then never learned it had been paired.
  String url = MdnsResolver::resolveUrl(s_backendUrl + "/device/register");
  LOG_I(LOG_TAG_NET, ">> POST %s (deviceId=%s, otpLen=%d, claimIfPaired=%s)",
    url.c_str(), deviceId.c_str(), otp.length(),
    outToken ? "true" : "false");

  HttpConn conn;
  HTTPClient &http = conn.http;
  s_lastStatusCode = 0;
  if (!conn.begin(url)) {
    LOG_E(LOG_TAG_NET, "<< register http.begin() FAILED for %s", url.c_str());
    return false;
  }
  http.addHeader("Content-Type", "application/json");

  // Omit the otp field entirely when empty: an already-paired device in
  // recovery (claimIfPaired=true) has no OTP, and the backend schema only
  // accepts 6-digit strings (an empty string would be rejected).
  String body = String("{") +
    "\"deviceId\":\"" + deviceId + "\"," +
    "\"deviceName\":\"" + deviceName + "\",";
  if (otp.length() > 0) {
    body += "\"otp\":\"" + otp + "\",";
  }
  body += "\"firmware\":\"" + firmware + "\"," +
    "\"claimIfPaired\":" + (outToken ? "true" : "false") +
    "}";

  int code = http.POST(body);
  s_lastStatusCode = code;
  String response = (code > 0) ? http.getString() : "";
  http.end();

  // Self-healing fallback: mirrors probePairingState above — on connection
  // failure, switch to the other known URL and retry once (headers re-added
  // by the retry begin()). Persist only when the fallback responds.
  if (code <= 0) {
    const String other = backendFallback("register");
    if (!other.isEmpty()) {
      const String prevUrl = s_backendUrl;
      s_backendUrl = other;
      if (conn.begin(MdnsResolver::resolveUrl(s_backendUrl + "/device/register"))) {
        http.addHeader("Content-Type", "application/json");
        code = http.POST(body);
        s_lastStatusCode = code;
        response = (code > 0) ? http.getString() : "";
      }
      http.end();
      if (code > 0) {
        ConfigManager::setString(ConfigManager::KEY_BACKEND_URL, s_backendUrl);
        LOG_I(LOG_TAG_NET, "<< register: fallback reachable — backend URL now %s",
          s_backendUrl.c_str());
      } else {
        s_backendUrl = prevUrl;
      }
    }
  }

  LOG_I(LOG_TAG_NET, "<< register HTTP %d (%d bytes)", code, response.length());

  if (code != 200 && code != 201) {
    LOG_W(LOG_TAG_NET, "Device register failed: HTTP %d resp='%s'", code,
      response.substring(0, 120).c_str());
    return false;
  }

  if (outToken) {
    *outToken = extractJsonField(response, "deviceToken");
  }

  LOG_I(LOG_TAG_NET, "Device registered OK (tokenReceived=%s)",
    (outToken && outToken->length() > 0) ? "yes" : "no");
  return true;
}

bool WebApiClient::claimToken(const String &deviceId, const String &otp,
                                String &outToken) {
  // Same .local resolution as registerDevice — see the note there.
  String url = MdnsResolver::resolveUrl(s_backendUrl + "/device/claim");
  LOG_I(LOG_TAG_NET, ">> POST %s (deviceId=%s, otpLen=%d)",
    url.c_str(), deviceId.c_str(), otp.length());

  HttpConn conn;
  HTTPClient &http = conn.http;
  s_lastStatusCode = 0;
  if (!conn.begin(url)) {
    LOG_E(LOG_TAG_NET, "<< claim http.begin() FAILED for %s", url.c_str());
    return false;
  }
  http.addHeader("Content-Type", "application/json");

  String body = "{\"deviceId\":\"" + deviceId + "\",\"otp\":\"" + otp + "\"}";

  int code = http.POST(body);
  s_lastStatusCode = code;
  String response = (code > 0) ? http.getString() : "";
  http.end();

  // Self-healing fallback: same pattern as register above.
  if (code <= 0) {
    const String other = backendFallback("claim");
    if (!other.isEmpty()) {
      const String prevUrl = s_backendUrl;
      s_backendUrl = other;
      if (conn.begin(MdnsResolver::resolveUrl(s_backendUrl + "/device/claim"))) {
        http.addHeader("Content-Type", "application/json");
        code = http.POST(body);
        s_lastStatusCode = code;
        response = (code > 0) ? http.getString() : "";
      }
      http.end();
      if (code > 0) {
        ConfigManager::setString(ConfigManager::KEY_BACKEND_URL, s_backendUrl);
        LOG_I(LOG_TAG_NET, "<< claim: fallback reachable — backend URL now %s",
          s_backendUrl.c_str());
      } else {
        s_backendUrl = prevUrl;
      }
    }
  }

  LOG_I(LOG_TAG_NET, "<< claim HTTP %d (%d bytes)", code, response.length());

  if (code != 200 && code != 201) {
    LOG_D(LOG_TAG_NET, "Claim not ready yet: HTTP %d resp='%s'", code,
      response.substring(0, 120).c_str());
    return false;
  }

  outToken = extractJsonField(response, "deviceToken");
  if (outToken.length() == 0) {
    LOG_E(LOG_TAG_NET, "Claim response missing deviceToken: '%s'",
      response.substring(0, 120).c_str());
    return false;
  }

  LOG_I(LOG_TAG_NET, "Token claimed from backend (len=%d)", outToken.length());
  return true;
}

bool WebApiClient::verifyOtp(const String &deviceId, const String &otp,
                               String &outToken) {
  String url = s_backendUrl + "/devices/pair";

  HttpConn conn;
  HTTPClient &http = conn.http;
  if (!conn.begin(url)) return false;
  http.addHeader("Content-Type", "application/json");

  // Need a user JWT for pairing — in practice the parent app sends this.
  // For device-initiated pairing, the backend provides a /device/pair endpoint.
  // This is a simplified flow.
  String body = "{\"deviceId\":\"" + deviceId + "\",\"otp\":\"" + otp + "\"}";

  int code = http.POST(body);
  if (code != 200 && code != 201) {
    LOG_W(LOG_TAG_NET, "Pairing failed: HTTP %d", code);
    http.end();
    return false;
  }

  String response = http.getString();
  http.end();

  outToken = extractJsonField(response, "deviceToken");
  if (outToken.length() == 0) {
    LOG_E(LOG_TAG_NET, "Pairing response missing deviceToken");
    return false;
  }

  LOG_I(LOG_TAG_NET, "Pairing successful, token received");
  return true;
}

// ─── Helpers ─────────────────────────────────────────────────────────────────

String WebApiClient::extractJsonField(const String &json, const String &field) {
  String needle = "\"" + field + "\"";
  int idx = json.indexOf(needle);
  if (idx < 0) return "";

  int colonIdx = json.indexOf(':', idx);
  int quoteStart = json.indexOf('"', colonIdx + 1);
  int quoteEnd = json.indexOf('"', quoteStart + 1);

  if (quoteStart < 0 || quoteEnd < 0) return "";
  return json.substring(quoteStart + 1, quoteEnd);
}
