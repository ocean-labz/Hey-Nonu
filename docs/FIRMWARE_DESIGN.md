# Firmware Design — HeyNonu Firmware by OceanLabz

> Detailed firmware architecture: managers, event bus, tasks, state machines, and reuse. See [`HARDWARE.md`](HARDWARE.md) for pins and [`../README.md`](../README.md) for build, configuration and provisioning.

---

## 1. Framework & Tooling
- **Arduino Framework** (ESP32‑S3) — matches all existing working examples.
- **Arduino IDE** with the **esp32 by Espressif Systems** board package. Board menus define flash/PSRAM/USB settings; `src/main/build_opt.h` carries the feature toggles and `src/main/partitions.csv` the partition layout.
- **Partition scheme**: custom CSV with larger app + NVS + OTA slots (for `OTAManager`).
- **PSRAM**: enabled (audio buffers prefer `ps_malloc`).

### Library dependencies (vendored or via library manager)
| Library | Purpose | Source |
|---------|---------|--------|
| `minimp3.h` (patched) | MP3 decode | vendored in `src/main/src/managers/minimp3.h` |
| `Adafruit_ST7735` + `Adafruit_GFX` | TFT | library manager |
| `ArduinoJson` | JSON (REST/MQTT) | library manager |
| `TJpg_Decoder` 1.1.0 | JPEG decode (`listeningemoji.jpg` from SD) | library manager |
| `PubSubClient` (or `esp-mqtt`) | MQTT | library manager |
| `WiFi`, `HTTPClient`, `WebServer`, `DNSServer` | AP/captive/HTTPS | core |
| `ESP_I2S` / `driver/i2s` | I²S mic+speaker | core |
| `SD_MMC`, `FS`, `NVS`, `Update` | storage/secrets/OTA | core |

---

## 2. Directory Layout

```
firmware/
├── src/
│   ├── main.ino                 ← boot, wiring, task creation, event loop
│   ├── config/
│   │   ├── pins.h               ← verbatim from OceanLabz pins header
│   │   ├── defaults.h           ← default settings, version, device name prefix
│   │   └── build_flags.h       ← feature toggles (LOCAL_AI, CLOUD_AI, etc.)
│   ├── managers/
│   │   ├── ConfigManager.{h,cpp}
│   │   ├── WiFiManager.{h,cpp}
│   │   ├── PairingManager.{h,cpp}
│   │   ├── DisplayManager.{h,cpp}
│   │   ├── SDManager.{h,cpp}
│   │   ├── AudioManager.{h,cpp}
│   │   ├── SpeechManager.{h,cpp}
│   │   ├── PlaybackManager.{h,cpp}
│   │   ├── VoiceCommandManager.{h,cpp}
│   │   ├── WebApiClient.{h,cpp}
│   │   ├── MqttClient.{h,cpp}
│   │   ├── SchedulerManager.{h,cpp}
│   │   ├── AIRecommendationManager.{h,cpp}
│   │   ├── AnalyticsManager.{h,cpp}
│   │   ├── SettingsManager.{h,cpp}
│   │   ├── OTAManager.{h,cpp}
│   │   ├── NotificationManager.{h,cpp}
│   │   └── EventBus.{h,cpp}
│   ├── drivers/                 ← thin wrappers around reused example code
│   │   ├── tft_driver.{h,cpp}
│   │   ├── sd_driver.{h,cpp}
│   │   ├── audio_i2s_driver.{h,cpp}
│   │   └── mic_i2s_driver.{h,cpp}
│   └── utils/
│       ├── string_utils.{h,cpp}   ← lowercase, trim, fuzzy match
│       ├── time_utils.{h,cpp}     ← NTP, epoch helpers
│       ├── json_utils.{h,cpp}
│       └── logger.h               ← tagged serial logging
└── lib/
    └── minimp3/                   ← patched minimp3.h
```

---

## 3. Event Bus

A tiny publish/subscribe bus decouples managers. No manager calls another directly except through the bus or a narrow facade.

```cpp
// EventBus.h (sketch)
enum class EventTopic {
  WifiConnected, WifiDisconnected,
  PairingStart, PairingSuccess, PairingFail,
  SdMounted, SdRemoved, SdFull,
  VoiceIntent,            // payload: parsed intent struct
  PlaybackStarted, PlaybackStopped, PlaybackEnded, TrackChanged,
  ScheduleTrigger,        // payload: schedule id / media ref
  AnalyticsPlay,          // payload: play event
  SyncManifest, SyncComplete,
  OtaStart, OtaProgress, OtaDone, OtaFail,
  SettingsChanged,
  DisplayRefresh,
  CommandFromCloud        // payload: MQTT command JSON
};

typedef std::function<void(const void* payload)> Subscriber;
void busSubscribe(EventTopic t, Subscriber s);
void busPublish(EventTopic t, const void* payload = nullptr);
```

- Subscribers run on the main loop task (cooperative) to avoid concurrency issues; heavy work is dispatched to worker tasks.
- This keeps managers testable and replaceable.

---

## 4. Managers (detailed)

### 4.1 ConfigManager
- **Storage**: NVS namespace `kids_cfg`.
- **Keys**: `wifi_ssid`, `wifi_pass`, `device_id`, `device_name`, `pair_token`, `backend_url`, `mqtt_host`, `ai_provider`, `ai_api_key`, `ai_endpoint`, `stt_provider`, `tts_provider`, `volume`, `brightness`, `language`, `tz_offset`, `playback_mode`, `wake_sensitivity`, `sleep_timer`, `auto_shutdown`, `fw_version`, `paired`.
- **API**: `get<T>(key)`, `set<T>(key,val)`, `remove(key)`, `factoryReset()`.
- **Security**: secrets stored in NVS; never printed. API key access only via getter that returns `String` for in‑memory use, not logged.

### 4.2 WiFiManager
- **First boot / no creds**: start SoftAP `HeyNonu-Setup-…`, spawn `DNSServer` + `WebServer` captive portal (redirect all → `/setup`).
- **Setup page**: SSID + password form → save to NVS → reboot.
- **STA mode**: connect with saved creds; on N failures → fall back to AP setup.
- **Health**: periodic RSSI read → publish `WifiConnected/Disconnected` + RSSI in heartbeat.
- **Reuse note**: keep `WiFi.setTxPower(WIFI_POWER_2dBm)` option for audio‑upload stability.

### 4.3 PairingManager
- **Device ID**: derived from MAC (e.g., `KIDS-<last6hex>`), stored once in NVS.
- **OTP**: 6‑digit cryptographically random (`esp_random()`), valid for a TTL (e.g., 10 min), shown on TFT.
- **Flow**:
  1. On boot, if `paired == false` → enter pairing mode, show OTP.
  2. Backend verifies OTP entered by parent → returns `device_token` + `account_id`.
  3. Store token; set `paired = true`.
- **Reset**: factory reset clears `pair_token` + `paired` → re‑pair required.

### 4.4 DisplayManager
- **Driver**: `Adafruit_ST7735` on `FSPI` (see [`HARDWARE.md`](HARDWARE.md#25-spi-tft-display-st7735-18)).
- **Screens** (state machine): `BOOT` → `SETUP` (AP/captive info) → `PAIRING` (name/id/OTP) → `CONNECTING` → `IDLE` → `NOW_PLAYING` → `SCHEDULED` → `ERROR`.
- **Brightness**: `ledcWrite` on `TFT_BL` (PWM) from `SettingsManager`.
- **Helpers**: centred text, status bar (Wi‑Fi, SD, clock), now‑playing card (title, topic, mode), large, high-contrast fonts for children and parents.
- **Reuse**: init sequence + GFX helpers from `02_tft_graphics.ino`.

### 4.5 SDManager
- **Mount**: `SD_MMC.setPins(SD_CLK, SD_CMD, SD_D0)`; `SD_MMC.begin("/sdcard", true)`.
- **Media index**: scan root + category folders for `.mp3`/`.wav`; build in‑RAM index `{path, name, category, size}`. Re‑scan on mount/sync.
- **File ops**: `open`, `read`, `write`, `remove`, `exists`, `mkdir`, `rename`.
- **Status**: total/used bytes, card type → heartbeat + `SdFull` event.
- **Reuse**: mount + info from `01_sdmmc_card_test.ino`.

### 4.6 AudioManager
- **I²S TX**: port 1, MAX98357A pins. DMA 8×256.
- **Decode**: MP3 via `minimp3` (static scratch buffer), WAV via raw PCM stream. Sample‑rate switching supported.
- **API**: `playFile(path)`, `stop()`, `pause()`, `resume()`, `setVolume(0–21)`, `setMode(SINGLE|LOOP|PLAYLIST|REPEAT|RANDOM)`, `next()`, `prev()`, `isRunning()`.
- **Task**: dedicated playback task (8 KB stack, priority 2). Reads from SD, decodes, writes I²S.
- **Callbacks**: `onEnd` → `busPublish(PlaybackEnded)`.
- **Reuse**: `01_mp3_player.ino` decode loop + playlist scan + I²S setup.

### 4.7 SpeechManager
- **I²S RX**: port 0, INMP441 pins. 16 kHz, 32‑bit read → 16‑bit PCM, DC removal.
- **VAD**: amplitude threshold + min speech duration + silence timeout (proven reference values: threshold 700, min speech 350 ms, silence 1000 ms, max 3–5 s).
- **WAV build**: 44‑byte header + PCM (reuse `writeWavHeader` from the reference implementation).
- **STT**: POST WAV to Local AI Bridge `/asr` (preferred) or cloud STT endpoint. Returns text.
- **TTS**: GET `/tts/<text>.wav` → save to SPIFFS/SD → play via `AudioManager`.
- **Half‑duplex**: record → stop → (STT) → (intent) → (optional TTS) → play.
- **Reuse**: `01_mic_recorder.ino` capture + the external voice-assistant reference `LocalWhisperASRChat` VAD/STT/TTS pattern.

### 4.8 PlaybackManager
- Orchestrates `AudioManager` + `SDManager` + `VoiceCommandManager` + `AIRecommendationManager`.
- Resolves a media request (by name/category) → builds playlist → plays.
- Handles modes: single/loop/playlist/repeat/random/scheduled.
- Emits `PlaybackStarted/Stopped/Ended/TrackChanged` + `AnalyticsPlay`.

### 4.9 VoiceCommandManager
- **Intent parser**: tokenise STT text; map keywords to intents:
  - `play <x>`, `stop`, `pause`, `resume`, `repeat`, `next`, `previous`, `louder`, `quieter`.
- **Matching** against SD media index:
  - case‑insensitive, ignore extension, partial filename match, token containment.
  - **Fuzzy match** (Levenshtein‑lite / token‑set) when no exact/partial hit; pick best score above threshold.
- Emits `VoiceIntent` with `{intent, target, matchedPath}`.

### 4.10 WebApiClient
- HTTPS REST client to backend with device token bearer auth.
- Endpoints: `POST /device/heartbeat`, `POST /device/analytics`, `GET /media/manifest`, `GET /media/<id>`, `GET /ota/check`, `GET /ota/<id>`, `POST /device/verify-otp` (pairing).
- JSON via `ArduinoJson`; timeouts + retries; offline buffer for analytics.
- **LLM helper** (cloud path): adapted from the external voice-assistant reference `ArduinoGPTChat` for optional conversational responses.

### 4.11 MqttClient
- Topics (device‑scoped, `d/<deviceId>/...`):
  - **Subscribe**: `cmd/play`, `cmd/stop`, `cmd/volume`, `cmd/sync`, `cmd/schedule`, `cmd/ota`, `cmd/settings`, `cmd/tts`.
  - **Publish**: `status/online`, `status/heartbeat`, `status/playing`, `status/sync`, `status/ota`, `event/analytics`, `event/notification`.
- QoS 1 for commands; LWT (Last Will) = `status/offline` → backend marks device offline.
- Auto‑reconnect with backoff.

### 4.12 SchedulerManager
- Holds a local cache of schedules (synced from backend via MQTT/REST).
- Each schedule: `{id, time HH:MM, days[], type, mediaRef, mode}`; types: daily, weekdays, weekends, custom, one‑time, loop.
- Tick every minute (NTP‑synced time); on match → `busPublish(ScheduleTrigger)`.
- One‑time entries auto‑disable after firing; loop entries repeat.

### 4.13 AIRecommendationManager
- **Goal**: balance topics so a child who only asks for "ABC" also gets exposed to numbers, colors, animals…
- **Inputs**: analytics (topic play counts), current topic, parent config (`auto` vs `manual`).
- **Policy** (configurable):
  - `auto`: after N repeats of same topic, suggest/queue a related topic (configurable N and relation graph).
  - `manual`: only surface suggestions in dashboard, never auto‑play.
- **Topic graph**: simple adjacency (ABC→numbers/colors/shapes/fruits/animals) stored as JSON, editable from dashboard.
- Emits a suggestion → `PlaybackManager` (auto) or `WebApiClient`→dashboard (manual).

### 4.14 AnalyticsManager
- **Events logged**: play start, play end, track id, topic, duration, source (voice/schedule/manual).
- **Local aggregation**: most played, favourite topic, listening time today, daily duration, streak, preferred hour.
- **Upload**: batch every few minutes or on Wi‑Fi; offline buffer in NVS/SD.
- Privacy: only metadata, never audio.

### 4.15 SettingsManager
- Exposes device settings to dashboard via MQTT `cmd/settings` + REST.
- Applies changes: volume→`AudioManager`, brightness→`DisplayManager`, TZ→`time_utils`, sensitivity→`SpeechManager`, sleep timer/auto shutdown→supervisor.
- Persists via `ConfigManager`; emits `SettingsChanged`.

### 4.16 OTAManager
- `checkForUpdate()` → compare `fw_version` with backend latest.
- `startUpdate(url)` → HTTPS download → `Update.begin()/write()/end()`; report progress via MQTT `status/ota`.
- Signed firmware (signature check) recommended; rollback partition on failure.
- Emits `OtaStart/Progress/Done/Fail`.

### 4.17 NotificationManager
- Device‑side events (SD full, sync done, errors) → `WebApiClient`/MQTT → backend Notification Service → parent.
- Surfaces backend notifications to TFT (brief toast) when relevant.

### 4.18 Utilities
- `string_utils`: `toLower`, `trim`, `split`, `fuzzyMatch(a,b)`, `containsToken`.
- `time_utils`: NTP sync, `nowHHMM()`, day‑of‑week, TZ offset.
- `json_utils`: parse/build helpers around `ArduinoJson`.
- `logger.h`: tagged `LOG_I/W/E(tag, fmt...)` with compile‑time level; **never logs secrets**.

---

## 5. Boot Sequence

```
power-on
  └─ main.ino setup()
       ├─ Serial.begin, logger
       ├─ ConfigManager.begin()        (NVS)
       ├─ DisplayManager.begin()       (TFT) → BOOT screen
       ├─ SDManager.begin()            (mount SD, build index) → SdMounted
       ├─ AudioManager.begin()         (I²S speaker)
       ├─ WiFiManager.begin()
       │     ├─ no creds → AP SETUP screen + captive portal → reboot on save
       │     └─ creds   → STA connect → CONNECTING → (fail→AP SETUP)
       ├─ time_utils NTP sync
       ├─ if !paired → PairingManager.start() → PAIRING screen (OTP)
       ├─ MqttClient.begin() + WebApiClient auth
       ├─ SchedulerManager.load() (from backend)
       ├─ AnalyticsManager.begin()
       └─ create FreeRTOS tasks (playback, mic, network, ota)
  └─ main.ino loop()
       ├─ EventBus.dispatch()
       ├─ DisplayManager.tick()
       ├─ SchedulerManager.tick()
       └─ AnalyticsManager.tick()
```

---

## 6. FreeRTOS Tasks

| Task | Stack | Priority | Core | Loop body |
|------|-------|----------|------|-----------|
| `main` | 8 KB | 1 | 0 | event dispatch + UI + scheduler tick |
| `audio_playback` | 8 KB | 2 | 1 | decode SD → I²S (minimp3 static scratch) |
| `mic_capture` | 6 KB | 3 | 1 | I²S read + VAD (only while listening) |
| `network` | 12 KB | 2 | 0 | MQTT loop + async HTTPS |
| `ota` | 12 KB | 1 | 0 | firmware download/apply (rare) |

> Mic and speaker run on separate I²S peripherals and separate tasks; half‑duplex voice avoids contention.

---

## 7. State Machines

### 7.1 Device top‑level
```
BOOT → SETUP(AP) ⇄ CONNECTING → PAIRING → ONLINE
ONLINE: IDLE ⇄ LISTENING ⇄ PROCESSING ⇄ PLAYING ⇄ (TTS) → IDLE
```

### 7.2 Voice conversation
```
IDLE --(wake/push)--> LISTENING --(silence/timeout)--> PROCESSING
PROCESSING --(STT text)--> INTENT --(match)--> PLAYING
PROCESSING --(no match)--> TTS("try again")--> IDLE
PLAYING --(end/stop)--> IDLE (+ analytics, + maybe suggestion)
```

---

## 8. Memory Budget (ESP32-S3, PSRAM)
| Buffer | Location | Size | Notes |
|--------|----------|------|-------|
| MP3 in buffer | `static` global | 4 KB | `mp3Buf` |
| PCM out buffer | `static` global | ~4.6 KB | `pcmBuf` + `monoBuf` |
| minimp3 scratch | `static` (patched) | ~20 KB | off‑stack |
| Mic WAV buffer | `ps_malloc` | ~160 KB max (5 s @16k/16b) | freed after STT |
| TTS WAV | SPIFFS/SD file | streamed | not held in RAM |
| Media index | RAM | ~2–8 KB | compact structs |
| JSON docs | stack | 1–4 KB | use `DynamicJsonDocument` sized |

> Keep heap headroom for TLS (HTTPS/MQTT). Use PSRAM for large transient buffers.

---

## 9. AI Bridge Integration (optional, recommended)

The **Local AI Bridge** (`ai-bridge/server.py`) runs on a home PC and exposes:
- `POST /asr` — 16 kHz mono 16‑bit WAV → `{ "text": "..." }` (faster‑whisper).
- `GET /tts/<urlencoded text>.wav` — returns WAV (pyttsx3 or configured TTS).
- `GET /health` — liveness.

The device prefers the bridge (LAN, low latency, private). If unreachable, falls back to cloud STT/TTS per `ConfigManager` settings. This mirrors the proven reference pattern.

---

## 10. Error Handling & Resilience
- Wi‑Fi loss → AP fallback after N retries; auto‑reconnect in background.
- MQTT loss → exponential backoff; commands buffered where possible.
- SD missing → `SdRemoved` event → UI warning; playback disabled until remount.
- STT/TTS failure → TTS apology + return to IDLE; never block.
- OTA failure → rollback; report `OtaFail`.
- Brownout mitigation: reduced Wi‑Fi TX power during audio upload (proven).

---

## 11. Related Documents
- [`HARDWARE.md`](HARDWARE.md) — pins & wiring
- [`../README.md`](../README.md) — build, configuration and provisioning
- [`../THIRD_PARTY_NOTICES.md`](../THIRD_PARTY_NOTICES.md) — third-party and adapted components
