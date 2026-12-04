/**
 * defaults.h — Default settings, firmware version, device name prefix.
 * See: docs/FIRMWARE_DESIGN.md §4.1 (ConfigManager keys)
 */
#pragma once

// ─── Firmware identity ───────────────────────────────────────────────────────
#define FW_VERSION          "1.1.0"  // Stage-2 media match: direct LLM fallback + Levenshtein rescue for misspellings
#define DEVICE_NAME_PREFIX  "HeyNonu"
#define DEVICE_ID_PREFIX    "KIDS"

// ─── NVS namespaces ──────────────────────────────────────────────────────────
#define NVS_NAMESPACE_CONFIG  "kids_cfg"
#define NVS_NAMESPACE_ANALYTICS "kids_analytics"

// ─── Pairing ─────────────────────────────────────────────────────────────────
#define PAIRING_OTP_LENGTH   6
#define PAIRING_OTP_TTL_MS   (10UL * 60UL * 1000UL)  // 10 minutes

// ─── Audio defaults ──────────────────────────────────────────────────────────
#define DEFAULT_VOLUME         19    // 0–21
#define DEFAULT_BRIGHTNESS     80    // 0–100 (%)
#define DEFAULT_PLAYBACK_MODE  "single"

// ─── Locale defaults ──────────────────────────────────────────────────────────
#define DEFAULT_LANGUAGE       "en"
#define DEFAULT_TIMEZONE       "5.5"   // UTC offset in hours (IST = 5.5)

// ─── AI assistant defaults ────────────────────────────────────────────
// Per-device assistant identity (dashboard → AI Assistant Settings → heartbeat
// → NVS). EMPTY name/role means "use the compiled default personality".
#define DEFAULT_ASSISTANT_NAME  "Nonu"
#define DEFAULT_ASSISTANT_ROLE  ""

// ─── BOOT button (push-to-talk) ──────────────────────────────────────────────
// GPIO 0 is the BOOT button on ESP32-S3. LOW = pressed (INPUT_PULLUP).
// A short press starts one recording; VAD silence finalizes it automatically.
#define BOOT_BUTTON_PIN          0

// ─── Voice / VAD defaults ────────────────────────────────────────────────────
// Button-triggered adaptive VAD detects speech onset and end-of-speech while
// retaining a short pre-roll and the configured wake-sensitivity floor.
#define VAD_AMPLITUDE_THRESHOLD  700
#define VAD_MIN_SPEECH_MS        350
// Adaptive end-of-speech gate: short enough to feel responsive while allowing
// brief pauses between words. Capture continues throughout the silence window.
#define VAD_SILENCE_TIMEOUT_MS   800
// Safety cap only; normal recording ends when VAD detects end-of-speech.
#define VAD_MAX_RECORD_MS        45000
// If the user presses BOOT but never speaks, give up after this long and
// cancel the recording WITHOUT sending an STT request (the buffer is
// discarded and the device returns to the idle screen). Longer than
// VAD_MAX_RECORD_MS so a silent press is not confused with a real recording.
#define VAD_NO_SPEECH_TIMEOUT_MS 7000

// ─── Environment Selection ───────────────────────────────────────────────────
// Centralized environment switch. Change this single setting to toggle between
// local development testing and production deployment:
//   ENV_LOCAL       - Local development backend (Host LAN IP on port 4000)
//   ENV_PRODUCTION  - Production cloud backend (https://heynonu.com)
#define ENV_LOCAL       1
#define ENV_PRODUCTION  2

#ifndef HEY_NONU_ENV
#define HEY_NONU_ENV    ENV_PRODUCTION   // <-- SINGLE SETTING: switch to ENV_PRODUCTION or ENV_LOCAL
#endif

// ─── Environment Network Configurations ─────────────────────────────────────
// Production backend (heynonu.com over HTTPS, CA validated against pinned ISRG Root X1)
#define PROD_BACKEND_URL      "https://heynonu.com"
#define PROD_MQTT_HOST        "heynonu.com"
#define PROD_MQTT_PORT        1883
// AI bridge address. This value is the bridge's mDNS host on a developer LAN
// (`ai-kids-bridge` is the hostname the bridge advertises), so it only resolves
// on that network. A provisioned device overrides it at runtime through the
// existing configuration mechanism (NVS key `ai_endpoint`, written from the
// backend heartbeat); when the address is unreachable the speech path falls
// back to the cloud STT provider. For a local-only build, edit this define or
// set `ai_endpoint` on the device.
#define PROD_AI_ENDPOINT      "http://ai-kids-bridge.local:5001"

// Local development backend (a PC on the developer's LAN). The values below are
// RFC 5737 TEST-NET-1 documentation placeholders — deliberately non-routable so
// no real private address is published. Hardcoded addresses also go stale on
// every DHCP change and strand paired devices Offline on each heartbeat failure,
// so a DHCP reservation or a hostname/mDNS name is the durable option; until
// then, fill these in for a local-only build.
#define LOCAL_BACKEND_URL     "http://192.0.2.10:4000"
#define LOCAL_MQTT_HOST       "192.0.2.10"
#define LOCAL_MQTT_PORT       1883
#define LOCAL_AI_ENDPOINT     "http://192.0.2.10:5001"

// ─── Active Environment Resolution ──────────────────────────────────────────
#if (HEY_NONU_ENV == ENV_LOCAL)
  #define ACTIVE_ENV_NAME     "LOCAL"
  #define ACTIVE_BACKEND_URL  LOCAL_BACKEND_URL
  #define ACTIVE_MQTT_HOST    LOCAL_MQTT_HOST
  #define ACTIVE_MQTT_PORT    LOCAL_MQTT_PORT
  #define ACTIVE_AI_ENDPOINT  LOCAL_AI_ENDPOINT
#else
  #define ACTIVE_ENV_NAME     "PRODUCTION"
  #define ACTIVE_BACKEND_URL  PROD_BACKEND_URL
  #define ACTIVE_MQTT_HOST    PROD_MQTT_HOST
  #define ACTIVE_MQTT_PORT    PROD_MQTT_PORT
  #define ACTIVE_AI_ENDPOINT  PROD_AI_ENDPOINT
#endif

// Aliases for compatibility across existing managers
#define DEFAULT_BACKEND_URL   ACTIVE_BACKEND_URL
#define DEFAULT_MQTT_HOST     ACTIVE_MQTT_HOST
#define DEFAULT_MQTT_PORT     ACTIVE_MQTT_PORT
#define DEFAULT_AI_ENDPOINT   ACTIVE_AI_ENDPOINT

// ─── WiFi ────────────────────────────────────────────────────────────────────
// Boot recovery budget. The saved network gets ONE bounded attempt: associate
// (up to WIFI_CONNECT_TIMEOUT_MS), then prove real internet access. If either
// step fails the device switches to the existing setup hotspot — the previous
// network is never retried indefinitely at boot.
#define WIFI_CONNECT_TIMEOUT_MS          10000  // association wait, one attempt
#define WIFI_INTERNET_CHECK_TIMEOUT_MS   3000   // internet probe (capped by the remaining budget)
// Runtime re-check while the recovery hotspot is open: bounded and infrequent
// so the main loop is never held up continuously.
#define WIFI_INTERNET_RECHECK_MS         (30UL * 1000UL)
#define WIFI_INTERNET_RECHECK_TIMEOUT_MS 1500
// Plain-HTTP reachability endpoint (204 No Content, tiny response, no TLS and
// no credentials — works before pairing).
#define WIFI_INTERNET_PROBE_URL          "http://clients3.google.com/generate_204"
#define WIFI_MAX_RETRIES         5
#define WIFI_AP_SSID_PREFIX      "HeyNonu-Setup-"

// ─── Wi-Fi recovery via BOOT (startup only) ─────────────────────────────────
// Immediately after RESET the device listens on the BOOT button (GPIO 0) for
// this window. A debounced press enters the existing setup-hotspot flow even
// when saved credentials exist. After the window the button belongs to
// SpeechManager exactly as before.
#define WIFI_RECOVERY_BOOT_WINDOW_MS        3000
#define WIFI_RECOVERY_BOOT_DEBOUNCE_MS      40
// A LOW level that is already present at the very first sample can be the
// strapping-pin release transient rather than a press, so it must stay LOW for
// this much longer before it is accepted (a real press always follows a HIGH).
#define WIFI_RECOVERY_BOOT_INITIAL_SETTLE_MS 250

// ─── MQTT ────────────────────────────────────────────────────────────────────
#define MQTT_KEEPALIVE_SEC       30
#define MQTT_RECONNECT_MIN_MS    1000
#define MQTT_RECONNECT_MAX_MS    30000

// ─── Scheduler ───────────────────────────────────────────────────────────────
#define SCHEDULER_TICK_INTERVAL_MS  1000  // check every second

// ─── Analytics ───────────────────────────────────────────────────────────────
#define ANALYTICS_UPLOAD_INTERVAL_MS  (5UL * 60UL * 1000UL)  // 5 minutes
#define ANALYTICS_BUFFER_MAX          50

// ─── AI Recording (long-press) ──────────────────────────────────────────────
// Long-press threshold: how long the BOOT button must be held to enter
// AI Recording Mode. Short press (below this threshold) triggers the
// existing STT/listening flow.
#define AI_LONG_PRESS_THRESHOLD_MS  800  // 800 ms

// Safety limit: maximum recording duration for AI recordings.
// The recording stops automatically if held longer than this.
#define AI_RECORD_MAX_MS            60000  // 60 seconds

// ─── Groq voice pipeline (tested reference: GROQ_CHATBOT.ino) ────────────────
// When the dashboard Device Settings AI Provider = "groq", the whole normal
// audio-chat pipeline (STT → LLM → TTS) runs against api.groq.com with the
// SAME configured Groq API key — the tested, significantly faster path.
// Models below are the field-tested defaults; the dashboard can override
// each of them per device (aiModel / sttModel / ttsModel via /device/ai-config).
#define GROQ_HOST            "api.groq.com"
#define GROQ_STT_MODEL       "whisper-large-v3-turbo"
#define GROQ_STT_LANGUAGE    "en"
#define GROQ_LLM_MODEL       "openai/gpt-oss-120b"
#define GROQ_LLM_REASONING   "low"
#define GROQ_LLM_TEMPERATURE 0.5f
// Reasoning models spend part of the completion budget on reasoning tokens,
// so a small cap ends legitimate answers early (finish_reason="length") and
// TTS then speaks a mid-sentence cutoff. 4096 keeps answers long while the
// conversation's own system prompt still bounds spoken length by design.
#define GROQ_LLM_MAX_TOKENS  4096
// Context window sent with each chat request: the fast-response reference
// keeps only the last HISTORY_TURNS exchanges in its prompt (a rolling
// 6-message window). On-device history storage is NOT trimmed by this —
// it bounds the request payload only.
#define GROQ_LLM_HISTORY_TURNS 3
#define GROQ_TTS_MODEL       "canopylabs/orpheus-v1-english"
#define GROQ_TTS_VOICE       "diana"
// Voice-gender mapping for the Groq Orpheus English model — female keeps the
// shipped default voice, so an unsaved/default selection sounds unchanged.
// Voice IDs are Groq's published ones (console.groq.com/docs/text-to-speech);
// models other than orpheus-v1-english keep the default voice (no guessing).
#define TTS_VOICE_FEMALE     "diana"
#define TTS_VOICE_MALE       "troy"
// TTS stream prebuffer (bytes) before playback starts. The tested sketch used
// 24000 (0.5 s @24 kHz) but had NO other tasks running; here the network task
// (MQTT reconnects + mDNS restarts) and heartbeat HTTP share the radio with
// the TTS socket, so the buffer doubles as the jitter cushion during those
// stalls — 48000 = 1 s @24 kHz keeps playback gap-free through them.
#define GROQ_TTS_PREBUFFER   48000

// ─── Normal AI Conversation (Slice 1) ───────────────────────────────────────
// Entry model (approved Option C): a spoken request that is neither a control
// intent nor an SD media request flows into conversation mode. No button
// changes — the existing short/long press semantics are untouched.

// When true, unknown/ignored utterances (Intent::UNKNOWN) start a
// conversation turn. Slice 1 answers with a fixed local prompt; Slice 2
// replaces the fixed answer with the real STT → LLM → TTS pipeline.
#define CONVERSATION_ENABLED              1

// Bound the conversation history (bytes of accumulated text). Slice 1 keeps
// the recognized text of the last few turns so Slice 2 can reuse it as LLM
// context without a redesign.
#define CONVERSATION_HISTORY_MAX_BYTES    4096

// Conversation task config. Runs network + display work OFF the mic task
// (SpeechManager) and OFF loopTask, so processing never blocks the button,
// the scheduler, heartbeats or MQTT. 16 KB because the task performs TWO
// sequential HTTPS/TLS calls per turn (LLM + TTS) — mbedtls handshake frames
// overflowed an 8 KB stack on the loopTask in exactly this scenario (see
// main.ino getArduinoLoopTaskStackSize note).
#define TASK_CONVERSATION_STACK           16384
#define TASK_CONVERSATION_PRIORITY        2
#define TASK_CONVERSATION_CORE            0

// ─── Follow-up listening (Slice 3) ─────────────────────────────────────────
// After a SUCCESSFUL spoken answer the device automatically re-listens with
// the SAME pipeline as a BOOT press (chime → mic → VAD). When the user
// speaks, the utterance joins the ongoing conversation (shared history so
// "make it shorter" works). When the follow-up window expires WITHOUT any
// speech, the device speaks a short natural goodbye through the normal TTS
// pipeline, clears the conversation history, and returns to the idle/home
// screen — exactly one goodbye, never another automatic window.
#define CONVERSATION_FOLLOWUP_ENABLED     1
// Inactivity window: how long the automatic follow-up listen waits for
// speech ONSET (VAD) before it is considered expired. Well inside the
// requested 10–15 s range; brief pauses WITHIN speech are handled by
// VAD_SILENCE_TIMEOUT_MS (capture continues through them) and are NOT
// affected by this knob.
#define CONVERSATION_FOLLOWUP_WINDOW_MS   12000
// Safety bound only: a follow-up window that actually produced speech
// refunds the chain budget (SpeechManager), so in normal use the
// conversation runs as long as the child keeps talking and ends only via
// the inactivity goodbye, the voice-exit phrase, or a BOOT cancel. This cap
// guards pathological paths (e.g. repeated STT failures) from looping.
#define CONVERSATION_FOLLOWUP_MAX_TURNS   3

// ─── Heartbeat ───────────────────────────────────────────────────────────────
#define HEARTBEAT_INTERVAL_MS  (60UL * 1000UL)  // 1 minute

// ─── Sleep / Auto-shutdown ───────────────────────────────────────────────────
#define DEFAULT_SLEEP_TIMER_MIN     0    // 0 = disabled
#define DEFAULT_AUTO_SHUTDOWN_MIN   30   // 0 = disabled

// ─── FreeRTOS task config ────────────────────────────────────────────────────
#define TASK_MAIN_STACK        8192
#define TASK_MAIN_PRIORITY     1
#define TASK_MAIN_CORE         0

#define TASK_AUDIO_STACK       12288
#define TASK_AUDIO_PRIORITY    2
#define TASK_AUDIO_CORE        1

#define TASK_MIC_STACK         16384
#define TASK_MIC_PRIORITY      3
#define TASK_MIC_CORE          1

#define TASK_NETWORK_STACK     12288
#define TASK_NETWORK_PRIORITY  2
#define TASK_NETWORK_CORE      0

#define TASK_OTA_STACK         12288
#define TASK_OTA_PRIORITY      1
#define TASK_OTA_CORE          0
