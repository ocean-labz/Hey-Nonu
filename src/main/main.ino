/**
 * main.ino — Boot sequence, wiring, task creation, event loop.
 * See: docs/FIRMWARE_DESIGN.md §5 (Boot Sequence), §6 (FreeRTOS Tasks)
 *
 * Boot order:
 *   1. Serial + logger
 *   2. ConfigManager (NVS)
 *   3. DisplayManager (TFT) → BOOT screen
 *   4. SDManager (mount SD, build index)
 *   5. AudioManager (I²S speaker)
 *   6. WiFiManager (connect or AP setup)
 *   7. NTP sync
 *   8. PairingManager (if !paired → OTP screen)
 *   9. Create FreeRTOS tasks
 *  10. Main loop: EventBus.dispatch + DisplayManager.tick + SchedulerManager.tick
 */
#include <Arduino.h>



// NOTE: Sources live under src/ (Arduino IDE compiles src/ recursively).
// Includes are resolved relative to the sketch root, hence the "src/" prefix.
#include "src/config/defaults.h"
#include "src/config/pins.h"
#include "src/utils/logger.h"
#include "src/utils/time_utils.h"

#include "src/managers/EventBus.h"
#include "src/managers/ConfigManager.h"
#include "src/managers/DisplayManager.h"
#include "src/managers/SDManager.h"
#include "src/managers/AudioManager.h"
#include "src/managers/WiFiManager.h"
#include "src/managers/PairingManager.h"
#include "src/managers/WebApiClient.h"
#include "src/managers/MqttClient.h"
#include "src/managers/SpeechManager.h"
#include "src/managers/VoiceCommandManager.h"
#include "src/managers/SchedulerManager.h"
#include "src/managers/PlaybackManager.h"
#include "src/managers/PowerManager.h"
#include "src/managers/SettingsManager.h"
#include "src/managers/AiRecordingManager.h"
#include "src/managers/ConversationManager.h"
#include "src/mcp/McpServer.h"
#include "src/custom_devices/CustomDevices.h"  // user hardware modules register here

// ─── loopTask stack size ─────────────────────────────────────────────────────
// The Arduino core's loopTask defaults to 8 KB (CONFIG_ARDUINO_LOOP_STACK_SIZE)
// and runs setup()/loop() — which includes HTTPS calls: the TLS handshake
// runs several KB of mbedtls frames on THIS stack, on top of JSON parsing,
// display, SD and scheduler code. 8 KB overflowed on the first media download
// over https ("Stack canary watchpoint triggered (loopTask)"). This is a
// strong override of the core's weak getArduinoLoopTaskStackSize() hook, so
// the linker always picks this definition. NOTE: plain C++ linkage — the
// Arduino-ESP32 core (3.x) declares this function in Arduino.h without
// extern "C", so the signatures must match. The Arduino core's default is 8 KB;
// this override is the only thing that raises it for this sketch. Heap is not an
// issue on the S3 (8 MB PSRAM); the extra 8 KB costs 8 KB of it.
size_t getArduinoLoopTaskStackSize(void) {
  return 16384;
}

// ─── Forward declarations ────────────────────────────────────────────────────
static void setupEventBusSubscribers();
static void onVoiceIntent(const void *payload);
static void onPlaybackStarted(const void *payload);
static void onPlaybackEnded(const void *payload);
static void onSdMounted(const void *payload);
static void onSdRemoved(const void *payload);
static void onWifiConnected(const void *payload);
static void onWifiDisconnected(const void *payload);
static void onPairingSuccess(const void *payload);
static void onOtaStart(const void *payload);
static void onOtaProgress(const void *payload);
static void onOtaDone(const void *payload);
static void onOtaFail(const void *payload);
static void onScheduleTrigger(const void *payload);
static void showPairedThenIdle();
static void startPairingAndShowOTP();

static void pollPairingClaim();
static bool registerForPairingAndClaimIfReady();
static void recoverPairedDevice(bool refreshViaRegister);
// Backend is the authority on pairing — resolve state BEFORE any OTP logic.
static void enterPairedOrPairingMode();
static void sendHeartbeat();
static void onAiRecordingComplete(const void *payload);
static void onAiRecordingFailed(const void *payload);

static bool s_heartbeatRequested = true;

// Dashboard transition latch is shared with Wi-Fi events so a disconnect
// reliably arms exactly one cue for the next successful backend connection.
static bool s_dashboardWasOnline = false;

// Set when the backend's pairing-state probe answered "paired" but the token
// restore is still pending (transient transport failure). While set, the
// pairing poller retries the recovery register instead of generating a new
// OTP — the backend has already ruled out pairing mode for this device.
static bool s_backendSaysPaired = false;

// ─── Startup BOOT-button Wi-Fi recovery window ───────────────────────────────
// The BOOT button (GPIO 0) gains exactly ONE extra job, and only during the
// first WIFI_RECOVERY_BOOT_WINDOW_MS after RESET: forcing the Wi-Fi
// configuration hotspot even when saved credentials exist. The window is
// polled here — before the mic task, the audio task and every manager that
// reads the button exist — so a startup press can never leak into the normal
// voice-chat path. SpeechManager::begin() later latches the CURRENT GPIO
// level (it runs only after the window has closed), so a press that spans the
// handover produces no edge and therefore no recording; from the first
// millisecond after the window the button behaves exactly as before.
static bool s_bootRecoveryRequested = false;
static bool s_bootRecoveryPolling = false;
static bool s_bootRecoverySawHigh = false;
static int s_bootRecoveryLastLevel = HIGH;
static unsigned long s_bootRecoveryStableSince = 0;
static unsigned long s_bootRecoveryDeadline = 0;

static void startBootRecoveryWindow() {
  // The window starts at RESET, not at the Wi-Fi step: everything between here
  // and WiFiManager::begin() (display, SD, audio) is inside the 3 seconds.
  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);
  s_bootRecoveryLastLevel = digitalRead(BOOT_BUTTON_PIN);
  s_bootRecoverySawHigh = (s_bootRecoveryLastLevel == HIGH);
  s_bootRecoveryStableSince = millis();
  s_bootRecoveryDeadline = millis() + WIFI_RECOVERY_BOOT_WINDOW_MS;
  s_bootRecoveryPolling = true;
}

/**
 * Debounced, non-blocking sample of GPIO0. A level that stays LOW for
 * WIFI_RECOVERY_BOOT_DEBOUNCE_MS is a deliberate press (the strapping-pin
 * release transient is shorter). The window closes itself on the deadline,
 * so it can never extend into normal operation.
 */
static void pollBootRecoveryWindow() {
  if (!s_bootRecoveryPolling) return;
  unsigned long now = millis();
  if ((long)(now - s_bootRecoveryDeadline) >= 0) {
    s_bootRecoveryPolling = false;
    LOG_I(LOG_TAG_MAIN, "BOOT recovery window closed (no press)");
    return;
  }
  int level = digitalRead(BOOT_BUTTON_PIN);
  if (level != s_bootRecoveryLastLevel) {
    s_bootRecoveryLastLevel = level;
    s_bootRecoveryStableSince = now;
  }
  if (level == HIGH) s_bootRecoverySawHigh = true;

  // A LOW that was already present at the first sample is only trusted after
  // the longer initial settle — otherwise the strapping-pin release transient
  // would enter setup mode on every boot. Once the pin has been HIGH, the
  // normal debounce applies.
  unsigned long needMs = s_bootRecoverySawHigh
    ? WIFI_RECOVERY_BOOT_DEBOUNCE_MS
    : WIFI_RECOVERY_BOOT_INITIAL_SETTLE_MS;
  if (level == LOW && now - s_bootRecoveryStableSince >= needMs) {
    s_bootRecoveryRequested = true;
    s_bootRecoveryPolling = false;
    LOG_I(LOG_TAG_MAIN, "BOOT pressed in the startup window — Wi-Fi setup requested");
  }
}

/** Boot-screen delay that keeps the startup window polling (and exits on a press). */
static void bootWindowDelay(unsigned long ms) {
  unsigned long start = millis();
  while (millis() - start < ms && s_bootRecoveryPolling) {
    pollBootRecoveryWindow();
    delay(5);
  }
}

// ─── Setup ───────────────────────────────────────────────────────────────────
void setup() {
  // 0. BOOT-button Wi-Fi recovery window — starts immediately after RESET.
  // Must run before anything else can own GPIO 0 or begin connecting.
  startBootRecoveryWindow();

  // 1. Serial + logger
  Serial.begin(115200);
  delay(200);
  LOG_I(LOG_TAG_MAIN, "=== HeyNonu Firmware by OceanLabz ===");
  LOG_I(LOG_TAG_MAIN, "Firmware: %s", FW_VERSION);
  LOG_I(LOG_TAG_MAIN, "Environment: %s", ACTIVE_ENV_NAME);
  LOG_I(LOG_TAG_MAIN, "Backend URL: %s", ACTIVE_BACKEND_URL);

  // 2. ConfigManager (NVS)
  if (!ConfigManager::begin()) {
    LOG_E(LOG_TAG_MAIN, "NVS init failed — continuing with defaults");
  }

  // Store firmware version
  ConfigManager::setString(ConfigManager::KEY_FW_VERSION, FW_VERSION);

  // 3. DisplayManager (TFT) → friendly staged startup
  DisplayManager::begin();
  DisplayManager::showBoot(FW_VERSION);
  // The existing 700 ms logo dwell now ALSO polls the BOOT window, then the
  // hint is shown for the remainder of the 3 s window (returns early on a
  // confirmed press). Everything the user already sees stays in place.
  bootWindowDelay(700);
  DisplayManager::showBootStage("Starting up", "BOOT = Wi-Fi setup");
  bootWindowDelay(WIFI_RECOVERY_BOOT_WINDOW_MS);
  DisplayManager::showBootStage("Initializing", "hardware...");

  // 4. SDManager (mount SD, build index)
  DisplayManager::showBootStage("Mounting SD", "card...");
  if (SDManager::begin()) {
    LOG_I(LOG_TAG_MAIN, "SD card mounted: %s, %d%% used",
      SDManager::getCardType().c_str(), SDManager::getUsedPercent());
  } else {
    LOG_W(LOG_TAG_MAIN, "SD card not mounted — playback disabled");
    DisplayManager::showBootStage("SD missing", "insert card...");
    delay(1200);
  }

  // 5. AudioManager (I²S speaker)
  if (AudioManager::begin()) {
    LOG_I(LOG_TAG_MAIN, "Audio ready");
  }

  // 5b. SettingsManager — load persisted settings from NVS and apply them to
  // AudioManager (volume), DisplayManager (brightness) and the timezone. This
  // is what restores the saved volume/brightness after a reboot.
  SettingsManager::begin();

  // 6. WiFiManager
  // First-boot onboarding: on a freshly flashed device (no saved Wi-Fi
  // credentials and nothing to play yet) the speaker announces that the
  // device needs internet before it can be used. The cue is queued on the
  // audio task and plays once playback starts, while the SETUP screen /
  // captive portal show the same instructions visually.
  //
  // Manual Wi-Fi switch: when BOOT was pressed inside the 3 s startup window
  // the saved network is skipped entirely and the EXISTING setup hotspot
  // opens immediately — the same portal, page and credential storage used on
  // first boot. The parent picks a different network from their phone, the
  // credentials are saved, and the device joins it (portal /save → tick()
  // success window → switchToStaAfterPortal → WifiConnected event).
  const bool forceSetup = s_bootRecoveryRequested;
  if (forceSetup) {
    LOG_I(LOG_TAG_MAIN, "BOOT pressed during startup window — entering Wi-Fi configuration mode");
    AudioManager::playVoicePrompt(VoicePrompt::SETUP);
  } else if (!WiFiManager::hasSavedCredentials()) {
    AudioManager::playVoicePrompt(VoicePrompt::SETUP);
  }
  DisplayManager::showBootStage(forceSetup ? "Wi-Fi Setup" : "Connecting",
                                forceSetup ? "hotspot starting..." : "to Wi-Fi...");
  // Bounded inside WiFiManager::begin(): saved network (<= 7 s) + REAL
  // internet check (<= 3 s) = the 10 s recovery budget. Any failure switches
  // to the setup hotspot instead of retrying forever.
  WiFiManager::begin(forceSetup);

  // 7. NTP sync (only if Wi-Fi connected)
  if (WiFiManager::isConnected()) {
    DisplayManager::showBootStage("Wi-Fi Connected", WiFiManager::getIP());
    TimeUtils::begin(5.5);  // IST = UTC+5:30
    DisplayManager::showBootStage("Dashboard", "connecting...");
  } else if (WiFiManager::isSetupPortalActive()) {
    // No saved network, saved network unavailable, or no internet: the setup
    // hotspot is up and the SETUP screen (SSID + portal address) follows.
    DisplayManager::showBootStage("Wi-Fi Setup", "hotspot ready");
  } else {
    DisplayManager::showBootStage("Wi-Fi down", "retrying...");
    delay(1000);
  }

  // 8. WebApiClient (backend REST client)
  WebApiClient::begin();

  // 9. PairingManager
  PairingManager::begin();

  // Decide paired vs pairing from the BACKEND (the authority — the dashboard
  // pairs there) BEFORE touching any OTP state. The device's own NVS flag is
  // only a shortcut; it can be missing on a reflashed device even though the
  // dashboard still shows it as paired.
  enterPairedOrPairingMode();

  // 9b. MqttClient — real-time command channel from the dashboard (settings,
  // volume, test sound, play/stop). Runs its own network task; if the broker
  // is unreachable it retries in the background and the HTTP heartbeat
  // remains the fallback for settings delivery.
  MqttClient::begin();
  MqttClient::startTask();

  // 9. SpeechManager (mic)
  if (SpeechManager::begin()) {
    LOG_I(LOG_TAG_MAIN, "Speech ready");
  }

  // 9c. AiRecordingManager — allocates PSRAM buffer for long-press recording.
  //     Must init before SpeechManager uses it, but after SDManager (needs SD
  //     for saving) and AudioManager (stops playback before recording).
  if (AiRecordingManager::begin()) {
    LOG_I(LOG_TAG_MAIN, "AI Recording manager ready");
  }

  // 9d. ConversationManager — normal AI conversation (Slice 1). Starts the
  //     conversation task; requests arrive later via the Intent::UNKNOWN
  //     branch of onVoiceIntent(). No button or media-flow changes.
  if (ConversationManager::begin()) {
    LOG_I(LOG_TAG_MAIN, "Conversation manager ready");
  }

  // 9e. Custom MCP hardware: run every device module in
  //     src/custom_devices/CustomDevices.h — each init()s its GPIOs and registers
  //     its tools into the McpServer registry. Registration MUST happen
  //     BEFORE ConversationManager's first turn reads the tool list; before
  //     ConversationManager::begin() is the natural point.
  LOG_I(LOG_TAG_MAIN, "Registering custom MCP devices (%u tools after this step)",
        (unsigned)McpServer::toolCount());
  CustomDeviceList::registerAllDevices();
  LOG_I(LOG_TAG_MAIN, "MCP registry ready: %u tools registered",
        (unsigned)McpServer::toolCount());

  // Setup event bus subscribers
  setupEventBusSubscribers();

  // 9b. PowerManager (idle dimming) — subscribes to activity events itself.
  PowerManager::begin();

  // 10. Create FreeRTOS tasks
  AudioManager::startTask();
  SpeechManager::startTask();
  // BOOT availability follows the local mic-task lifecycle, not dashboard
  // connectivity. The settling guard still rejects reset-time GPIO activity.
  SpeechManager::enableBootButton();

  LOG_I(LOG_TAG_MAIN, "Boot complete — entering main loop");
}

// ─── Main loop ───────────────────────────────────────────────────────────────
void loop() {
  // Event dispatch
  EventBus::dispatch();

  // Wi-Fi management
  WiFiManager::tick();

  // Display refresh
  DisplayManager::tick();

  // Idle power-saving — dims the backlight after 10 min without activity.
  // Non-blocking; waking is event-driven (BOOT press, playback, etc.).
  PowerManager::tick();

  // While unpaired, keep the displayed OTP valid on the backend and poll for
  // the dashboard pairing claim.
  if (!PairingManager::isPaired() && WiFiManager::isConnected()) {
    pollPairingClaim();
  }

  // When paired, send a periodic heartbeat to the backend so the dashboard
  // can track online status and display the SD-card media index.
  if (PairingManager::isPaired() && WiFiManager::isConnected()) {
    sendHeartbeat();
  }

  // Tick the scheduler every loop iteration. SchedulerManager::tick() checks
  // the current time once per minute (NTP-synced) and fires any matching
  // schedule by publishing EventTopic::ScheduleTrigger (handled by
  // onScheduleTrigger → PlaybackManager::playByName).
  if (PairingManager::isPaired()) {
    SchedulerManager::tick();
  }

  // Update idle screen clock periodically
  static unsigned long lastClockUpdate = 0;
  if (PairingManager::isPaired() &&
      WiFiManager::isConnected() &&
      DisplayManager::getScreen() == Screen::IDLE &&
      millis() - lastClockUpdate > 10000) {
    lastClockUpdate = millis();
    DisplayManager::updateIdleStatus(
      TimeUtils::nowHHMM(),
      WiFiManager::getRSSI(),
      SDManager::isMounted(),
      WiFiManager::isConnected(),
      s_dashboardWasOnline
    );
  }

  // Yield to other tasks
  vTaskDelay(pdMS_TO_TICKS(10));
}

// ─── Event bus subscribers ───────────────────────────────────────────────────

static void setupEventBusSubscribers() {
  EventBus::subscribe(EventTopic::VoiceIntent, onVoiceIntent);
  EventBus::subscribe(EventTopic::PlaybackStarted, onPlaybackStarted);
  EventBus::subscribe(EventTopic::PlaybackStopped, onPlaybackEnded);
  EventBus::subscribe(EventTopic::PlaybackEnded, onPlaybackEnded);
  EventBus::subscribe(EventTopic::SdMounted, onSdMounted);
  EventBus::subscribe(EventTopic::SdRemoved, onSdRemoved);
  EventBus::subscribe(EventTopic::WifiConnected, onWifiConnected);
  EventBus::subscribe(EventTopic::WifiDisconnected, onWifiDisconnected);
  EventBus::subscribe(EventTopic::PairingSuccess, onPairingSuccess);
  EventBus::subscribe(EventTopic::OtaStart, onOtaStart);
  EventBus::subscribe(EventTopic::OtaProgress, onOtaProgress);
  EventBus::subscribe(EventTopic::OtaDone, onOtaDone);
  EventBus::subscribe(EventTopic::OtaFail, onOtaFail);
  EventBus::subscribe(EventTopic::ScheduleTrigger, onScheduleTrigger);
  EventBus::subscribe(EventTopic::AiRecordingComplete, onAiRecordingComplete);
  EventBus::subscribe(EventTopic::AiRecordingFailed, onAiRecordingFailed);

  LOG_I(LOG_TAG_MAIN, "Event bus subscribers registered");
}

// ─── Schedule trigger handler ────────────────────────────────────────────────
// Fired by SchedulerManager::tick() when the current time matches a schedule.
// The payload carries the media name AND the playback mode so "loop" (and
// other modes) are honored instead of always playing single-shot.
static void onAiRecordingComplete(const void *payload) {
  if (!payload) return;

  const AiRecordingMetadata *meta = static_cast<const AiRecordingMetadata *>(payload);
  LOG_I(LOG_TAG_MAIN, "AI recording saved: id=%s, duration=%lu ms, size=%u bytes",
    meta->id.c_str(), meta->durationMs, (unsigned)meta->fileSizeBytes);

  // Try to upload to the backend immediately if connected and paired.
  // If upload fails (e.g. network issue), the recording stays on the SD card
  // and will be retried on the next heartbeat.
  if (WiFiManager::isConnected() && PairingManager::isPaired()) {
    LOG_I(LOG_TAG_MAIN, "Attempting immediate upload of AI recording...");
    if (AiRecordingManager::uploadLastRecording()) {
      LOG_I(LOG_TAG_MAIN, "AI recording uploaded to dashboard successfully");
      DisplayManager::showToast("Synced to dashboard");
    } else {
      LOG_W(LOG_TAG_MAIN, "Immediate upload failed — will retry on heartbeat");
      DisplayManager::showToast("Saved — will sync later");
    }
  } else {
    LOG_I(LOG_TAG_MAIN, "Offline — recording saved locally, will sync when connected");
    DisplayManager::showToast("Saved locally");
  }

  // Return to idle after brief feedback
  delay(500);
  DisplayManager::returnToIdle();
}

static void onAiRecordingFailed(const void *payload) {
  LOG_E(LOG_TAG_MAIN, "AI recording failed: %s",
    payload ? *static_cast<const String *>(payload) : "unknown error");
  DisplayManager::returnToIdle();
}

static void onScheduleTrigger(const void *payload) {
  if (!payload) {
    LOG_W(LOG_TAG_MAIN, "ScheduleTrigger event with null payload");
    return;
  }

  const ScheduleTriggerPayload *trigger =
    static_cast<const ScheduleTriggerPayload *>(payload);

  // ── AI reminder schedules → repeating alert until BOOT ───────────────
  // AI reminders sync from the backend with the reminder chime as their
  // media ("AI Reminder", category Reminders). Those fire the alert instead
  // of a one-shot playback: the audio keeps repeating until the user presses
  // BOOT (see SpeechManager.cpp, BOOT press → AudioManager::stopReminderAlert).
  // All other schedules play normally, exactly as before.
  bool isReminderAlert = trigger->mediaName.equalsIgnoreCase("AI Reminder");
  if (!isReminderAlert) {
    const MediaEntry *reminderEntry = SDManager::findMedia(trigger->mediaName);
    if (reminderEntry && reminderEntry->category.equalsIgnoreCase("Reminders")) {
      isReminderAlert = true;
    }
  }
  if (isReminderAlert) {
    LOG_I(LOG_TAG_MAIN, "AI reminder due — media='%s' — starting alert (buzz until BOOT)",
      trigger->mediaName.c_str());
    // Show the reminder subject on screen instead of a generic toast. The
    // backend extracts the AI reminder's LLM title into `reminderSubject`
    // (from the schedule's AI marker). An empty value (older backend,
    // dashboard schedule with a Reminders-category sound) falls back to the
    // generic display text inside showReminder().
    DisplayManager::showReminder(trigger->reminderSubject);

    // ── Notification mode: spoken ("spoken") vs chime (default) ──────────
    // "Spoken" mode: synthesize a natural sentence from the ACTUAL subject
    // (never hardcoded) and loop that audio as the alert, keeping every
    // existing behavior: repeats until BOOT, BOOT dismiss-only, follow-
    // up-listen guard, display stays up. The screen shows "Reminder!"-style
    // subject text and the spoken audio carries the notification.
    // Chime mode: unchanged repeating-alert path.
    String spokenPath;
    if (SettingsManager::getReminderVoiceMode() == "spoken") {
      String subject = trigger->reminderSubject;
      subject.trim();
      if (subject.length() > 0) {
        // Natural spoken sentence from the ACTUAL subject, exactly once.
        // Tone rules match natural English:
        //   verb-like subject ("Drink water", "Drinking water",
        //   "Have tea", "Take medicine")  → "It's time to drink water."
        //   noun subject ("Meeting with ABC", a name, "Medicine")
        //                                  → "You have a meeting with ABC."
        // A subject counts as verb-like when it STARTS with a verb word at a
        // word boundary (prefix match, so compound forms like "Drinking…"
        // are caught), and gerunds ("Drinking") are normalized to the bare
        // verb ("drink"). Nouns like "Meeting…" fall into the noun sentence.
        // The screen text (showReminder) keeps the raw subject — this only
        // shapes the spoken sentence.
        String message;
        static const char *const kVerbStarts[] = {
          "drink", "have", "take", "eat", "go", "call", "buy",
          "feed", "read", "write", "clean", "sleep", "wake",
          "study", "play", "brush", "walk", "check", "do", "practise",
          "practice", "give", "put", "finish", "start", "pack", "pray",
        };
        String subjLower = subject;
        subjLower.toLowerCase();
        bool startsWithVerb = false;
        for (const char *v : kVerbStarts) {
          // Prefix match WITHOUT requiring a following space: "drink water",
          // "drinking water", "take your medicine" all match their verb;
          // "meeting with ABC" also technically starts with "meet", so the
          // bespoke-meeting pattern below resolves that case correctly.
          // Boundary rule: the char AFTER the verb must be a space, a hyphen,
          // 'ing' (gerund form), or end-of-subject — this keeps "watch TV"
          // from matching "water"-style false positives.
          size_t vLen = strlen(v);
          if (subjLower.length() > vLen) {
            const char *nextPair = subjLower.c_str() + vLen;
            bool boundary = (nextPair[0] == ' ') || (nextPair[0] == '-')
                          || (strncmp(nextPair, "ing", 3) == 0)
                          || (strncmp(nextPair, " your ", 6) == 0)
                          || (strncmp(nextPair, " the ", 5) == 0)
                          || (strncmp(nextPair, " a ", 3) == 0);
            if (boundary) { startsWithVerb = true; break; }
          } else if (subjLower.length() == vLen) {
            startsWithVerb = true; break;  // verb alone = imperative subject
          }
        }
        // Normalize gerunds ("Drinking water" → "drink water") and rebuild.
        if (startsWithVerb) {
          String verbPhrase = subject;
          String lower = subject; lower.toLowerCase();
          if (lower.startsWith("drinking")) verbPhrase = "drink" + subject.substring(8);
          else if (lower.startsWith("having")) verbPhrase = "have" + subject.substring(6);
          else if (lower.startsWith("taking")) verbPhrase = "take" + subject.substring(6);
          else if (lower.startsWith("eating")) verbPhrase = "eat" + subject.substring(6);
          else if (lower.startsWith("going")) verbPhrase = "go" + subject.substring(5);
          else if (lower.startsWith("calling")) verbPhrase = "call" + subject.substring(7);
          else if (lower.startsWith("reading")) verbPhrase = "read" + subject.substring(7);
          else if (lower.startsWith("studying")) verbPhrase = "study" + subject.substring(8);
          else if (lower.startsWith("playing")) verbPhrase = "play" + subject.substring(6);
          else if (lower.startsWith("cleaning")) verbPhrase = "clean" + subject.substring(8);
          else if (lower.startsWith("brushing")) verbPhrase = "brush" + subject.substring(8);
          else if (lower.startsWith("walking")) verbPhrase = "walk" + subject.substring(7);
          else if (lower.startsWith("meeting")) verbPhrase = "meet" + subject.substring(7);
          subject = verbPhrase;
        }
        if (startsWithVerb) {
          message = "It's time to " + subject;
        } else if (subjLower.startsWith("meeting")) {
          // "Meeting with ABC" → "You have a meeting with ABC." (natural);
          // generic "You have a <noun>." would clip names/details, so only
          // this one gets a bespoke natural pattern and everything else uses
          // the safe pattern below.
          message = "You have a " + subject;
        } else {
          message = "It's time for your " + subject;
        }
        LOG_I(LOG_TAG_MAIN, "Reminder spoken notification: '%s'", message.c_str());
        // Blocking (~seconds) — safe here: onScheduleTrigger runs on the main
        // loop task, the alert screen is already up, and audio ops are
        // serialized elsewhere the same way (conversation TTS). synthesizeSpeech
        // routes by account provider (groq → Groq TTS, bridge endpoint →
        // /tts bridge); when the provider has no TTS of its own (e.g. "openai"),
        // synthesizeSpeechDirectOpenAi uses the SAME dashboard-configured key
        // against api.openai.com — no new credentials. Empty result (offline,
        // missing key, API error) → startReminderAlert falls back to the chime.
        spokenPath = SpeechManager::synthesizeSpeech(message);
        if (spokenPath.length() == 0) {
          // Fallbacks are provider-gated: api.openai.com only accepts OpenAI
          // keys — sending a Groq key there is a guaranteed 401, so that
          // attempt previously wasted ~1.5 s and produced a misleading log.
          // Now it runs only when the account provider IS OpenAI. Any other
          // provider without a working TTS goes straight to the chime.
          if (SettingsManager::getAiProvider() == "openai") {
            LOG_W(LOG_TAG_MAIN, "Primary TTS unavailable — trying direct OpenAI TTS");
            spokenPath = SpeechManager::synthesizeSpeechDirectOpenAi(message);
          }
        }
        if (spokenPath.length() == 0) {
          LOG_W(LOG_TAG_MAIN, "Spoken TTS failed — falling back to chime alert");
        }
      } else {
        LOG_I(LOG_TAG_MAIN, "Spoken mode but no reminder subject — using chime");
      }
    }
    // One-time schedules auto-disable after firing (SchedulerManager::tick).
    // The single-use spoken TTS scratch file must not accumulate on the SD
    // card, so the one-time flag rides along and disposal happens at BOOT
    // dismissal (AudioManager::stopReminderAlert). Recurring reminders keep
    // their file (regenerated every trigger anyway).
    bool oneTime = (trigger->type == ScheduleType::ONE_TIME);
    LOG_I(LOG_TAG_MAIN, "Reminder classification: %s",
      oneTime ? "one-time (audio cleanup on dismiss)" : "recurring (audio kept)");
    AudioManager::startReminderAlert(spokenPath, oneTime);
    return;
  }

  LOG_I(LOG_TAG_MAIN, "Schedule triggered — playing '%s' (mode=%s)",
    trigger->mediaName.c_str(), trigger->mode.c_str());

  if (!SDManager::isMounted()) {
    LOG_E(LOG_TAG_MAIN, "Cannot play scheduled media: SD card not mounted");
    return;
  }

  bool ok = PlaybackManager::playByName(trigger->mediaName, trigger->mode);
  if (!ok) {
    LOG_E(LOG_TAG_MAIN, "Scheduled media '%s' not found on SD card",
      trigger->mediaName.c_str());
    DisplayManager::showMediaNotFound(trigger->mediaName);
  }
}

/**
 * Voice-created schedule helper: render the device-local date `days` days
 * from now as "YYYY-MM-DD". Uses the NTP-synced (or heartbeat serverTime)
 * clock and the device's configured UTC offset so "tomorrow" is always the
 * user's own wall-clock tomorrow — never the server's or UTC's.
 */
static String localDateAfterDays(int days) {
  time_t target = TimeUtils::nowEpoch() + (time_t)days * 86400;
  struct tm tv;
  localtime_r(&target, &tv);
  char buf[11];
  strftime(buf, sizeof(buf), "%Y-%m-%d", &tv);
  return String(buf);
}

static void onVoiceIntent(const void *payload) {
  if (!payload) return;

  const String *text = static_cast<const String *>(payload);
  VoiceIntent intent = VoiceCommandManager::parse(*text);

  LOG_I(LOG_TAG_MAIN, "Voice intent: %s (target='%s', path='%s')",
    VoiceCommandManager::intentToString(intent.intent).c_str(),
    intent.target.c_str(),
    intent.matchedPath.c_str());

  switch (intent.intent) {
    case Intent::PLAY:
      if (intent.matchedPath.length() > 0) {
        // Stop any currently playing media before starting the new one so
        // the user can switch tracks mid-playback ("Play ABC" while a song
        // is already running). AudioManager::stop() is a no-op if nothing
        // is playing, so this is always safe.
        if (AudioManager::isRunning()) {
          LOG_I(LOG_TAG_MAIN, "Stopping current playback before new media");
          AudioManager::stop();
        }
        AudioManager::playFile(intent.matchedPath);
        // LOOP IS OPT-IN: looping activates only when the utterance itself
        // explicitly asked for it (VoiceCommandManager sets intent.loop —
        // e.g. "play the lesson in a loop", "keep repeating this lesson",
        // Hindi "लूप में चलाओ" / "दोहराओ" / "बार बार"). A plain
        // BOOT-triggered media request plays ONCE — the BOOT press never
        // enables looping by itself.
        if (intent.loop) {
          // playFile() just reset the mode to SINGLE under the state lock,
          // so LOOP set now applies to THIS playback session only: the
          // audio task re-reads the mode at natural end-of-file and
          // re-decodes the same file (repetitions need no BOOT re-press).
          // Every later playFile()/playPlaylist() resets to SINGLE first,
          // so loop state never leaks into the next media file, AI
          // response, cue or reminder. Decoder + I²S ownership stay held by
          // the audio task across repetitions (no early file reopen);
          // cancellation below releases everything and clears the mode.
          AudioManager::setMode(PlaybackMode::LOOP);
        }
      } else {
        DisplayManager::showMediaNotFound(intent.target);
        // TTS: "I couldn't find that media on your SD card."
        String ttsPath = SpeechManager::synthesizeSpeech(
          "I couldn't find that media on your SD card.");
        if (ttsPath.length() > 0) {
          // Stop current playback so the TTS message is audible.
          if (AudioManager::isRunning()) {
            AudioManager::stop();
          }
          AudioManager::playFile(ttsPath);
        }
      }
      break;

    case Intent::SCHEDULE: {
      // Voice-created media schedule ("play the maths lesson at 10 pm
      // tomorrow", "play the science lesson after 2 minutes", "play this
      // lesson at 7 PM every day"). A schedule is created ONLY when the
      // utterance contained a confident spoken time or delay; otherwise a
      // short clarification question is asked instead of guessing. Media
      // must resolve on THIS device's SD card before anything is sent.
      if (intent.matchedPath.length() > 0) {
        if (!intent.hasTime && !intent.relative) {
          // Ambiguous time — never create an incorrect schedule.
          LOG_I(LOG_TAG_MAIN, "Schedule media matched but no time spoken — asking for clarification");
          String askPath = SpeechManager::synthesizeSpeech(
            "Sure! What time should I schedule that for?");
          if (askPath.length() > 0) {
            if (AudioManager::isRunning()) AudioManager::stop();
            AudioManager::playFile(askPath);
          }
          break;
        }

        // Resolve the scheduled moment on the DEVICE's own local clock.
        const char *schedMode = intent.loop ? "loop" : "single";
        // Recurring ("... every day") uses the platform's DAILY row
        // semantics — no targetDate, one-time past-guard does not apply.
        const bool entryDaily = intent.recurring;
        int dayOffset = 0;
        String targetDate;
        String schedTime;
        if (intent.relative) {
          // Relative delay ("after 2 minutes", "in 5 minutes"): fire at
          // now+delay on the local clock — a delay crossing midnight lands
          // on the correct target date automatically. The "past time rolls
          // to tomorrow" rule below must NOT apply: the delay is measured
          // from RIGHT NOW, so it can never lie in the past.
          time_t fireEpoch = TimeUtils::nowEpoch() + (time_t)intent.delaySeconds;
          struct tm fireTm;
          localtime_r(&fireEpoch, &fireTm);
          char fireDate[11];
          strftime(fireDate, sizeof(fireDate), "%Y-%m-%d", &fireTm);
          char fireTime[6];
          strftime(fireTime, sizeof(fireTime), "%H:%M", &fireTm);
          targetDate = String(fireDate);
          schedTime = String(fireTime);
        } else {
          // "At 7" with 7 o'clock already past today rolls to tomorrow so no
          // schedule is ever created in the past.
          dayOffset = intent.dayOffset;
          String nowHHMM = TimeUtils::nowHHMM();
          if (nowHHMM.length() == 5) {
            int nowMinuteOfDay = nowHHMM.substring(0, 2).toInt() * 60 +
                                 nowHHMM.substring(3, 5).toInt();
            int wantMinuteOfDay = intent.hour * 60 + intent.minute;
            if (dayOffset <= 0 && wantMinuteOfDay <= nowMinuteOfDay) {
              dayOffset = 1;
            }
          }
          targetDate = entryDaily ? String("") : localDateAfterDays(dayOffset);
          char schedTimeBuf[8];
          snprintf(schedTimeBuf, sizeof(schedTimeBuf), "%02d:%02d",
            intent.hour, intent.minute);
          schedTime = String(schedTimeBuf);
        }

        if (!PairingManager::isPaired() || !WiFiManager::isConnected()) {
          LOG_W(LOG_TAG_MAIN, "Schedule request but device offline/unpaired — not scheduled");
          String offlinePath = SpeechManager::synthesizeSpeech(
            "I couldn't reach your account to save that schedule right now.");
          if (offlinePath.length() > 0) {
            if (AudioManager::isRunning()) AudioManager::stop();
            AudioManager::playFile(offlinePath);
          }
          break;
        }

        DeviceScheduleResult schedRes;
        // The schedule contract always uses the RESOLVED file's identity
        // (MediaEntry::name from the SD index), never the raw spoken title:
        // backend verification matches the library Media row the file was
        // downloaded from, dashboard + heartbeat echo and the local cache
        // all carry the same name, and SD playback at fire time re-resolves
        // it. "play Cinderella" with the file cindrella.mp3 sends
        // "cindrella", so the exact library name verifies and 400s never
        // happen for a file that is really on the SD card.
        const String canonicalMedia = intent.matchedName.length() > 0
          ? intent.matchedName : intent.target;
        bool saved = WebApiClient::createMediaSchedule(
          canonicalMedia, schedTime, targetDate, schedMode,
          entryDaily ? "daily" : "once", &schedRes);
        if (saved && schedRes.verified) {
          LOG_I(LOG_TAG_MAIN, "Schedule created: id=%s media='%s' at %s %s (mode=%s)",
            schedRes.id.c_str(), canonicalMedia.c_str(), targetDate.c_str(),
            schedRes.time.c_str(), schedMode);

          // Upsert into the local schedule cache immediately so the device
          // fires at the scheduled time even if the next heartbeat (which
          // also syncs the canonical row) is delayed. The heartbeat
          // syncSchedules preserves fired state by id.
          ScheduleEntry entry;
          entry.id = schedRes.id.length() > 0 ? schedRes.id : intent.target;
          entry.time = schedRes.time.length() > 0 ? schedRes.time : schedTime;
          for (int i = 0; i < 7; i++) entry.days[i] = 1;
          // DAILY rows fire every day (shouldFireToday returns true and the
          // fired latch is one-time-only); ONE_TIME rows fire once on the
          // target date via the dated-catch-up logic in the tick.
          entry.type = entryDaily ? ScheduleType::DAILY : ScheduleType::ONE_TIME;
          entry.mediaName = canonicalMedia;
          entry.reminderSubject = "";
          entry.targetDate = entryDaily ? String("")
            : (schedRes.targetDate.length() > 0 ? schedRes.targetDate : targetDate);
          entry.mode = schedMode;
          entry.enabled = true;
          entry.fired = false;
          SchedulerManager::upsertSchedule(entry);

          // Spoken confirmation with the scheduled 12-hour clock text — the
          // ACTUAL moment the backend persisted, not a re-parse of the raw
          // utterance. Confirmed only AFTER the row was saved + verified.
          int confirmHour = schedTime.substring(0, 2).toInt();
          int confirmMinute = schedTime.substring(3, 5).toInt();
          int h12 = confirmHour % 12;
          if (h12 == 0) h12 = 12;
          const char *meridiem = confirmHour >= 12 ? "PM" : "AM";
          String timeText = String(h12) + ":" +
            (confirmMinute < 10 ? "0" : "") + String(confirmMinute) + " " + meridiem;
          String whenText;
          if (intent.relative) {
            int secs = intent.delaySeconds;
            if (secs % 3600 == 0)    whenText = String(" in ") + String(secs / 3600) + " hours";
            else if (secs % 60 == 0) whenText = String(" in ") + String(secs / 60) + " minutes";
            else                     whenText = String(" in ") + String(secs) + " seconds";
          } else {
            whenText = (dayOffset == 1 ? String(" tomorrow")
                      : dayOffset == 2 ? String(" after tomorrow")
                      : String(""));
          }
          String confirmMsg = String("Okay! I'll play ") + canonicalMedia +
            whenText +
            (entryDaily ? String(" every day ") : String("")) +
            " at " + timeText +
            (intent.loop ? String(", and keep playing it on loop.") : String("."));
          String confirmPath = SpeechManager::synthesizeSpeech(confirmMsg);
          if (confirmPath.length() > 0) {
            if (AudioManager::isRunning()) AudioManager::stop();
            AudioManager::playFile(confirmPath);
          }
        } else if (!saved && schedRes.mediaError.indexOf("Media not found") >= 0) {
          // The backend could NOT verify the media against this device's
          // library — an honest failure instead of a false confirmation.
          LOG_W(LOG_TAG_MAIN, "Schedule backend cannot verify media '%s'", intent.target.c_str());
          String verifyPath = SpeechManager::synthesizeSpeech(
            "I couldn't verify that file with your account. Please add it to your library first.");
          if (verifyPath.length() > 0) {
            if (AudioManager::isRunning()) AudioManager::stop();
            AudioManager::playFile(verifyPath);
          }
        } else {
          // Backend unreachable/refused — report, never fake success.
          LOG_W(LOG_TAG_MAIN, "Schedule save failed (verified=%s, err=%.80s)",
            schedRes.verified ? "yes" : "no", schedRes.mediaError.c_str());
          String failPath = SpeechManager::synthesizeSpeech(
            "I couldn't save that schedule right now. Please try again.");
          if (failPath.length() > 0) {
            if (AudioManager::isRunning()) AudioManager::stop();
            AudioManager::playFile(failPath);
          }
        }
      } else {
        DisplayManager::showMediaNotFound(intent.target);
        // TTS: "I couldn't find that media on your SD card."
        String ttsPath = SpeechManager::synthesizeSpeech(
          "I couldn't find that media on your SD card.");
        if (ttsPath.length() > 0) {
          // Stop current playback so the TTS message is audible.
          if (AudioManager::isRunning()) {
            AudioManager::stop();
          }
          AudioManager::playFile(ttsPath);
        }
      }
      break;
    }

    case Intent::STOP:
      AudioManager::stop();
      // An explicit stop ends any requested loop session: clear the mode
      // so no later playback inherits it (playFile() also resets to
      // SINGLE first, this closes the explicit path).
      AudioManager::setMode(PlaybackMode::SINGLE);
      break;

    case Intent::PAUSE:
      AudioManager::pause();
      break;

    case Intent::RESUME:
      AudioManager::resume();
      break;

    case Intent::REPEAT:
      AudioManager::setMode(PlaybackMode::LOOP);
      break;

    case Intent::NEXT:
      AudioManager::next();
      break;

    case Intent::PREVIOUS:
      AudioManager::prev();
      break;

    case Intent::LOUDER:
      // SettingsManager (not AudioManager) so the new level persists to NVS
      // and survives reboot — same path the dashboard/MQTT settings use.
      SettingsManager::setVolume(SettingsManager::getVolume() + 2);
      
      DisplayManager::showToast("Volume: " + String(AudioManager::getVolume()));
      break;

    case Intent::QUIETER:
      SettingsManager::setVolume(SettingsManager::getVolume() - 2);
      DisplayManager::showToast("Volume: " + String(AudioManager::getVolume()));
      break;

    case Intent::SET_VOLUME: {
      // Numeric level from parse() ("set volume to 100"). Numbers above the
      // 0–21 hardware scale are read as a percentage and mapped onto it
      // ("set volume 50" ≈ half volume); values ≤ 21 apply directly.
      int level = intent.target.toInt();
      if (level > 21) level = (level * 21 + 50) / 100;
      SettingsManager::setVolume(level);
      DisplayManager::showToast("Volume: " + String(AudioManager::getVolume()));
      break;
    }

    case Intent::BRIGHTER:
      SettingsManager::setBrightness(SettingsManager::getBrightness() + 10);
      DisplayManager::showToast("Brightness: " + String(SettingsManager::getBrightness()));
      break;

    case Intent::DIMMER:
      SettingsManager::setBrightness(SettingsManager::getBrightness() - 10);
      DisplayManager::showToast("Brightness: " + String(SettingsManager::getBrightness()));
      break;

    case Intent::SET_BRIGHTNESS:
      // Voice never turns the display fully off — a 0 (or a mis-heard
      // "set brightness to 0") would black the screen with no button to
      // recover it. Floor at 5%.
      {
        int level = intent.target.toInt();
        if (level < 5) level = 5;
        SettingsManager::setBrightness(level);
        DisplayManager::showToast("Brightness: " + String(SettingsManager::getBrightness()));
      }
      break;

    case Intent::UNKNOWN:
    default:
      // ── Normal AI conversation entry (Slice 1) ──────────────────────────
      // Approved Option C: an utterance that is neither a control intent nor
      // an SD media request (previously logged as UNKNOWN and ignored) flows
      // into conversation mode. "play X" with no match keeps the existing
      // PLAY/media-not-found behavior above — only this previously-dead
      // bucket changes. handleUtterance() never blocks (hands off to the
      // conversation task) so the mic task stays responsive.
#if CONVERSATION_ENABLED
      ConversationManager::handleUtterance(*text);
#else
      LOG_W(LOG_TAG_MAIN, "Unknown voice intent");
#endif
      break;
  }
}

static void onPlaybackStarted(const void *payload) {
  String title = PlaybackManager::getCurrentName();
  if (title.length() == 0) {
    title = AudioManager::getCurrentFile();
    int slash = title.lastIndexOf('/');
    if (slash >= 0) title = title.substring(slash + 1);
  }
  DisplayManager::showNowPlaying(title, "", "single");
}

static void onPlaybackEnded(const void *payload) {
  DisplayManager::showIdle(
    TimeUtils::nowHHMM(),
    WiFiManager::getRSSI(),
    SDManager::isMounted(),
    WiFiManager::isConnected(),
    s_dashboardWasOnline,
    PairingManager::getDeviceName()
  );
}

static void onSdMounted(const void *payload) {
  LOG_I(LOG_TAG_MAIN, "SD mounted event");
  DisplayManager::showToast("SD card ready");
}

static void onSdRemoved(const void *payload) {
  LOG_W(LOG_TAG_MAIN, "SD removed event");
  DisplayManager::showSdMissing();
}

static void onWifiDisconnected(const void *payload) {
  LOG_W(LOG_TAG_MAIN, "Wi-Fi disconnected event");
  s_dashboardWasOnline = false;
  s_heartbeatRequested = false;
  AudioManager::cancelConnectionChime();
  // A queued "connected" onboarding prompt is moot once the link drops.
  AudioManager::cancelVoicePrompt();
  DisplayManager::setDashboardStatus(false);
  if (!AudioManager::isRunning()) DisplayManager::showNoWifi();
}

static void onWifiConnected(const void *payload) {
  LOG_I(LOG_TAG_MAIN, "Wi-Fi connected event (IP=%s, RSSI=%d)",
    WiFiManager::getIP().c_str(),
    WiFiManager::getRSSI());
  // A setup hotspot must not be showing now: either the parent saved new
  // credentials (portal handoff) or internet came back on the saved network.
  // Returning to the normal flow below (pairing decision / home screen) is
  // what makes the device usable again without a reboot.
  // Wi-Fi recovery only means the LAN link is back. Dashboard status is
  // updated only after an authenticated heartbeat succeeds.
  s_heartbeatRequested = true;

  // Sync NTP
  if (!TimeUtils::isSynced()) {
    TimeUtils::begin(5.5);
  }

  // If still unpaired, resolve pairing the same way as boot: ask the
  // backend FIRST so a device that is already paired there (restart /
  // reflash / lost NVS) never generates, shows, or announces an OTP. Only
  // a backend-confirmed unpaired device enters pairing mode. Handles the
  // case where the device booted in AP mode (no Wi-Fi) and the user just
  // configured Wi-Fi via the captive portal.
  if (!PairingManager::isPaired()) {
    LOG_I(LOG_TAG_MAIN, "Wi-Fi up while unpaired — resolving pairing state with backend");
    enterPairedOrPairingMode();
  } else if (DisplayManager::getScreen() == Screen::SETUP) {
    // Already-paired device that was showing the setup screen (BOOT recovery /
    // internet fallback): the link is usable again — leave the setup screen.
    DisplayManager::showIdle(
      TimeUtils::nowHHMM(),
      WiFiManager::getRSSI(),
      SDManager::isMounted(),
      WiFiManager::isConnected(),
      s_dashboardWasOnline,
      PairingManager::getDeviceName()
    );
  }
}

static void onOtaStart(const void *payload) {
  DisplayManager::showUpdateProgress(0);
}

static void onOtaProgress(const void *payload) {
  if (payload) DisplayManager::showUpdateProgress(*static_cast<const int *>(payload));
}

static void onOtaDone(const void *payload) {
  DisplayManager::showUpdateProgress(100);
}

static void onOtaFail(const void *payload) {
  DisplayManager::showError("Update failed", "Please try again later");
}

static void onPairingSuccess(const void *payload) {
  showPairedThenIdle();

  // Pull the AI configuration (provider, endpoint, API key, STT/TTS
  // providers) from the backend so SpeechManager uses the dashboard-
  // configured credentials. This runs once after pairing succeeds.
  if (WiFiManager::isConnected()) {
    LOG_I(LOG_TAG_MAIN, "Fetching AI config from backend...");
    WebApiClient::fetchAiConfig();
  }
}

static void showPairedThenIdle() {
  DisplayManager::showPaired();
  delay(3000);
  DisplayManager::showIdle(
    TimeUtils::nowHHMM(),
    WiFiManager::getRSSI(),
    SDManager::isMounted(),
    WiFiManager::isConnected(),
    true,
    PairingManager::getDeviceName()
  );
}

// ─── Pairing helpers ─────────────────────────────────────────────────────────
// Start pairing (generate OTP) and show the pairing screen. Called once Wi-Fi
// is confirmed up — never before, because the OTP is useless without backend
// connectivity.
static void startPairingAndShowOTP() {
  PairingManager::startPairing();
  DisplayManager::showPairing(
    PairingManager::getDeviceName(),
    PairingManager::getDeviceId(),
    PairingManager::getCurrentOTP()
  );
  LOG_I(LOG_TAG_MAIN, "Pairing started (deviceId=%s, otpLen=%d)",
    PairingManager::getDeviceId().c_str(),
    PairingManager::getCurrentOTP().length());
}

// ─── Paired recovery ──────────────────────────────────────────────────────
// Enter normal operation for a device the BACKEND says is paired, without
// generating, displaying, or announcing any OTP. Restores the device token
// via the register/claimIfPaired recovery path, fetches the AI config, and
// transitions to the idle screen.
static void recoverPairedDevice(bool refreshViaRegister) {
  if (refreshViaRegister) {
    LOG_I(LOG_TAG_MAIN, "Backend reports device paired — recovering without OTP");
    // Recovery path: /device/register with claimIfPaired=true hands back a
    // token for an already-paired device whose local token was lost
    // (registerForPairingAndClaimIfReady stores it via setDeviceToken +
    // completePairing).
    registerForPairingAndClaimIfReady();
  }

  if (!PairingManager::isPaired()) {
    // Register didn't hand back a token (backend answered 200 but without
    // one, or a transport hiccup). Leave the state as-is; the caller decides
    // — the backend stays the authority, and the pairing poller retries.
    LOG_W(LOG_TAG_MAIN, "Paired recovery did not yield a device token");
    return;
  }

  // Fetch AI config now so SpeechManager has the dashboard credentials.
  WebApiClient::fetchAiConfig();

  DisplayManager::showBootStage("Device Ready", "Welcome back!");
  delay(700);
  DisplayManager::showIdle(
    TimeUtils::nowHHMM(),
    WiFiManager::getRSSI(),
    SDManager::isMounted(),
    WiFiManager::isConnected(),
    s_dashboardWasOnline,
    PairingManager::getDeviceName()
  );
  s_heartbeatRequested = true;
}

// ─── Pairing-mode decision (backend is the authority) ─────────────────────
// Resolve the device's pairing state from the backend BEFORE any OTP logic:
// no OTP is generated, displayed, logged, or announced until this probe has
// answered "not paired". Covers the restart case (dashboard already paired,
// device NVS flag intact) AND the reflash case (NVS flag lost, dashboard
// still paired).
static void enterPairedOrPairingMode() {
  // The configuration hotspot is open: show the SETUP screen (SSID + portal
  // address) whether or not this device is paired, because that page is the
  // only way to finish Wi-Fi configuration. Boot fallback and BOOT recovery
  // both land here. The normal pairing/idle state is re-resolved as soon as
  // the link is really usable again (onWifiConnected).
  if (WiFiManager::isSetupPortalActive()) {
    LOG_W(LOG_TAG_MAIN, "Boot: setup hotspot active — showing SETUP screen. "
      "Connect to hotspot '%s%s' to configure Wi-Fi.",
      WIFI_AP_SSID_PREFIX, PairingManager::getDeviceId().c_str());
    DisplayManager::showSetup(
      String(WIFI_AP_SSID_PREFIX) + PairingManager::getDeviceId(),
      WiFiManager::getSetupApIP());
    return;
  }

  if (!WiFiManager::isConnected()) {
    if (PairingManager::isPaired()) {
      // Paired but offline — straight to idle, exactly like the old flow.
      // The heartbeat resumes by itself once Wi-Fi reconnects.
      LOG_I(LOG_TAG_MAIN, "Device paired (NVS) but offline — entering idle mode");
      recoverPairedDevice(false);
      return;
    }
    // Unpaired with no Wi-Fi — AP/setup portal mode. Show the SETUP
    // screen (not the OTP screen) so the user knows to configure Wi-Fi
    // first. Pairing will begin automatically once Wi-Fi connects
    // (see onWifiConnected).
    LOG_W(LOG_TAG_MAIN, "Boot: No Wi-Fi — showing SETUP screen (AP mode). "
      "Connect to hotspot '%s%s' to configure Wi-Fi.",
      WIFI_AP_SSID_PREFIX, PairingManager::getDeviceId().c_str());
    DisplayManager::showSetup(
      String(WIFI_AP_SSID_PREFIX) + PairingManager::getDeviceId(),
      WiFiManager::getSetupApIP()
    );
    return;
  }

  // TEMPORARY DIAGNOSTIC (remove once OTP-on-boot is confirmed fixed):
  // one-line snapshot of every input to the OTP decision so a misdecision can
  // be traced from a single log line. No secrets — token presence only.
  LOG_I(LOG_TAG_PAIR, "Device ID: %s | Stored pairing state: %s | Credential present: %s | Wi-Fi: %s",
    PairingManager::getDeviceId().c_str(),
    PairingManager::isPaired() ? "PAIRED" : "UNPAIRED",
    WebApiClient::isPaired() ? "YES" : "NO",
    WiFiManager::isConnected() ? "UP" : "DOWN");

  // Fast path: NVS already says paired — the token is already in NVS too
  // (loaded by WebApiClient::begin). Trust it and go straight to idle; the
  // backend will confirm via the heartbeat, and a 401 there re-resolves the
  // pairing state. NO OTP ever in this path.
  if (PairingManager::isPaired()) {
    LOG_I(LOG_TAG_OTP, "Decision: SKIP (NVS paired)");
    LOG_I(LOG_TAG_MAIN, "Device paired (NVS) — entering idle mode");
    recoverPairedDevice(false);
    return;
  }

  // NVS says unpaired — ask the backend BEFORE any OTP work. Covers restart
  // after dashboard-side unpair/pair changes and reflashed devices.
  bool backendPaired = false;
  s_backendSaysPaired = false;
  if (WebApiClient::probePairingState(PairingManager::getDeviceId(), backendPaired) &&
      backendPaired) {
    // Dashboard shows this device as paired (restart / reflash / lost NVS).
    // Recover silently — NO OTP generation, display, or announcement.
    LOG_I(LOG_TAG_OTP, "Decision: SKIP (backend says PAIRED) — silent recovery");
    recoverPairedDevice(true);
    if (PairingManager::isPaired()) return;
    // Token restore failed (transient) — the pairing poller re-registers
    // with claimIfPaired=true within seconds and completes silently. Still
    // no OTP: the backend said this device is paired.
    s_backendSaysPaired = true;
    LOG_W(LOG_TAG_MAIN, "Token restore pending — pairing poller will retry");
    return;
  }

  // Backend confirmed unpaired (or probe failed) — only NOW generate,
  // display, and announce the OTP.
  LOG_I(LOG_TAG_OTP, "Decision: GENERATE (backend=UNPAIRED or probe failed)");
  LOG_I(LOG_TAG_MAIN, "Device not paired — entering pairing mode");
  startPairingAndShowOTP();
  // The voice prompt announces the connection and reads out the OTP digits
  // one by one so the parent can pair without reading the screen. Digits
  // are captured at queue time so the spoken code matches the screen.
  AudioManager::playVoicePrompt(VoicePrompt::CONNECTED, PairingManager::getCurrentOTP());
  registerForPairingAndClaimIfReady();
}

// ─── Pairing claim poller ────────────────────────────────────────────────────
// While unpaired, periodically ask the backend whether the parent has paired
// via the dashboard. If so, claim the device token and transition to idle.
static void pollPairingClaim() {
  static unsigned long lastClaimAttempt = 0;
  static unsigned long lastReRegister = 0;
  unsigned long now = millis();

  // The backend already said this device is paired — keep retrying the
  // silent token recovery and NEVER generate a new OTP for it. If the
  // dashboard really did unpair the device in the meantime (recovery keeps
  // failing), give up after ~1 minute and fall back to the normal pairing
  // flow so the device doesn't hang in limbo forever.
  if (s_backendSaysPaired) {
    static uint8_t recoveryRetries = 0;
    if (now - lastClaimAttempt < 5000UL) return;
    lastClaimAttempt = now;
    if (recoveryRetries >= 12) {
      LOG_W(LOG_TAG_MAIN, "Paired-token recovery exhausted — falling back to pairing mode");
      s_backendSaysPaired = false;
      recoveryRetries = 0;
    } else {
      recoveryRetries++;
      LOG_D(LOG_TAG_MAIN, "Poll: retrying silent paired-token recovery");
      registerForPairingAndClaimIfReady();
      return;
    }
  }

  if (!PairingManager::isOTPValid()) {
    LOG_I(LOG_TAG_MAIN, "OTP expired/invalid — regenerating and re-displaying");
    startPairingAndShowOTP();
    lastReRegister = 0;
  }

  // Re-register often enough that the backend never expires the displayed OTP.
  if (lastReRegister == 0 || now - lastReRegister > 240000UL) {
    lastReRegister = now;
    LOG_I(LOG_TAG_MAIN, "Poll: re-registering OTP with backend (deviceId=%s)",
      PairingManager::getDeviceId().c_str());
    if (registerForPairingAndClaimIfReady()) return;
  }

  // Poll for claim every 5 seconds.
  if (now - lastClaimAttempt < 5000UL) return;
  lastClaimAttempt = now;

  LOG_I(LOG_TAG_MAIN, "Poll: checking claim (deviceId=%s, otpLen=%d)",
    PairingManager::getDeviceId().c_str(),
    PairingManager::getCurrentOTP().length());

  if (registerForPairingAndClaimIfReady()) return;

  String token;
  if (WebApiClient::claimToken(
        PairingManager::getDeviceId(),
        PairingManager::getCurrentOTP(),
        token)) {
    LOG_I(LOG_TAG_MAIN, "Pairing claimed! Storing device token (len=%d).",
      token.length());
    // See the note in registerForPairingAndClaimIfReady — cut the OTP
    // announcement the instant the code is claimed.
    AudioManager::cancelVoicePrompt();
    WebApiClient::setDeviceToken(token);
    PairingManager::completePairing(token);
  } else {
    LOG_D(LOG_TAG_MAIN, "Claim not ready (HTTP %d) — still waiting for dashboard pair",
      WebApiClient::getLastStatusCode());
  }
}

static bool registerForPairingAndClaimIfReady() {
  String token;
  bool registered = WebApiClient::registerDevice(
    PairingManager::getDeviceId(),
    PairingManager::getDeviceName(),
    PairingManager::getCurrentOTP(),
    FW_VERSION,
    &token
  );

  if (!registered) {
    LOG_W(LOG_TAG_MAIN, "Register failed (HTTP %d) — backend unreachable or rejected",
      WebApiClient::getLastStatusCode());
    return false;
  }

  if (token.length() > 0) {
    LOG_I(LOG_TAG_MAIN, "Pairing completed during device registration (token len=%d).",
      token.length());
    // Stop the OTP announcement immediately — the code has been claimed and
    // repeating it aloud after pairing would be confusing (and would announce
    // an already-consumed code).
    AudioManager::cancelVoicePrompt();
    WebApiClient::setDeviceToken(token);
    PairingManager::completePairing(token);
    return true;
  }

  LOG_D(LOG_TAG_MAIN, "Registered OK but no token yet (waiting for dashboard pair)");
  return false;
}

// ─── Download progress callback ──────────────────────────────────────────────
// Invoked from inside WebApiClient::downloadMedia() (same main-loop task) so
// the download screen tracks real bytes on the wire instead of sitting at 0%
// until the file finishes. Throttled to ~5 fps to keep the slow SPI display
// bus from starving the transfer. The context anchors this file's progress
// into the overall batch percentage; a zero total renders indeterminate.
static void onDownloadProgress(size_t written, size_t total,
                               const DownloadProgressContext *ctx) {
  static unsigned long lastDraw = 0;
  unsigned long now = millis();
  if (now - lastDraw < 200) return;
  lastDraw = now;

  if (total > 0 && ctx != nullptr && ctx->spanPercent > 0) {
    int pct = ctx->basePercent +
              (int)(((uint64_t)written * (uint64_t)ctx->spanPercent) / total);
    // Never overshoot this file's slice (e.g. server sent more bytes than
    // Content-Length) — that would cause a visible backward jump at the
    // next file boundary.
    int maxPct = ctx->basePercent + ctx->spanPercent;
    if (pct > maxPct) pct = maxPct;
    DisplayManager::updateDownloadProgress(pct);
  } else {
    // Total file size unknown — show the sweeping indeterminate indicator.
    DisplayManager::updateDownloadProgress(-1);
  }
}

// ─── Heartbeat sender ─────────────────────────────────────────────────────────
// Sends a heartbeat to the backend every HEARTBEAT_INTERVAL_MS (60 s) when
// paired and connected. Includes the SD-card media index so the dashboard can
// display what files are on the device.
static void sendHeartbeat() {
  static unsigned long lastHeartbeat = 0;
  static unsigned long lastAiConfigFetch = 0;
  static unsigned long lastFailedHeartbeat = 0;
  // Transport-failure streak drives the retry backoff. The old fixed 5 s retry
  // opened a fresh TLS connection every 5 s; every attempt needs ~35 KB of
  // contiguous internal RAM and blocks this loop for up to ~10 s, which keeps
  // the heap fragmented and the dashboard offline. Retry once quickly (a
  // transient collision with a TTS turn), then back off to the normal beat.
  static uint8_t s_transportFailStreak = 0;
  static const unsigned long kRetryMs[] = {
    5000UL, 10000UL, 20000UL, 40000UL, HEARTBEAT_INTERVAL_MS
  };
  unsigned long now = millis();
  bool retrying = s_dashboardWasOnline == false && lastHeartbeat > 0;
  unsigned long interval = HEARTBEAT_INTERVAL_MS;
  if (retrying) {
    interval = kRetryMs[s_transportFailStreak >= 5 ? 4 : s_transportFailStreak];
  }

  // Quiet-hours: while a Groq conversation turn is speaking, an HTTPS
  // heartbeat (mDNS resolve + TLS handshake) would share the radio with
  // the TTS stream and produce audible cuts. The heartbeat fires right
  // after the turn ends; the retry logic below is otherwise untouched.
  if (ConversationManager::isActive()) return;

  if (!s_heartbeatRequested && now - lastHeartbeat < interval) return;
  if (s_heartbeatRequested && now - lastFailedHeartbeat < 1000UL) return;
  s_heartbeatRequested = false;
  lastHeartbeat = now;

  // Fetch configuration only after the heartbeat proves that the backend is
  // reachable. This avoids spending the first recovery attempt on a second
  // failing request and keeps heartbeat recovery responsive.

  HeartbeatPayload payload;
  payload.rssi           = WiFiManager::getRSSI();
  payload.heapFree       = ESP.getFreeHeap();
  payload.heapMin        = ESP.getMinFreeHeap();
  payload.uptimeSec      = millis() / 1000;
  payload.firmware       = FW_VERSION;
  payload.sdCardType     = SDManager::getCardType();
  payload.sdUsedPercent  = SDManager::getUsedPercent();
  payload.sdMounted      = SDManager::isMounted();
  payload.nowPlaying     = AudioManager::getCurrentFile();

  // Two-way settings sync: if a voice command changed volume/brightness since
  // the last beat, report it so the backend persists it before echoing
  // settings back. consumeLocalSettingsSync() clears the one-shot dirty flags.
  bool volumeChanged = false, brightnessChanged = false;
  int localVolume = 0, localBrightness = 0;
  SettingsManager::consumeLocalSettingsSync(volumeChanged, localVolume,
                                            brightnessChanged, localBrightness);
  payload.volumeChanged     = volumeChanged;
  payload.volume            = localVolume;
  payload.brightnessChanged = brightnessChanged;
  payload.brightness        = localBrightness;

  // Include the full SD-card media index so the dashboard can list files.
  if (SDManager::isMounted()) {
    payload.mediaIndex = &SDManager::getMediaIndex();
  } else {
    payload.mediaIndex = nullptr;
  }

  bool rescanRequested = false;
  std::vector<DownloadItem> downloads;
  std::vector<DeleteItem> deletes;
  std::vector<RenameItem> renames;
  std::vector<ScheduleItem> schedules;
  time_t serverTime = 0;
  String settingsJson;
  if (WebApiClient::sendHeartbeat(payload, &rescanRequested, &downloads,
                                  &deletes, &renames, &schedules, &serverTime,
                                  &settingsJson)) {
    LOG_D(LOG_TAG_MAIN, "Heartbeat sent OK");
    s_transportFailStreak = 0;
    DisplayManager::setDashboardStatus(true);
    if (!s_dashboardWasOnline) {
      s_dashboardWasOnline = true;
      // Restore the normal UI immediately. The cue is queued independently and
      // the audio task waits for STOPPED, so recovery never interrupts media.
      if (AudioManager::getState() == PlaybackState::STOPPED) {
        DisplayManager::returnToIdle();
      }
      AudioManager::playConnectionChime();
      // Absorb GPIO transients around the connection cue, then resume normal
      // active-LOW edge detection after the bounded settling interval.
      SpeechManager::enableBootButton();
    }

    if (lastAiConfigFetch == 0 || now - lastAiConfigFetch > 300000UL) {
      lastAiConfigFetch = now;
      WebApiClient::fetchAiConfig();
    }

    // If NTP hasn't synced (e.g., no internet on the LAN), set the system
    // clock from the backend's serverTime so the scheduler can fire. This is
    // the critical fallback — without a valid clock, SchedulerManager::tick()
    // silently returns and no schedule ever triggers.
    if (serverTime > 0 && !TimeUtils::isSynced()) {
      LOG_I(LOG_TAG_MAIN, "NTP not synced — setting clock from server time");
      TimeUtils::setTime(serverTime);
    }

    // Apply the backend's current settings (volume, brightness, language,
    // timezone, playback mode, ...). This is the reliable delivery channel
    // for dashboard settings — it covers MQTT outages and the offline →
    // reconnect case. Unchanged values are skipped inside applyFromJson.
    if (settingsJson.length() > 0) {
      SettingsManager::applyFromJson(settingsJson);
    }

    // Always sync the schedules from the backend into the local
    // SchedulerManager cache (even if empty, to clear stale entries).
    // SchedulerManager::tick() (called in loop) will fire any matching
    // schedule at the right time.
    SchedulerManager::syncSchedules(schedules);

    // If the backend returned pending downloads, fetch each file from the
    // backend and write it to the SD card. After all downloads complete,
    // rescan the SD card and send a follow-up heartbeat with the updated
    // media index so the dashboard reflects the new files.
    bool downloadedAny = false;
    bool downloadFailedAny = false;
    if (!downloads.empty() && SDManager::isMounted()) {
      LOG_I(LOG_TAG_MAIN, "Backend reports %d pending download(s) — fetching...",
            (int)downloads.size());

      for (size_t i = 0; i < downloads.size(); i++) {
        const DownloadItem &d = downloads[i];

        // Anchor this file into the overall batch progress: the bar starts at
        // the aggregate percentage before this file and fills the file's span
        // as real bytes arrive (see onDownloadProgress). The span math matches
        // the previous before/after calls, so the last file still ends at 100%.
        DownloadProgressContext ctx;
        ctx.basePercent = (int)((i * 100UL) / downloads.size());
        ctx.spanPercent =
          (int)((((i + 1) * 100UL) / downloads.size()) - ctx.basePercent);
        if (ctx.spanPercent < 1) ctx.spanPercent = 1;

        DisplayManager::showDownloadProgress(d.name, ctx.basePercent);

        // Build the local SD path: /sdcard/<category>/<name>.<type>
        // The category folder is created on demand.
        String dir = "/sdcard/" + d.category;
        if (!SDManager::exists(dir)) {
          SDManager::mkdir(dir);
        }
        String localPath = dir + "/" + d.name + "." + d.type;

        LOG_I(LOG_TAG_MAIN, "  [%d/%d] Downloading '%s' (%s, %u bytes) -> %s",
              (int)(i + 1), (int)downloads.size(),
              d.name.c_str(), d.category.c_str(),
              (unsigned)d.sizeBytes, localPath.c_str());

        // A media download is user-relevant activity — wake the display
        // before the transfer begins.
        PowerManager::notifyActivity();

        // Pass the expected size (from the heartbeat download list) so
        // downloadMedia() can verify the written file matches. On mismatch
        // (0 bytes / partial), it deletes the corrupt file and returns false
        // so the backend re-queues the download on the next heartbeat. The
        // progress callback paints live byte-based progress while streaming.
        if (WebApiClient::downloadMedia(d.id, localPath, d.sizeBytes,
                                        onDownloadProgress, &ctx)) {
          LOG_I(LOG_TAG_MAIN, "  Download OK: %s", localPath.c_str());
          DisplayManager::showDownloadProgress(d.name,
            ctx.basePercent + ctx.spanPercent);
          downloadedAny = true;
        } else {
          downloadFailedAny = true;
          LOG_E(LOG_TAG_MAIN, "  Download FAILED: %s (HTTP %d)",
                localPath.c_str(), WebApiClient::getLastStatusCode());
        }
      }

      // The download screen must never linger after the batch — return to the
      // home screen automatically. If media is still playing underneath
      // (downloads can run over playback), restore the Now Playing view
      // instead so the screen matches the audio state.
      if (AudioManager::isRunning() || AudioManager::isPaused()) {
        DisplayManager::showNowPlaying(
          PlaybackManager::getCurrentName(), "", "single");
      } else {
        DisplayManager::returnToIdle();
      }
      if (downloadFailedAny) {
        DisplayManager::showToast("Some downloads failed");
      }
    } else if (!downloads.empty() && !SDManager::isMounted()) {
      LOG_W(LOG_TAG_MAIN, "Skipping %d download(s): SD card not mounted",
            (int)downloads.size());
    }

    // If the backend returned pending deletes, remove each file from the SD
    // card. The dashboard queues these via POST /devices/:id/media-delete.
    // After all deletes complete, rescan the SD card and send a follow-up
    // heartbeat with the updated media index so the dashboard reflects the
    // deletion.
    bool deletedAny = false;
    if (!deletes.empty() && SDManager::isMounted()) {
      LOG_I(LOG_TAG_MAIN, "Backend reports %d pending delete(s) — removing...",
            (int)deletes.size());

      for (size_t i = 0; i < deletes.size(); i++) {
        const DeleteItem &d = deletes[i];

        // The file path on the SD card: /sdcard/<category>/<name>.<ext>
        // We don't know the extension from the delete request, so scan the
        // category folder for a file whose name starts with "<name>.".
        String dir = "/sdcard/" + d.category;
        String targetPath = "";
        if (SDManager::exists(dir)) {
          File dirFile = SD_MMC.open(SDManager::normalizePath(dir));
          if (dirFile && dirFile.isDirectory()) {
            File entry = dirFile.openNextFile();
            while (entry) {
              if (!entry.isDirectory()) {
                String entryName = entry.name();
                // entry.name() may return the full path or just the filename;
                // extract the base name (without extension) for comparison.
                String baseName = entryName;
                int lastSlash = baseName.lastIndexOf('/');
                if (lastSlash >= 0) baseName = baseName.substring(lastSlash + 1);
                int lastDot = baseName.lastIndexOf('.');
                if (lastDot > 0) baseName = baseName.substring(0, lastDot);
                if (baseName.equalsIgnoreCase(d.name)) {
                  targetPath = dir + "/" + entryName.substring(lastSlash + 1);
                  entry.close();
                  break;
                }
              }
              entry.close();
              entry = dirFile.openNextFile();
            }
          }
          dirFile.close();
        }

        if (targetPath.length() > 0) {
          LOG_I(LOG_TAG_MAIN, "  [%d/%d] Deleting '%s' -> %s",
                (int)(i + 1), (int)deletes.size(),
                d.name.c_str(), targetPath.c_str());
          if (SD_MMC.remove(SDManager::normalizePath(targetPath))) {
            LOG_I(LOG_TAG_MAIN, "  Deleted OK: %s", targetPath.c_str());
            deletedAny = true;
          } else {
            LOG_E(LOG_TAG_MAIN, "  Delete FAILED: %s", targetPath.c_str());
          }
        } else {
          LOG_W(LOG_TAG_MAIN, "  [%d/%d] File not found: %s/%s",
                (int)(i + 1), (int)deletes.size(),
                d.category.c_str(), d.name.c_str());
        }
      }
    } else if (!deletes.empty() && !SDManager::isMounted()) {
      LOG_W(LOG_TAG_MAIN, "Skipping %d delete(s): SD card not mounted",
            (int)deletes.size());
    }

    // If the backend returned pending renames, rename each file on the SD
    // card. The dashboard queues these via POST /devices/:id/media-rename.
    // We find the file /sdcard/<category>/<oldName>.<ext> and rename it to
    // /sdcard/<category>/<newName>.<ext>, preserving the original extension.
    // After all renames complete, rescan the SD card and send a follow-up
    // heartbeat with the updated media index so the dashboard reflects the
    // new filenames.
    bool renamedAny = false;
    if (!renames.empty() && SDManager::isMounted()) {
      LOG_I(LOG_TAG_MAIN, "Backend reports %d pending rename(s) — applying...",
            (int)renames.size());

      for (size_t i = 0; i < renames.size(); i++) {
        const RenameItem &r = renames[i];

        // Files directly in /sdcard are reported with category "root" but live
        // in the root folder itself, not a /sdcard/root subfolder.
        // Category "ai_recordings" is special: AI recordings live in the
        // top-level /ai_recordings folder (written by AiRecordingManager),
        // NOT /sdcard/ai_recordings. The backend queues these renames when a
        // recording is registered in the Media Library under a new title —
        // resolving them into /sdcard/ai_recordings would never find the
        // file, leaving the orphan copy in place forever (it would be
        // re-renamed — and the library re-downloaded — every heartbeat).
        // Map that category to the real folder.
        String dir = "/sdcard";
        if (r.category.length() > 0 && r.category != "root") {
          if (r.category.equalsIgnoreCase("ai_recordings")) {
            dir = "/ai_recordings";
          } else {
            dir += "/" + r.category;
          }
        }
        String oldPath = "";
        String ext = "";

        // Defensive guard: never build a path from an empty new name.
        if (r.newName.length() == 0) {
          LOG_W(LOG_TAG_MAIN, "  Rename skipped: empty new name for '%s'",
                r.name.c_str());
          continue;
        }

        // Locate the file by base name within the category folder. We don't
        // know the extension from the rename request, so scan for a file
        // whose name starts with "<oldName>.".
        LOG_I(LOG_TAG_MAIN, "  [%d/%d] Rename '%s' (cat=%s) -> '%s': scanning %s",
              (int)(i + 1), (int)renames.size(),
              r.name.c_str(), r.category.c_str(), r.newName.c_str(),
              dir.c_str());
        if (SDManager::exists(dir)) {
          File dirFile = SD_MMC.open(SDManager::normalizePath(dir));
          if (dirFile && dirFile.isDirectory()) {
            File entry = dirFile.openNextFile();
            while (entry) {
              if (!entry.isDirectory()) {
                String entryName = entry.name();
                int lastSlash = entryName.lastIndexOf('/');
                String base = (lastSlash >= 0) ? entryName.substring(lastSlash + 1)
                                                : entryName;
                int lastDot = base.lastIndexOf('.');
                if (lastDot > 0) {
                  String baseName = base.substring(0, lastDot);
                  if (baseName.equalsIgnoreCase(r.name)) {
                    oldPath = dir + "/" + base;
                    ext = base.substring(lastDot);
                    entry.close();
                    break;
                  }
                }
              }
              entry.close();
              entry = dirFile.openNextFile();
            }
          }
          dirFile.close();
        }

        if (oldPath.length() > 0) {
          String newPath = dir + "/" + r.newName + ext;
          // Defensive duplicate check: never clobber an existing file.
          if (SDManager::exists(newPath)) {
            LOG_E(LOG_TAG_MAIN, "  Rename target already exists: %s", newPath.c_str());
            continue;
          }
          LOG_I(LOG_TAG_MAIN, "  [%d/%d] Renaming '%s' -> '%s'",
                (int)(i + 1), (int)renames.size(),
                oldPath.c_str(), newPath.c_str());
          if (SD_MMC.rename(SDManager::normalizePath(oldPath), SDManager::normalizePath(newPath))) {
            LOG_I(LOG_TAG_MAIN, "  Rename OK: %s", newPath.c_str());
            renamedAny = true;
          } else {
            LOG_E(LOG_TAG_MAIN, "  Rename FAILED: %s", oldPath.c_str());
          }
        } else {
          LOG_W(LOG_TAG_MAIN, "  [%d/%d] File not found: %s/%s",
                (int)(i + 1), (int)renames.size(),
                r.category.c_str(), r.name.c_str());
        }
      }
    } else if (!renames.empty() && !SDManager::isMounted()) {
      LOG_W(LOG_TAG_MAIN, "Skipping %d rename(s): SD card not mounted",
            (int)renames.size());
    }

    // Retry uploading any pending/failed AI recordings.
    // uploadNextPending() scans /ai_recordings/ for metadata files with
    // syncStatus == "pending" or "failed" and uploads one per heartbeat.
    if (SDManager::isMounted() && PairingManager::isPaired()) {
      static unsigned long lastAiUploadAttempt = 0;
      if (now - lastAiUploadAttempt > 10000UL) { // max once per 10s
        lastAiUploadAttempt = now;
        int pendingCount = AiRecordingManager::getPendingUploadCount();
        if (pendingCount > 0) {
          LOG_I(LOG_TAG_MAIN, "Retrying %d pending AI recording upload(s)...",
                pendingCount);
          AiRecordingManager::uploadNextPending();
        }
      }
    }

    // If the backend requested an SD rescan OR we downloaded/deleted/renamed
    // files, rescan the SD card and send an immediate follow-up heartbeat with
    // the updated media index so the dashboard reflects the current state.
    if (rescanRequested || downloadedAny || deletedAny || renamedAny) {
      if (rescanRequested) {
        LOG_I(LOG_TAG_MAIN, "Backend requested SD rescan — rescanning...");
      } else if (downloadedAny) {
        LOG_I(LOG_TAG_MAIN, "Downloads complete — rescanning SD card...");
      } else if (deletedAny) {
        LOG_I(LOG_TAG_MAIN, "Deletes complete — rescanning SD card...");
      } else {
        LOG_I(LOG_TAG_MAIN, "Renames complete — rescanning SD card...");
      }
      SDManager::rescan();

      // Rebuild payload with the fresh media index and send immediately.
      payload.mediaIndex = SDManager::isMounted()
        ? &SDManager::getMediaIndex()
        : nullptr;

      // Reset the throttle so the follow-up heartbeat sends right away.
      lastHeartbeat = 0;
      if (WebApiClient::sendHeartbeat(payload, nullptr)) {
        LOG_I(LOG_TAG_MAIN, "Post-rescan heartbeat sent (%u files)",
              (unsigned)SDManager::getMediaCount());
      }
    }
  } else if (WebApiClient::getLastStatusCode() == 401) {
    // Token rejected — could be a stale NVS token, or the dashboard unpaired
    // the device. Clear local state, then let the backend decide: if the
    // dashboard still shows this device paired, recover WITHOUT any OTP;
    // only a backend-confirmed unpaired device generates a new one.
    LOG_W(LOG_TAG_MAIN, "Device token rejected — re-resolving pairing state with backend");
    PairingManager::reset();
    enterPairedOrPairingMode();
  } else {
    if (s_transportFailStreak < 255) s_transportFailStreak++;
    // Include the layer that failed (HTTP status <= 0 = transport: the
    // request never reached the server) and the heap state, so a recurrence is
    // diagnosable from the serial log without a reflash.
    LOG_W(LOG_TAG_MAIN,
      "Heartbeat failed (HTTP %d, heapFree=%u, maxAlloc=%u, streak=%u)",
      WebApiClient::getLastStatusCode(), (unsigned)ESP.getFreeHeap(),
      (unsigned)ESP.getMaxAllocHeap(), (unsigned)s_transportFailStreak);
    lastFailedHeartbeat = now;
    s_dashboardWasOnline = false;
    DisplayManager::setDashboardStatus(false);
    if (!AudioManager::isRunning()) DisplayManager::showDashboardOffline();
  }
}
