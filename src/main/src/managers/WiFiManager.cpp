/**
 * WiFiManager.cpp — Wi-Fi connection + captive portal setup.
 * See: docs/FIRMWARE_DESIGN.md §4.2
 */
#include "WiFiManager.h"
#include "ConfigManager.h"
#include "EventBus.h"
#include "src/config/defaults.h"
#include "src/config/pins.h"
#include "src/utils/logger.h"

#include <WiFi.h>
#include <ESPmDNS.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <HTTPClient.h>
#include <WiFiClient.h>
#include <memory>
#include <vector>
#include <algorithm>

static WebServer *s_server = nullptr;
static DNSServer *s_dns = nullptr;

// Async network-scan + portal connection state
static unsigned long s_lastScanRequest = 0;
static unsigned long s_portalConnectedMs = 0;

// JSON-escape an SSID for embedding in the /scan response.
static String jsonEscape(const String &in) {
  String out;
  out.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); ++i) {
    char c = in.charAt(i);
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b";  break;
      case '\f': out += "\\f";  break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if ((unsigned char)c < 0x20) {
          char buf[7];
          snprintf(buf, sizeof(buf), "\\u%04X", (unsigned char)c);
          out += buf;
        } else {
          out += c;
        }
    }
  }
  return out;
}

// Build the JSON network list for the portal page. Handles the async scan
// lifecycle: returns the current results ("" count while a scan is running)
// and restarts scans periodically so new networks appear while the page is
// open. Results are sorted by signal strength and hidden SSIDs are skipped.
static String buildNetsJson() {
  int8_t res = WiFi.scanComplete();
  if (res == WIFI_SCAN_FAILED) {
    // No scan has ever run (or the radio reset) — start one for next time.
    WiFi.scanNetworks(true);
    s_lastScanRequest = millis();
  }

  // Restart the scan every 15 s so the list stays fresh while open.
  unsigned long now = millis();
  if (now - s_lastScanRequest > 15000UL) {
    s_lastScanRequest = now;
    WiFi.scanNetworks(true);
  }

  struct Net { String ssid; int32_t rssi; bool secure; };
  std::vector<Net> nets;
  if (res > 0) {
    nets.reserve(res);
    for (int i = 0; i < res; ++i) {
      String ssid = WiFi.SSID(i);
      if (ssid.length() == 0) continue;  // skip hidden networks
      nets.push_back({ ssid, WiFi.RSSI(i),
                       WiFi.encryptionType(i) != WIFI_AUTH_OPEN });
    }
    std::sort(nets.begin(), nets.end(),
              [](const Net &a, const Net &b) { return a.rssi > b.rssi; });
    WiFi.scanDelete();  // free the scan buffer for the next scan
  }

  String json = "[";
  bool first = true;
  for (auto &n : nets) {
    if (!first) json += ",";
    first = false;
    json += String("{\"ssid\":\"") + jsonEscape(n.ssid) +
            "\",\"rssi\":" + String(n.rssi) +
            ",\"secure\":" + (n.secure ? "true" : "false") + "}";
  }
  json += "]";
  return json;
}

// Portal handoff after a successful setup (defined at end of file).
static void switchToStaAfterPortal();

bool WiFiManager::s_setupPortalActive = false;
unsigned long WiFiManager::s_lastReconnectAttempt = 0;
unsigned long WiFiManager::s_lastRSSICheck = 0;
int WiFiManager::s_retryCount = 0;
bool WiFiManager::s_wasConnected = false;
bool WiFiManager::s_portalSaveRequested = false;
bool WiFiManager::s_portalRecovery = false;
unsigned long WiFiManager::s_portalInternetCheckMs = 0;

// ─── Captive portal HTML ─────────────────────────────────────────────────────
static const char SETUP_PAGE[] PROGMEM = R"HTML(
<!DOCTYPE html>
<html>
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>HeyNonu Device Setup</title>
  <style>
    body { font-family: sans-serif; max-width: 400px; margin: 40px auto; padding: 20px; }
    h1 { font-size: 1.4em; color: #4f46e5; }
    input { width: 100%; padding: 10px; margin: 8px 0; box-sizing: border-box; }
    button { width: 100%; padding: 12px; background: #4f46e5; color: #fff; border: none; border-radius: 4px; font-size: 1em; cursor: pointer; }
    button.secondary { background: #e5e7eb; color: #374151; }
    .net { display: flex; align-items: center; justify-content: space-between; padding: 10px 12px; border: 1px solid #e5e7eb; border-radius: 6px; margin: 6px 0; cursor: pointer; }
    .net:active { background: #eef2ff; }
    .net .name { overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
    .meta { color: #6b7280; font-size: 0.85em; white-space: nowrap; margin-left: 8px; }
    .badge { color: #b45309; font-size: 0.8em; margin-left: 6px; }
    #status { margin-top: 12px; font-weight: 600; }
    small.hint { color: #6b7280; }
  </style>
</head>
<body>
  <h1>HeyNonu Device Setup</h1>
  <p>Select your Wi-Fi network and enter its password to connect the device:</p>
  <div id="nets"><p>Scanning for networks…</p></div>
  <button class="secondary" onclick="location.reload()">↻ Rescan</button>
  <details style="margin-top:12px"><summary>Network not listed?</summary>
    <form action="/save" method="POST" style="margin-top:8px">
      <label>Wi-Fi Name (SSID)</label>
      <input type="text" name="ssid">
      <label>Password</label>
      <input type="password" name="pass">
      <button type="submit">Save & Connect</button>
    </form>
  </details>
  <div id="status"></div>
  <script>
    var nets = %NETS_JSON%;
    var box = document.getElementById('nets');
    if (!nets.length) { box.innerHTML = '<p>No networks found yet — tap Rescan.</p>'; }
    nets.forEach(function(n) {
      var d = document.createElement('div');
      d.className = 'net';
      var bars = n.rssi > -55 ? '▮▮▮' : (n.rssi > -67 ? '▮▮▯' : '▮▯▯');
      d.innerHTML = '<span class="name">' + bars + ' ' + n.ssid +
        (n.secure ? '<span class="badge">🔒</span>' : '') +
        '</span><span class="meta">' + n.rssi + ' dBm</span>';
      d.onclick = function() {
        var pw = prompt('Password for ' + n.ssid); 
        if (pw === null) return;
        var f = document.createElement('form');
        f.method = 'POST'; f.action = '/save';
        function add(k, v) { var i = document.createElement('input'); i.type = 'hidden'; i.name = k; i.value = v; f.appendChild(i); }
        add('ssid', n.ssid); add('pass', pw);
        document.body.appendChild(f); f.submit();
      };
      box.appendChild(d);
    });
  </script>
</body>
</html>
)HTML";

// Setup page with the current scan results injected.
static String pageWithNets() {
  String page = String(SETUP_PAGE);
  page.replace("%NETS_JSON%", buildNetsJson());
  return page;
}

// Shown after /save while the browser polls /status for the connection result.
static const char SAVE_ACK_PAGE[] PROGMEM = R"HTML(
<!DOCTYPE html>
<html>
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>Connecting…</title>
  <style>
    body { font-family: sans-serif; max-width: 400px; margin: 40px auto; padding: 20px; text-align: center; }
    h1 { color: #4f46e5; }
    #st { font-size: 1.1em; margin-top: 16px; font-weight: 600; }
    .ok { color: #16a34a; } .wait { color: #b45309; }
  </style>
</head>
<body>
  <h1>HeyNonu Device Setup</h1>
  <div id="st" class="wait">Connecting the device to Wi-Fi…</div>
  <script>
    var st = document.getElementById('st');
    var tries = 0;
    var timer = setInterval(function() {
      fetch('/status').then(function(r){ return r.json(); }).then(function(j) {
        if (j.wifi) {
          clearInterval(timer);
          st.className = 'ok';
          st.textContent = '✓ Connected! The device will continue setup on its screen.';
          var parts = j.ip.split('|');
          if (parts.length > 1 && parts[1]) {
            var p = document.createElement('p');
            p.textContent = 'Joined network: ' + parts[1];
            document.body.appendChild(p);
          }
        } else if (++tries > 40) {
          clearInterval(timer);
          st.textContent = 'Could not connect — check the password and try again.';
        }
      }).catch(function(){});
    }, 1000);
  </script>
</body>
</html>
)HTML";

void WiFiManager::begin(bool forceSetup) {
  // ── Manual recovery: BOOT pressed inside the 3 s startup window ──────────
  // The user explicitly asked to reconfigure, so the saved network is NOT
  // tried at all: the SAME first-boot setup portal opens immediately, even
  // when saved credentials exist. Everything downstream (SSID/password, page,
  // /save, credential storage) is the existing initial-configuration flow.
  if (forceSetup) {
    LOG_I(LOG_TAG_WIFI, "BOOT recovery: skipping saved network, opening setup portal");
    startSetupPortal(false);
    return;
  }

  String ssid = ConfigManager::getString(ConfigManager::KEY_WIFI_SSID);
  String pass = ConfigManager::getString(ConfigManager::KEY_WIFI_PASS);

  if (ssid.length() == 0) {
    LOG_I(LOG_TAG_WIFI, "No Wi-Fi credentials, starting setup portal");
    startSetupPortal(false);
    return;
  }

  // STA mode
  WiFi.mode(WIFI_STA);
  // Reduced TX power for audio-upload stability (proven in the reference example)
  WiFi.setTxPower(WIFI_POWER_2dBm);

  LOG_I(LOG_TAG_WIFI, "Connecting to SSID: %s", ssid.c_str());
  WiFi.begin(ssid.c_str(), pass.c_str());

  // Bounded association attempt — the saved network is NEVER retried
  // indefinitely at boot.
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_CONNECT_TIMEOUT_MS) {
    delay(250);
    Serial.print(".");
  }

  if (WiFi.status() != WL_CONNECTED) {
    LOG_W(LOG_TAG_WIFI,
      "Saved network unavailable after %lu ms — starting setup portal",
      (unsigned long)(millis() - start));
    startSetupPortal(true);
    return;
  }

  // ── Internet verification ────────────────────────────────────────────────
  // An associated IP (DHCP lease) is NOT proof of connectivity: the router can
  // be up with no WAN, or a captive portal can swallow traffic. Probe the real
  // internet with whatever is left of the 10 s boot budget (capped at the
  // probe timeout, with a floor so a late association still gets a fair
  // check); without internet the device cannot do anything useful, so the SAME
  // recovery portal takes over exactly like a failed connection.
  unsigned long elapsed = millis() - start;
  unsigned long remaining = elapsed < WIFI_CONNECT_TIMEOUT_MS
    ? WIFI_CONNECT_TIMEOUT_MS - elapsed : 0;
  unsigned long probeBudget = remaining < WIFI_INTERNET_CHECK_TIMEOUT_MS
    ? remaining : WIFI_INTERNET_CHECK_TIMEOUT_MS;
  if (probeBudget < 1500) probeBudget = 1500;  // shorter than this proves nothing

  if (!hasInternetAccess(probeBudget)) {
    LOG_W(LOG_TAG_WIFI,
      "Wi-Fi connected (%s, RSSI %d dBm) but internet unreachable — starting setup portal",
      WiFi.localIP().toString().c_str(), WiFi.RSSI());
    startSetupPortal(true);
    return;
  }

  stopSetupPortal();
  LOG_I(LOG_TAG_WIFI, "Connected! IP: %s, RSSI: %d dBm",
    WiFi.localIP().toString().c_str(), WiFi.RSSI());

  // Initialize the responder after every successful STA connection. The
  // ESP32 mDNS socket belongs to the old network interface after a link
  // loss, so it must be recreated before backend .local lookups resume.
  MDNS.end();
  if (MDNS.begin("ai-kids-device")) {
    LOG_I(LOG_TAG_WIFI, "mDNS responder started (ai-kids-device.local)");
  } else {
    LOG_W(LOG_TAG_WIFI, "mDNS responder init failed");
  }
  s_wasConnected = true;
  s_retryCount = 0;
  EventBus::publish(EventTopic::WifiConnected);
}

void WiFiManager::tick() {
  // Keep the setup page responsive, but never let it disable retries of the
  // saved STA credentials. This is important after a transient outage.
  if (s_setupPortalActive) {
    if (s_dns) s_dns->processNextRequest();
    if (s_server) s_server->handleClient();

    // One-shot success window: when the STA link comes up after /save, keep
    // the portal alive briefly so the phone's /status poll can receive
    // "connected" and the onboarding voice prompt can play, then close the
    // SoftAP (switchToStaAfterPortal) for a stable connection.
    if (s_portalConnectedMs != 0 && millis() - s_portalConnectedMs > 7000UL) {
      s_portalConnectedMs = 0;
      switchToStaAfterPortal();
    }
  }

  // Reconnection logic. Retry indefinitely; the portal is a setup aid, not a
  // terminal AP-only state.
  if (WiFi.status() != WL_CONNECTED) {
    if (s_wasConnected) {
      s_wasConnected = false;
      MDNS.end();
      EventBus::publish(EventTopic::WifiDisconnected);
    }
    unsigned long now = millis();
    if (now - s_lastReconnectAttempt > 5000) {
      s_lastReconnectAttempt = now;
      s_retryCount++;
      LOG_W(LOG_TAG_WIFI, "Disconnected, retry %d...", s_retryCount);

      String ssid = ConfigManager::getString(ConfigManager::KEY_WIFI_SSID);
      String pass = ConfigManager::getString(ConfigManager::KEY_WIFI_PASS);
      if (ssid.length() > 0) {
        if (s_setupPortalActive) WiFi.mode(WIFI_AP_STA);
        WiFi.begin(ssid.c_str(), pass.c_str());
      }
    }
    return;
  }

  // Connected — recreate mDNS after a runtime recovery. During portal setup
  // the SoftAP stays up for a short success window so the browser's /status
  // poll can still receive "connected"; it is closed by the window expiry
  // (switchToStaAfterPortal) rather than immediately.
  if (!s_wasConnected || s_retryCount > 0) {
    s_retryCount = 0;
    s_wasConnected = true;

    if (s_setupPortalActive && !s_portalSaveRequested) {
      // Recovery portal: the OLD saved network just associated (the link may
      // never have dropped, only the internet was missing) or the user forced
      // setup with BOOT. That must NOT be read as "device online" and must NOT
      // close the hotspot — the parent still needs the config page. This is
      // what previously tore the recovery AP down 7 s after boot.
      LOG_I(LOG_TAG_WIFI,
        "Portal: saved network associated — keeping hotspot open until internet is verified");
    } else {
      if (s_setupPortalActive && s_portalConnectedMs == 0) {
        s_portalConnectedMs = millis();
        LOG_I(LOG_TAG_WIFI, "Portal: STA link up — success window opened");
      } else if (!s_setupPortalActive) {
        stopSetupPortal();
      }
      MDNS.end();
      if (MDNS.begin("ai-kids-device")) {
        LOG_I(LOG_TAG_WIFI, "mDNS restarted after Wi-Fi recovery");
      } else {
        LOG_W(LOG_TAG_WIFI, "mDNS restart failed after Wi-Fi recovery");
      }
      LOG_I(LOG_TAG_WIFI, "Reconnected! IP: %s", WiFi.localIP().toString().c_str());
      EventBus::publish(EventTopic::WifiConnected);
    }
  }

  // ── Recovery portal: re-check the real internet ─────────────────────────
  // The hotspot opened because the saved network could not reach the internet.
  // Keep it open, but probe again periodically (bounded to one probe per
  // WIFI_INTERNET_RECHECK_MS) so the device resumes by itself once
  // connectivity returns — no BOOT press, no reboot. The success window from
  // /save is handled separately above and is never overridden here.
  if (s_setupPortalActive && s_portalRecovery && !s_portalSaveRequested &&
      WiFi.status() == WL_CONNECTED &&
      millis() - s_portalInternetCheckMs > WIFI_INTERNET_RECHECK_MS) {
    s_portalInternetCheckMs = millis();
    if (hasInternetAccess(WIFI_INTERNET_RECHECK_TIMEOUT_MS)) {
      LOG_I(LOG_TAG_WIFI, "Portal: internet restored — closing hotspot and resuming");
      switchToStaAfterPortal();
      EventBus::publish(EventTopic::WifiConnected);
    }
  }

  // Periodic RSSI check
  unsigned long now = millis();
  if (now - s_lastRSSICheck > 30000) {
    s_lastRSSICheck = now;
    int rssi = WiFi.RSSI();
    if (rssi < -85) {
      LOG_W(LOG_TAG_WIFI, "Weak signal: %d dBm", rssi);
    }
  }
}

bool WiFiManager::isConnected() {
  return WiFi.status() == WL_CONNECTED && !s_setupPortalActive;
}

bool WiFiManager::hasSavedCredentials() {
  return ConfigManager::getString(ConfigManager::KEY_WIFI_SSID).length() > 0;
}

int WiFiManager::getRSSI() {
  if (!isConnected()) return 0;
  return WiFi.RSSI();
}

String WiFiManager::getIP() {
  if (!isConnected()) return "0.0.0.0";
  return WiFi.localIP().toString();
}

void WiFiManager::startSetupPortal(bool recovery) {
  LOG_I(LOG_TAG_WIFI, "Starting setup portal (AP mode)%s",
    recovery ? " — automatic recovery" : "");

  s_setupPortalActive = true;
  s_wasConnected = false;
  s_portalRecovery = recovery;
  s_portalSaveRequested = false;
  s_portalInternetCheckMs = millis();

  // Build AP SSID from device ID
  String deviceId = ConfigManager::getString(ConfigManager::KEY_DEVICE_ID);
  String apSsid = String(WIFI_AP_SSID_PREFIX) + deviceId;

  // Keep STA available so the saved network can be retried while the portal
  // is open. A transient outage must not require a reboot or reconfiguration.
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(apSsid.c_str());

  LOG_I(LOG_TAG_WIFI, "AP started: %s, IP: %s",
    apSsid.c_str(), WiFi.softAPIP().toString().c_str());

  // DNS server for captive portal (redirect all to this device)
  s_dns = new DNSServer();
  s_dns->start(53, "*", WiFi.softAPIP());

  // Kick off an initial async scan so the network list is ready by the time
  // the parent's phone opens the setup page.
  s_lastScanRequest = millis();
  WiFi.scanNetworks(true /* async */);

  // Web server for setup page
  s_server = new WebServer(80);

  s_server->on("/", []() {
    // %NETS_JSON% is replaced at request time so every page load carries the
    // freshest scan results (the page also auto-rescans via /scan).
    String page = String(SETUP_PAGE);
    page.replace("%NETS_JSON%", buildNetsJson());
    s_server->send(200, "text/html", page);
  });

  // Network list for the setup page (and manual refresh). Triggers a fresh
  // async scan each time it is called; returns whatever is currently known.
  s_server->on("/scan", []() {
    s_lastScanRequest = millis();
    WiFi.scanNetworks(true /* async */);
    s_server->send(200, "application/json", buildNetsJson());
  });

  // Connection status for the setup page: the browser polls this after
  // submitting credentials so the phone shows "connected" while the device
  // joins the network.
  s_server->on("/status", []() {
    wl_status_t st = WiFi.status();
    String ip = (st == WL_CONNECTED)
      ? (WiFi.localIP().toString() + "|" + WiFi.SSID())
      : String("");
    String json = String("{") +
      "\"wifi\":" + String(st == WL_CONNECTED ? "true" : "false") + "," +
      "\"connecting\":" + String(st == WL_DISCONNECTED ? "true" : "false") + "," +
      "\"ip\":\"" + ip + "\"}";
    s_server->send(200, "application/json", json);
  });

  s_server->on("/generate_204", []() {
    s_server->send(200, "text/html", pageWithNets());
  });

  s_server->on("/save", HTTP_POST, []() {
    if (s_server->hasArg("ssid") && s_server->hasArg("pass")) {
      String ssid = s_server->arg("ssid");
      String pass = s_server->arg("pass");

      ConfigManager::setString(ConfigManager::KEY_WIFI_SSID, ssid);
      ConfigManager::setString(ConfigManager::KEY_WIFI_PASS, pass);

      // The parent just supplied credentials: this is the ONLY case where a
      // link-up closes the hotspot by itself (success window in tick()). A
      // recovery portal opened from failed saved credentials must stay up
      // until the user picks a network.
      s_portalSaveRequested = true;
      s_portalRecovery = false;
      s_portalConnectedMs = 0;

      LOG_I(LOG_TAG_WIFI, "Portal: credentials saved for '%s' — connecting (no reboot)",
        ssid.c_str());

      // Stay in AP+STA mode and try to join immediately. The browser polls
      // /status and shows "connected"; the portal closes itself after the
      // success window (see tick()). No ESP.restart(): the event flow keeps
      // running and the onboarding voice prompt plays without a reboot.
      WiFi.mode(WIFI_AP_STA);
      WiFi.begin(ssid.c_str(), pass.c_str());

      s_server->send(200, "text/html", SAVE_ACK_PAGE);
    } else {
      s_server->send(400, "text/html", "<h1>Missing SSID or password</h1>");
    }
  });

  // Catch-all for captive portal
  s_server->onNotFound([]() {
    s_server->send(200, "text/html", pageWithNets());
  });

  s_server->begin();
  LOG_I(LOG_TAG_WIFI, "Setup portal ready on http://%s",
    WiFi.softAPIP().toString().c_str());
}

void WiFiManager::stopSetupPortal() {
  if (!s_setupPortalActive && WiFi.getMode() != WIFI_AP && WiFi.getMode() != WIFI_AP_STA) return;

  if (s_dns) {
    s_dns->stop();
    delete s_dns;
    s_dns = nullptr;
  }

  if (s_server) {
    s_server->stop();
    delete s_server;
    s_server = nullptr;
  }

  WiFi.softAPdisconnect(true);

  // Return the radio to STA-only when the STA link is up (portal handoff).
  // During ongoing retries AP_STA is preserved so reconnect attempts keep
  // running while the portal stays available.
  if (WiFi.status() == WL_CONNECTED) {
    WiFi.mode(WIFI_STA);
  }
  s_setupPortalActive = false;
  s_wasConnected = WiFi.status() == WL_CONNECTED;
  s_portalConnectedMs = 0;
  s_portalSaveRequested = false;
  s_portalRecovery = false;
  s_portalInternetCheckMs = 0;
  LOG_I(LOG_TAG_WIFI, "Setup portal stopped; SoftAP disabled");
}

String WiFiManager::getSetupApIP() {
  if (!s_setupPortalActive) return "0.0.0.0";
  return WiFi.softAPIP().toString();
}

bool WiFiManager::hasInternetAccess(unsigned long timeoutMs) {
  if (WiFi.status() != WL_CONNECTED) return false;

  // Real request, real answer: an associated IP or a DHCP lease proves
  // nothing about the WAN. Plain HTTP (no TLS, no credentials) keeps the
  // check cheap and usable before pairing. The transport is heap-allocated
  // and declared BEFORE http so it outlives it (see the HttpConn note in
  // WebApiClient.cpp: HTTPClient never deletes a client passed to begin()).
  std::unique_ptr<WiFiClient> client(new WiFiClient());
  HTTPClient http;
  http.setConnectTimeout(timeoutMs);
  http.setTimeout(timeoutMs);
  http.setReuse(false);

  if (!http.begin(*client, WIFI_INTERNET_PROBE_URL)) {
    LOG_W(LOG_TAG_WIFI, "Internet probe: could not start request");
    return false;
  }

  int code = http.GET();
  http.end();

  // 204 is the endpoint's normal answer; any other 2xx/3xx (e.g. a captive
  // portal redirecting) still means something answered on the WAN.
  bool online = (code == 204) || (code >= 200 && code < 400);
  LOG_I(LOG_TAG_WIFI, "Internet probe: HTTP %d -> %s", code, online ? "online" : "offline");
  return online;
}

bool WiFiManager::isSetupPortalActive() {
  return s_setupPortalActive;
}

// Handoff after a successful portal setup: close the SoftAP/DNS/server and
// return the radio to STA-only so the connection is stable for pairing.
// The Wi-Fi link itself is never torn down (only the AP interface), so the
// saved credentials keep retrying normally if the network later drops.
static void switchToStaAfterPortal() {
  LOG_I(LOG_TAG_WIFI, "Portal handoff: closing setup AP, staying connected");
  WiFiManager::stopSetupPortal();
}
