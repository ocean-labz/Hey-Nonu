/**
 * SpeechManager.cpp — Microphone capture, BOOT-button push-to-talk, STT/TTS.
 * See: docs/FIRMWARE_DESIGN.md §4.7, docs/HARDWARE.md §2.2
 *
 * Provenance: the BOOT-button (GPIO 0) push-to-talk flow is adapted from an
 * external ESP32 voice-assistant reference implementation; see
 * THIRD_PARTY_NOTICES.md §3.
 *
 * INMP441 is 24-bit: read 32-bit frames, shift >>16 to get 16-bit PCM
 * (top 16 of 24 bits, matching reference I2S_DATA_BIT_WIDTH_16BIT),
 * subtract DC offset.
 *
 * Recording flow (matches reference exactly):
 *   1. User presses BOOT button (GPIO 0 → LOW) → startRecording()
 *   2. Audio captured continuously into PSRAM WAV buffer
 *   3. VAD tracks whether speech occurred (abs(pcm) > threshold for MIN_SPEECH_MS)
 *   4. Stop when: button pressed again, OR 2 s silence after speech, OR 5 s max,
 *      OR 7 s without any speech (no-speech timeout cancels without STT)
 *   5. If no speech detected → discard (prevents Whisper hallucinations)
 *   6. Otherwise → build WAV header, POST to /asr, publish VoiceIntent
 */
#include "SpeechManager.h"
#include "src/config/pins.h"
#include "src/utils/mdns_resolver.h"
#include "src/config/defaults.h"
#include "src/utils/logger.h"
#include "src/utils/string_utils.h"
#include "EventBus.h"
#include "ConfigManager.h"
#include "SettingsManager.h"
#include "AudioManager.h"
#include "DisplayManager.h"
#include "VoiceCommandManager.h"
#include "SDManager.h"
#include "PairingManager.h"
#include "WiFiManager.h"
#include "AiRecordingManager.h"
#include "ConversationManager.h"
#include "WebApiClient.h"

#include <driver/i2s.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <SD_MMC.h>
#include <memory>
#include "src/assets/gts_root_r4.h"

// ─── Static members ──────────────────────────────────────────────────────────
VoiceState SpeechManager::s_state = VoiceState::IDLE;
bool SpeechManager::s_i2sInitialized = false;
TaskHandle_t SpeechManager::s_taskHandle = nullptr;
uint8_t *SpeechManager::s_wavBuffer = nullptr;
size_t SpeechManager::s_wavLength = 0;
size_t SpeechManager::s_wavCapacity = 0;

bool SpeechManager::s_hasSpeech = false;
bool SpeechManager::s_hasNewResult = false;
float SpeechManager::s_vadNoiseFloor = 200.0f;
int SpeechManager::s_vadThreshold = VAD_AMPLITUDE_THRESHOLD;
uint8_t SpeechManager::s_recordingStopReason = 0;  // 0=unspecified/button, 1=silence, 2=safety, 3=buffer full
String SpeechManager::s_recognizedText = "";
unsigned long SpeechManager::s_recordingStartMs = 0;
unsigned long SpeechManager::s_lastSpeechMs = 0;
unsigned long SpeechManager::s_speechStartMs = 0;
bool SpeechManager::s_rawButtonPressed = false;
bool SpeechManager::s_wasButtonPressed = false;
volatile bool SpeechManager::s_buttonEnabled = false;
bool SpeechManager::s_listeningStartPending = false;
unsigned long SpeechManager::s_buttonChangedMs = 0;
volatile unsigned long SpeechManager::s_buttonEnabledMs = 0;
unsigned long SpeechManager::s_listeningCueMs = 0;
unsigned long SpeechManager::s_buttonPressTime = 0;
bool SpeechManager::s_longPressArmed = false;
bool SpeechManager::s_aiRecordingActive = false;
bool SpeechManager::s_pressConsumed = false;
volatile bool SpeechManager::s_followUpPending = false;
bool SpeechManager::s_followUpQueued = false;
bool SpeechManager::s_followUpListening = false;
int SpeechManager::s_followUpChainCount = 0;

const int SpeechManager::WAV_HEADER_SIZE;

bool SpeechManager::begin() {
  LOG_I(LOG_TAG_SPEECH, "Initializing SpeechManager...");

  if (!initI2S()) {
    LOG_E(LOG_TAG_SPEECH, "I²S mic init failed");
    return false;
  }

  // Sweep stale TTS scratch files left by an interrupted synthesis (reboot/
  // reflash mid-request strands a partial /sdcard/tts/<millis>.wav that would
  // otherwise accumulate forever — the timed scratch names are never reused).
  // Same pattern as ConversationManager's answer.wav boot sweep. Runs before
  // the mic task starts, so nothing can be mid-playback (I²S speaker path is
  // idle this early). /sdcard/tts is excluded from the media index, so these
  // deletions never touch user media.
  if (SDManager::isMounted()) {
    File ttsDir = SD_MMC.open(SDManager::normalizePath("/sdcard/tts"));
    if (ttsDir && ttsDir.isDirectory()) {
      File entry = ttsDir.openNextFile();
      int swept = 0;
      while (entry) {
        String name = entry.name();
        int slash = name.lastIndexOf('/');
        if (slash >= 0) name = name.substring(slash + 1);
        entry.close();
        String full = String("/sdcard/tts/") + name;
        if (SDManager::remove(full)) swept++;
        entry = ttsDir.openNextFile();
      }
      ttsDir.close();
      if (swept > 0) {
        LOG_I(LOG_TAG_SPEECH, "Swept %d stale TTS scratch file(s)", swept);
      }
    }
  }

  s_i2sInitialized = true;

  // Allocate WAV buffer in PSRAM.
  // Sized for the LONGER of all capture timeouts so a silent press can be
  // cancelled after VAD_NO_SPEECH_TIMEOUT_MS (7 s) — and a follow-up window
  // can wait out CONVERSATION_FOLLOWUP_WINDOW_MS (12 s) — without
  // overflowing. VAD_MAX_RECORD_MS (45 s) dominates the allocation either
  // way; the extra terms keep the buffer honest if those knobs move.
  unsigned long maxRecordMs =
    (VAD_NO_SPEECH_TIMEOUT_MS > VAD_MAX_RECORD_MS)
      ? (unsigned long)VAD_NO_SPEECH_TIMEOUT_MS
      : (unsigned long)VAD_MAX_RECORD_MS;
#if CONVERSATION_FOLLOWUP_ENABLED
  if ((unsigned long)CONVERSATION_FOLLOWUP_WINDOW_MS > maxRecordMs) {
    maxRecordMs = (unsigned long)CONVERSATION_FOLLOWUP_WINDOW_MS;
  }
#endif
  s_wavCapacity = (size_t)maxRecordMs * (MIC_SAMPLE_RATE / 1000) * sizeof(int16_t) + WAV_HEADER_SIZE;
  s_wavBuffer = (uint8_t *)ps_malloc(s_wavCapacity);

  if (!s_wavBuffer) {
    LOG_E(LOG_TAG_SPEECH, "PSRAM alloc failed (%u bytes)", (unsigned)s_wavCapacity);
    s_wavBuffer = (uint8_t *)malloc(s_wavCapacity);
    if (!s_wavBuffer) {
      LOG_E(LOG_TAG_SPEECH, "malloc also failed");
      return false;
    }
  }

  // Configure BOOT button as input with internal pull-up.
  // LOW = pressed (matches ESP32-S3 BOOT button behavior).
  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);

  // GPIO 0 is also the ESP32-S3 boot strapping pin. The settling guard is
  // started here, before the mic task runs, so the very first tick never
  // sees s_buttonEnabled == false and the edge latch is safe from the strapping
  // release transient. enableBootButton() is a one-shot after this.
  s_rawButtonPressed = digitalRead(BOOT_BUTTON_PIN) == LOW;
  s_wasButtonPressed = s_rawButtonPressed;
  s_buttonChangedMs = millis();
  s_buttonEnabledMs = s_buttonChangedMs;
  s_buttonEnabled = true;

  LOG_I(LOG_TAG_SPEECH, "SpeechManager ready (buffer=%u bytes in %s, BOOT=GPIO%d)",
    (unsigned)s_wavCapacity, ESP.getPsramSize() > 0 ? "PSRAM" : "RAM", BOOT_BUTTON_PIN);
  return true;
}

bool SpeechManager::initI2S() {
  i2s_config_t i2sConfig = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = MIC_SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = MIC_DMA_BUFFERS,
    .dma_buf_len = MIC_DMA_BUF_LEN,
    .use_apll = false,
    .tx_desc_auto_clear = false,
    .fixed_mclk = 0,
  };

  i2s_pin_config_t pinConfig = {
    .bck_io_num = MIC_SCK,
    .ws_io_num = MIC_WS,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = MIC_SD,
  };

  esp_err_t err = i2s_driver_install((i2s_port_t)I2S_MIC_PORT, &i2sConfig, 0, nullptr);
  if (err != ESP_OK) {
    LOG_E(LOG_TAG_SPEECH, "I²S driver install failed: %s", esp_err_to_name(err));
    return false;
  }

  err = i2s_set_pin((i2s_port_t)I2S_MIC_PORT, &pinConfig);
  if (err != ESP_OK) {
    LOG_E(LOG_TAG_SPEECH, "I²S set pin failed: %s", esp_err_to_name(err));
    return false;
  }

  // Flush the I²S DMA buffer on startup to clear any garbage data.
  // The reference implementation reads 2000 samples to drain startup noise.
  size_t bytesRead = 0;
  uint8_t flushBuf[1024];
  for (int i = 0; i < 64; i++) {
    i2s_read((i2s_port_t)I2S_MIC_PORT, flushBuf, sizeof(flushBuf), &bytesRead, 10);
  }

  LOG_I(LOG_TAG_SPEECH, "I²S mic initialized (port=%d, WS=%d, SCK=%d, SD=%d)",
    I2S_MIC_PORT, MIC_WS, MIC_SCK, MIC_SD);
  return true;
}

void SpeechManager::enableBootButton() {
  // One-shot: the guard is already armed in begin(). Calling this again
  // (e.g. from sendHeartbeat()) must NOT restart the settling timer,
  // otherwise a regularly-updating dashboard status perpetually resets
  // the 500 ms window and the button never becomes responsive.
  if (s_buttonEnabled) return;
  s_buttonEnabledMs = millis();
  s_buttonEnabled = true;
  LOG_I(LOG_TAG_SPEECH, "BOOT input settling guard started");
}

void SpeechManager::startTask() {
  xTaskCreatePinnedToCore(
    taskLoop,
    "mic_capture",
    TASK_MIC_STACK,
    nullptr,
    TASK_MIC_PRIORITY,
    &s_taskHandle,
    TASK_MIC_CORE
  );
  LOG_I(LOG_TAG_SPEECH, "Mic capture task started (stack=%d, core=%d)",
    TASK_MIC_STACK, TASK_MIC_CORE);
}

void SpeechManager::taskLoop(void *params) {
  // ─── BOOT button push-to-talk loop ──────────────────────────────────────────
  // Matches the reference implementation: the mic task polls the BOOT button and
  // drives the recording state machine.  No continuous VAD listening — the
  // device only records when the user intentionally presses the button.
  while (true) {
    tick();
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

void SpeechManager::tick() {
  // ── Poll BOOT button with stable-state debounce ────────────────────────────
  bool rawPressed = (digitalRead(BOOT_BUTTON_PIN) == LOW);
  unsigned long now = millis();
  if (rawPressed != s_rawButtonPressed) {
    s_rawButtonPressed = rawPressed;
    s_buttonChangedMs = now;
  }

  // During startup/connection settling, absorb the current level into the
  // proven edge latch. Afterward, a stable HIGH-to-LOW edge is a real press.
  bool buttonSettling = !s_buttonEnabled ||
    now - s_buttonEnabledMs < BUTTON_STARTUP_SETTLE_MS;
  if (buttonSettling) {
    s_wasButtonPressed = rawPressed;
  } else if (now - s_buttonChangedMs >= BUTTON_DEBOUNCE_MS) {
    if (rawPressed && !s_wasButtonPressed) {
      // ── Button just pressed ────────────────────────────────────────────
      s_wasButtonPressed = true;
      s_buttonPressTime = now;
      s_longPressArmed = false;
      LOG_I(LOG_TAG_SPEECH, "BOOT press detected (GPIO%d LOW)", BOOT_BUTTON_PIN);

      // ── AI reminder alert acknowledge ────────────────────────────────
      // While the reminder alert is active, ANY BOOT press dismisses it
      // immediately (stop the repeating buzz + restore the idle screen).
      // This must come before all other press handling so the alert never
      // swallows the press (the normal short-press listening flow is fully
      // restored on the next press).
      // BUG FIX: the press alone was consumed here, but its RELEASE still
      // fell through into the short-press branch and started a listening
      // session right after dismissing the reminder. Latch s_pressConsumed
      // so BOTH edges of this bind are swallowed below; the next physical
      // press behaves completely normally.
      if (AudioManager::isReminderAlertActive()) {
        LOG_I(LOG_TAG_SPEECH, "BOOT press — acknowledging AI reminder alert (held %lu ms)",
              (unsigned long)(now - s_buttonPressTime));
        AudioManager::stopReminderAlert();
        AudioManager::stop();  // stops any alert pass currently sounding
        DisplayManager::returnToIdle();
        s_pressConsumed = true;
        // EventTopic::ButtonPressed is still published below, so
        // PowerManager wake/activity handling stays consistent.
      }

      // ── Conversation cancel (Slice 1) ──────────────────────────────
      // While the conversation FSM is THINKING/RESPONDING, a BOOT press
      // cancels the turn and returns to idle. Same priority position as the
      // reminder-alert acknowledge: the cancel must happen before the press
      // can start a new listening flow that the cancel would have to undo.
      // (Not active → no-op; the press continues into the normal short/long
      // press handling below, exactly as before.)
      if (ConversationManager::isActive()) {
        LOG_I(LOG_TAG_SPEECH, "BOOT press — cancelling conversation turn");
        ConversationManager::cancel();
        // The release must not start a new listening session.
        s_pressConsumed = true;
      }

      // Any BOOT press is user activity — PowerManager wakes the display.
      EventBus::publish(EventTopic::ButtonPressed);

      // If we're in LISTENING state (normal STT recording), a second press
      // stops the recording manually. This is the existing short-press behavior
      // and must remain unchanged.
      // A press while listening (or while the listening chime is still
      // playing) cancels the listen and returns home. Nothing is sent to STT.
      if (s_state == VoiceState::LISTENING || s_listeningStartPending) {
        LOG_I(LOG_TAG_SPEECH, "BOOT press — cancelling listening");
        cancelListening();
        s_pressConsumed = true;  // the release must not start listening again
      }
      // NOTE: We do NOT start recording here anymore. We wait to determine
      // whether this is a short press or long press:
      //   - Short press: action taken on RELEASE (below)
      //   - Long press: action taken when threshold is crossed (below)

    } else if (!rawPressed && s_wasButtonPressed) {
      // ── Button just released ───────────────────────────────────────────
      s_wasButtonPressed = false;
      unsigned long pressDuration = now - s_buttonPressTime;
      // Clear the consumed-press latch — set only by the reminder-dismiss
      // acknowledge for THIS press; the next press starts fresh.
      bool consumedThisPress = s_pressConsumed;
      s_pressConsumed = false;
      LOG_D(LOG_TAG_SPEECH, "BOOT release detected (GPIO%d HIGH, held %lu ms)",
            BOOT_BUTTON_PIN, pressDuration);

      // A deliberate button interaction refills the follow-up chain budget
      // (Slice 3): the human re-engaged, so a fresh run of bounded auto
      // re-listens is welcome on the next conversation turn.
      s_followUpChainCount = 0;

      if (s_aiRecordingActive) {
        // ── Release during AI Recording Mode → stop and save ──────────────
        LOG_I(LOG_TAG_SPEECH, "AI recording release — stopping");
        s_aiRecordingActive = false;
        AiRecordingManager::stopRecording();
        // AiRecordingManager::stopRecording() handles UI and state transitions.

      } else if (ConversationManager::isActive()) {
        // ── Release after conversation cancel ───────────────────────────
        // The press itself already cancelled the turn (above). Consume the
        // release so the short-press branch cannot immediately re-enter
        // listening and race the cancel's return-to-idle redraw.
        LOG_D(LOG_TAG_SPEECH, "Release during conversation — consumed by cancel");

      } else if (consumedThisPress) {
        // ── Release of a consumed press (reminder-alert dismiss) ────────
        // Do NOT enter listening: the press's only job was to dismiss the
        // reminder. Functional branches above kept their checks so a
        // reminder-dismiss during an active AI recording still stops and
        // saves it (data-preservation semantics unchanged).
        LOG_I(LOG_TAG_SPEECH, "Release consumed by reminder-dismiss — no listening");

      } else if (s_state == VoiceState::IDLE && !s_longPressArmed) {
        // ── Short press release → existing STT/listening behavior ─────────
        if (pressDuration < (unsigned long)AI_LONG_PRESS_THRESHOLD_MS) {
          LOG_I(LOG_TAG_SPEECH, "Short press confirmed (%lu ms) — starting listening", pressDuration);

          if (PairingManager::isPaired() && WiFiManager::isConnected()) {
            // (Req 2) A reminder alert that started between press and release
            // races the press handler (which only consumes presses while the
            // alert is already active). Dismiss it exactly like the press
            // path: stop the alert, restore idle, and consume the release.
            if (AudioManager::isReminderAlertActive()) {
              LOG_I(LOG_TAG_SPEECH, "BOOT release dismissed a starting reminder alert");
              AudioManager::stopReminderAlert();
              AudioManager::stop();
              DisplayManager::returnToIdle();
              return;
            }
            // (Req 2) Stopping media with BOOT must NOT fall through into
            // listening mode. The old behavior stopped the audio and then
            // started the listening chime + recording on the same press,
            // entering listening from the home screen. A short press during
            // ACTIVE playback now stops the audio, releases it (decoder,
            // I²S reinstall, GPIO restore all happen inside
            // AudioManager::stop()), returns to the home screen, and fully
            // consumes the press: a new conversation requires another BOOT
            // press.
            if (AudioManager::isRunning()) {
              LOG_I(LOG_TAG_SPEECH,
                    "BOOT pressed during playback — stopping audio, returning home");
              AudioManager::stop();
              s_followUpPending = false;  // never auto-listen behind stopped media
              s_followUpQueued = false;
              DisplayManager::returnToIdle();
              return;
            }
            if (AudioManager::isPaused()) {
              LOG_I(LOG_TAG_SPEECH,
                    "BOOT pressed while paused — stopping audio for listening");
              AudioManager::stop();
            }
            // Play the listening cue and start recording after a short delay.
            // This preserves the existing short-press flow exactly.
            DisplayManager::showButtonFeedback();
            AudioManager::cancelConnectionChime();
            AudioManager::cancelVoicePrompt();
            AudioManager::playListeningChime();
            s_listeningCueMs = now;
            s_listeningStartPending = true;
          } else {
            LOG_W(LOG_TAG_SPEECH,
                  "BOOT press ignored: voice service not ready (paired=%d, wifi=%d)",
                  PairingManager::isPaired(), WiFiManager::isConnected());
          }
        }
        // If pressDuration >= threshold but longPressArmed is false,
        // this shouldn't happen (threshold crossing arms it). Defensive skip.
      }
    }
  }

  // ── Long-press threshold check (while button is held) ──────────────────────
  // If the button is still pressed and we haven't armed the long-press yet,
  // check if the hold duration exceeds the threshold.
  if (s_wasButtonPressed && s_state == VoiceState::IDLE &&
      !s_longPressArmed && !s_aiRecordingActive && !s_listeningStartPending &&
      !s_pressConsumed &&
      !ConversationManager::isActive()) {
    unsigned long heldDuration = now - s_buttonPressTime;
    if (heldDuration >= (unsigned long)AI_LONG_PRESS_THRESHOLD_MS) {
      // ── Long press threshold crossed → enter AI Recording Mode ──────────
      s_longPressArmed = true;
      LOG_I(LOG_TAG_SPEECH, "Long press detected (%lu ms) — entering AI recording", heldDuration);

      if (PairingManager::isPaired() && WiFiManager::isConnected()) {
        // Stop any current playback
        if (AudioManager::isRunning() || AudioManager::isPaused()) {
          LOG_I(LOG_TAG_SPEECH, "Stopping playback for AI recording");
          AudioManager::stop();
        }
        AudioManager::cancelConnectionChime();
        AudioManager::cancelVoicePrompt();

        // Start AI recording
        if (AiRecordingManager::startRecording()) {
          s_aiRecordingActive = true;
        } else {
          LOG_E(LOG_TAG_SPEECH, "AI recording start failed");
          DisplayManager::showToast("Recording unavailable");
        }
      } else {
        LOG_W(LOG_TAG_SPEECH,
              "Long press ignored: not ready (paired=%d, wifi=%d)",
              PairingManager::isPaired(), WiFiManager::isConnected());
      }
    }
  }

  // Begin capture only after the short speaker cue has finished so the
  // microphone cannot mistake the acknowledgement tone for user speech.
  if (s_listeningStartPending &&
      now - s_listeningCueMs >= LISTENING_CUE_DELAY_MS) {
    s_listeningStartPending = false;
    if (PairingManager::isPaired() && WiFiManager::isConnected()) {
      startRecording();
    } else {
      LOG_W(LOG_TAG_SPEECH,
            "Listening start cancelled because network readiness was lost");
      DisplayManager::returnToIdle();
    }
    // The chime is over — the follow-up latch (if any) is now stale.
    s_followUpQueued = false;
  }

  // ── Follow-up listening window (Slice 3) ────────────────────────────────
  // Consumes the conversation manager's request once the device is fully
  // idle, then reuses the EXISTING listening-cue machinery (chime + delay +
  // startRecording), identical to the press flow. Skipped while anything
  // interesting is happening — the window is pure opportunity, never an
  // interruption. The chain budget bounds consecutive auto re-listens.
  if (s_followUpPending && s_state == VoiceState::IDLE && !s_listeningStartPending &&
      !s_aiRecordingActive && !s_longPressArmed && !s_wasButtonPressed &&
      !ConversationManager::isActive() && !AudioManager::isReminderAlertActive() &&
      // Slice 3 safety: never auto-open a follow-up window over ANY active
      // playback (a reminder/scheduled audio that started after the request).
      // The request is simply dropped — the owner's audio wins.
      !AudioManager::isRunning() && !AudioManager::isPaused() &&
      s_followUpChainCount < CONVERSATION_FOLLOWUP_MAX_TURNS &&
      PairingManager::isPaired() && WiFiManager::isConnected()) {
    s_followUpPending = false;
    s_followUpChainCount++;
    s_followUpQueued = true;
    LOG_I(LOG_TAG_SPEECH, "Follow-up window opening (chain %d/%d)",
          s_followUpChainCount, CONVERSATION_FOLLOWUP_MAX_TURNS);
    AudioManager::cancelConnectionChime();
    AudioManager::cancelVoicePrompt();
    AudioManager::playListeningChime();
    s_listeningCueMs = now;
    s_listeningStartPending = true;
  } else if (s_followUpPending &&
             s_followUpChainCount >= CONVERSATION_FOLLOWUP_MAX_TURNS) {
    // Budget exhausted: drop the request instead of holding it until some
    // future idle moment (which would surprise the child much later).
    s_followUpPending = false;
    LOG_D(LOG_TAG_SPEECH, "Follow-up request dropped — chain budget exhausted");
  }

  // ── Capture audio while recording (short-press STT) ────────────────────────
  if (s_state == VoiceState::LISTENING) {
    captureAudio();
    checkRecordingTimeout();
    checkSilence();
  }

  // ── Capture audio during AI Recording Mode (long-press) ─────────────────────
  // Reads I2S mic data and feeds it to AiRecordingManager instead of the STT
  // buffer. The recording duration is controlled by the physical button
  // (release = stop), with a safety timeout managed by AiRecordingManager.
  if (s_aiRecordingActive && AiRecordingManager::isRecording()) {
    static const size_t aiBlockSize = 1024;
    static int32_t aiI2sData[aiBlockSize];
    static int16_t aiPcmData[aiBlockSize];

    size_t bytesRead = 0;
    esp_err_t err = i2s_read((i2s_port_t)I2S_MIC_PORT, aiI2sData, sizeof(aiI2sData), &bytesRead, 0);

    if (err == ESP_OK && bytesRead > 0) {
      size_t samples = bytesRead / sizeof(int32_t);

      // DC removal (reuse same filter as captureAudio)
      static float aiDcOffset = 0.0f;
      for (size_t i = 0; i < samples; i++) {
        int32_t sample = aiI2sData[i] >> 16;  // 24-bit → 16-bit
        aiDcOffset = aiDcOffset * 0.99f + sample * 0.01f;
        int32_t removed = sample - (int32_t)aiDcOffset;
        if (removed > 32767) removed = 32767;
        if (removed < -32768) removed = -32768;
        aiPcmData[i] = (int16_t)removed;
      }

      // Feed to AI recording manager
      if (!AiRecordingManager::writeAudio(aiPcmData, samples)) {
        // Buffer full — auto-stop
        LOG_W(LOG_TAG_SPEECH, "AI recording buffer full — stopping");
        s_aiRecordingActive = false;
        AiRecordingManager::stopRecording();
      }
    }

    // Check safety limit (60 s max)
    if (AiRecordingManager::checkSafetyLimit()) {
      LOG_W(LOG_TAG_SPEECH, "AI recording safety limit — stopping");
      s_aiRecordingActive = false;
      AiRecordingManager::stopRecording();
    }
  }

  // ── Process STT result when ready ──────────────────────────────────────────
  if (s_hasNewResult) {
    s_hasNewResult = false;
    String text = s_recognizedText;
    s_recognizedText = "";

    if (text.length() > 0) {
      LOG_I(LOG_TAG_SPEECH, "STT result: '%s'", text.c_str());

#if CONVERSATION_FOLLOWUP_ENABLED
      // A real exchange just happened — refund the follow-up chain budget so
      // an engaged child can keep talking turn after turn. Budget only
      // consumes on windows that produced NO speech, which the expiry
      // goodbye already terminates. (Boot press releases reset it too; this
      // keeps auto-conversations alive purely on engagement.)
      if (s_followUpChainCount > 0) {
        s_followUpChainCount = 0;
        LOG_D(LOG_TAG_SPEECH, "Follow-up chain budget refunded (real exchange)");
      }
#endif

#if CONVERSATION_ENABLED
      // Voice exit: a standalone farewell/cancel ends this listening session
      // and returns home. Checked before parse() so "stop listening" is not
      // taken as the media STOP command. Nothing is published, so no AI turn
      // or media intent runs. Any turn still in flight is cancelled, and the
      // follow-up window is dropped so the device does not re-listen.
      // (Req 1) User farewell intent ("thank you, bye", "bye-bye",
      // "goodbye", "see you later", bare "thank you"): speak ONE short
      // natural goodbye through the normal conversation pipeline — a full
      // TTS turn the user hears completely (no fixed delay substitute) —
      // then the session is closed: history cleared, home screen, idle, and
      // NO new listening cycle (the goodbye turn never re-arms the follow-up
      // window; the user presses BOOT to talk again, per the interaction
      // design). The trigger is the user's own farewell word sequence only:
      // gratitude followed by another request ("thank you, can you explain
      // one more thing?") never matches, and words in the assistant's answer
      // are never inspected — this runs on the STT text of what the USER said.
      // Checked before isExitPhrase/parse so the whole utterance is not
      // taken for an instant silent cancel or a media command.
      if (VoiceCommandManager::isFarewellPhrase(text)) {
        LOG_I(LOG_TAG_SPEECH, "Farewell phrase — speaking goodbye, ending session");
        ConversationManager::requestGoodbye();
        s_followUpPending = false;
        s_followUpQueued = false;
        s_followUpListening = false;
        DisplayManager::returnToIdle();
        return;
      }
      if (VoiceCommandManager::isExitPhrase(text)) {
        LOG_I(LOG_TAG_SPEECH, "Voice exit phrase — ending conversation, returning home");
        // EndConversation(cancel + queued history clear): the voice-exit
        // phrase is an explicit end, so the next session starts fresh with
        // no stale context (Slice 3).
        ConversationManager::endConversation();
        s_followUpPending = false;
        s_followUpQueued = false;
        s_followUpListening = false;
        DisplayManager::returnToIdle();
        return;
      }
#endif
      // stopRecording() parked the display on "Thinking..." for the STT
      // round-trip. Playback/conversation intents repaint on their own as
      // their pipelines progress, but control intents (stop, pause, volume,
      // brightness) apply instantly and fire no follow-up screen change —
      // leaving the device stuck on "Thinking..." forever. Return to idle
      // BEFORE publishing so each handler's own screen choice (now-playing,
      // media-not-found, conversation phases) still overwrites this.
      // Exception: text that routes to a conversation turn keeps the thinking
      // face up. Going idle here would paint a flash of the home screen before
      // the turn repaints the thinking face.
#if CONVERSATION_ENABLED
      const bool routesToConversation =
          VoiceCommandManager::parse(text).intent == Intent::UNKNOWN;
#else
      const bool routesToConversation = false;
#endif
      if (!routesToConversation) {
        DisplayManager::returnToIdle();
      }
      // Publish voice intent — main.ino's onVoiceIntent parses it and
      // triggers media playback from the SD card.
      EventBus::publish(EventTopic::VoiceIntent, &text);
    } else {
      LOG_D(LOG_TAG_SPEECH, "STT returned empty (no speech or hallucination filtered)");
      // Empty/failed STT must never leave the device stuck on the "Thinking..."
      // screen. Return to the home/idle screen automatically so the next BOOT
      // press starts a fresh interaction immediately.
      DisplayManager::returnToIdle();
      DisplayManager::showToast("I didn't hear anything");
    }
  }
}

bool SpeechManager::startRecording() {
  if (s_state != VoiceState::IDLE) {
    LOG_D(LOG_TAG_SPEECH, "startRecording: not idle (state=%d)", (int)s_state);
    return false;
  }

  // Reset recording state
  s_wavLength = WAV_HEADER_SIZE;  // Reserve space for header
  s_hasSpeech = false;
  s_hasNewResult = false;
  s_recognizedText = "";
  s_recordingStartMs = millis();
  s_lastSpeechMs = 0;
  s_speechStartMs = 0;
  s_vadNoiseFloor = 200.0f;
  s_vadThreshold = SettingsManager::getWakeSensitivity();
  s_recordingStopReason = 0;

  // Write a placeholder WAV header (will be finalized with correct size on stop)
  writeWavHeader(s_wavBuffer, 0);

  s_state = VoiceState::LISTENING;
  // Slice 3: a recording started while a follow-up request is latched is a
  // FOLLOW-UP window — shorter no-speech timeout, silent expiry. The flag is
  // cleared here in all cases so a follow-up start that races a button press
  // can never mislabel a press-initiated recording.
  s_followUpListening = s_followUpQueued;
  s_followUpQueued = false;
  DisplayManager::showListening();
  if (s_followUpListening) {
    LOG_I(LOG_TAG_SPEECH, "Recording started (follow-up — speak within %d s)",
          CONVERSATION_FOLLOWUP_WINDOW_MS / 1000);
  } else {
    LOG_I(LOG_TAG_SPEECH, "Recording started (press BOOT again or speak then pause to stop)");
  }
  return true;
}

void SpeechManager::stopRecording() {
  if (s_state != VoiceState::LISTENING) {
    return;
  }

  s_state = VoiceState::PROCESSING;
  size_t recordedPcmBytes = (s_wavLength > WAV_HEADER_SIZE) ? (s_wavLength - WAV_HEADER_SIZE) : 0;
  const char *stopReason = s_recordingStopReason == 1 ? "VAD silence" :
                           s_recordingStopReason == 2 ? "safety cap" :
                           s_recordingStopReason == 3 ? "buffer full" : "button/no-speech";
  LOG_I(LOG_TAG_SPEECH, "Recording finalized (%s), captured %u PCM bytes, speech=%d, duration=%lu ms",
        stopReason, (unsigned)recordedPcmBytes, s_hasSpeech,
        (unsigned long)(millis() - s_recordingStartMs));

  // If no speech was detected, discard the recording.
  // This prevents Whisper from hallucinating on silence/noise.
  if (!s_hasSpeech || recordedPcmBytes == 0) {
    LOG_I(LOG_TAG_SPEECH, "No speech detected — discarding recording%s",
          s_followUpListening ? " (follow-up window closed)" : "");
    s_recognizedText = "";
    s_state = VoiceState::IDLE;
    // The timeout is handled by the mic task, so explicitly redraw the idle
    // screen; changing the voice state alone leaves a stale listening frame.
    // No s_hasNewResult is set here: the UI is restored in this branch and the
    // empty-result branch in tick() would otherwise show a duplicate toast.
    DisplayManager::returnToIdle();
    // Slice 3: a follow-up window that expires without speech closes QUIETLY
    // — the child simply stopped talking, and nagging every turn with the
    // "I didn't hear anything" toast would be annoying. The toast remains for
    // press-initiated recordings (where it answers "why didn't it work?").
    if (!s_followUpListening) {
      DisplayManager::showToast("I didn't hear anything");
    }
#if CONVERSATION_FOLLOWUP_ENABLED
    // Slice 3: this is the ONE genuine conversation-expiry site — the VAD
    // confirmed no speech onset within the follow-up window. Queue the
    // natural goodbye (latched; the conversation task speaks + clears
    // history + returns idle). STT failures and empty-recognitions do NOT
    // come through here — those are handled as recoverable errors below.
    if (s_followUpListening) {
      ConversationManager::onFollowUpWindowExpired();
    }
#endif
    s_followUpListening = false;
    return;
  }

  // Finalize the WAV header with the actual data size
  // Straight from listening to the thinking face (no intermediate text).
  ConversationManager::setUtteranceFinalizedMs(millis());
  DisplayManager::showConversationThinking();
  writeWavHeader(s_wavBuffer, recordedPcmBytes);

  // Send STT immediately after finalizing the complete WAV.
  unsigned long sttT0 = millis();
  LOG_I(LOG_TAG_SPEECH, "[timing] STT request start (recording finalized)");
  String text = recognizeSpeech(s_wavBuffer, s_wavLength);
  LOG_I(LOG_TAG_SPEECH, "[timing] speech-end→STT-text %lu ms (%u bytes)",
        millis() - sttT0, (unsigned)s_wavLength);
  s_recognizedText = text;
  s_hasNewResult = true;

  s_state = VoiceState::IDLE;
}

void SpeechManager::cancelListening() {
  // Drop a pending listening start (the chime has not finished yet).
  s_listeningStartPending = false;
  if (s_state != VoiceState::LISTENING) {
    return;
  }
  // Discard the capture: no STT, no conversation turn.
  LOG_I(LOG_TAG_SPEECH, "Recording cancelled by BOOT (%u PCM bytes dropped)",
        (unsigned)((s_wavLength > WAV_HEADER_SIZE) ? (s_wavLength - WAV_HEADER_SIZE) : 0));
  s_state = VoiceState::IDLE;
  s_hasSpeech = false;
  s_recognizedText = "";
  s_hasNewResult = false;
  s_followUpPending = false;
  s_followUpQueued = false;
  s_followUpListening = false;
  DisplayManager::returnToIdle();
}

bool SpeechManager::hasNewResult() {
  return s_hasNewResult;
}

String SpeechManager::getRecognizedText() {
  return s_recognizedText;
}

VoiceState SpeechManager::getState() {
  return s_state;
}

bool SpeechManager::isListening() {
  return s_state == VoiceState::LISTENING;
}

// ─── Follow-up listening (Slice 3) ──────────────────────────────────────────

void SpeechManager::requestFollowUpListening() {
  s_followUpPending = true;
  LOG_D(LOG_TAG_SPEECH, "Follow-up listening requested (chain=%d)", s_followUpChainCount);
}

bool SpeechManager::isFollowUpListening() {
  return s_followUpListening;
}

// ─── Audio capture with VAD ───────────────────────────────────────────────────

void SpeechManager::captureAudio() {
  // Static to avoid stack allocation — these arrays are 6 KB combined.
  // Keeping them static prevents the mic_capture task stack from overflowing
  // when stopRecording() → STT → EventBus → onVoiceIntent runs.
  static const size_t blockSize = 1024;
  static int32_t i2sData[blockSize];
  static int16_t pcmData[blockSize];

  size_t bytesRead = 0;
  esp_err_t err = i2s_read((i2s_port_t)I2S_MIC_PORT, i2sData, sizeof(i2sData), &bytesRead, portMAX_DELAY);

  if (err != ESP_OK || bytesRead == 0) {
    return;
  }

  size_t samples = bytesRead / sizeof(int32_t);

  // DC removal state (static to persist across calls)
  static float dcOffset = 0.0f;
  unsigned long now = millis();
  unsigned long blockAbsSum = 0;
  bool blockHasCandidates = false;

  for (size_t i = 0; i < samples; i++) {
    // INMP441: 24-bit data in 32-bit I2S frame (bits 31-8, MSB-first).
    // Shift right by 16 to extract top 16 bits of 24-bit audio → 16-bit PCM.
    // This matches the reference's I2S_DATA_BIT_WIDTH_16BIT behavior, where
    // the ESP-IDF I2S driver shifts the 32-bit slot right by (32-16)=16 bits
    // to produce 16-bit data in the lower 16 bits of the returned int32_t.
    //
    // PREVIOUS BUG: >>8 gave 24-bit values (±8388607) which were then CLAMPED
    // to ±32767 in scaleSample(), turning all speech into square waves and
    // destroying recognition accuracy.
    int32_t sample = i2sData[i] >> 16;

    // DC removal: exponential moving average (tracks mic DC bias)
    dcOffset = dcOffset * 0.99f + sample * 0.01f;
    int32_t removed = sample - (int32_t)dcOffset;

    // Clamp to 16-bit range (rarely needed after >>16)
    if (removed > 32767) removed = 32767;
    if (removed < -32768) removed = -32768;

    pcmData[i] = (int16_t)removed;

    // Per-sample gate remains the speech detector; a block-average envelope
    // adapts the gate to the room while speech is not yet confirmed.
    int absVal = abs((int)pcmData[i]);
    blockAbsSum += (unsigned long)absVal;
    if (absVal > s_vadThreshold) {
      blockHasCandidates = true;
      if (!s_hasSpeech) {
        if (s_speechStartMs == 0) {
          s_speechStartMs = now;
        } else if (now - s_speechStartMs >= VAD_MIN_SPEECH_MS) {
          s_hasSpeech = true;
          LOG_I(LOG_TAG_SPEECH, "Speech detected (amp=%d, threshold=%d, noise-floor=%.0f)",
                absVal, s_vadThreshold, s_vadNoiseFloor);
        }
      }
      s_lastSpeechMs = now;
    }
  }

  // Learn only before speech confirmation so the speaker's own voice cannot
  // raise the threshold. Any quiet block cancels an unconfirmed onset burst.
  if (!s_hasSpeech && samples > 0) {
    // Adapt while speech has not yet been confirmed: this lets a steady
    // noise floor raise the gate, while the minimum-speech interval is
    // still required before the recording is accepted as speech.
    float blockAverage = (float)blockAbsSum / (float)samples;
    s_vadNoiseFloor += 0.06f * (blockAverage - s_vadNoiseFloor);
    int adaptiveThreshold = (int)(s_vadNoiseFloor * 2.5f) + 50;
    int configuredThreshold = SettingsManager::getWakeSensitivity();
    s_vadThreshold = (adaptiveThreshold > configuredThreshold)
                       ? adaptiveThreshold : configuredThreshold;
    if (!blockHasCandidates && s_speechStartMs != 0) {
      s_speechStartMs = 0;  // discard a burst not sustained to confirmation
    }
  }

  // Write PCM samples to buffer from session start (pre-roll) through the VAD tail.
  size_t bytesToWrite = samples * sizeof(int16_t);
  if (s_wavLength + bytesToWrite > s_wavCapacity) {
    LOG_W(LOG_TAG_SPEECH, "Recording buffer full — stopping at safety limit");
    s_recordingStopReason = 3;
    stopRecording();
    return;
  }

  memcpy(s_wavBuffer + s_wavLength, pcmData, bytesToWrite);
  s_wavLength += bytesToWrite;
}

void SpeechManager::checkRecordingTimeout() {
  if (s_state != VoiceState::LISTENING) return;

  unsigned long elapsed = millis() - s_recordingStartMs;

  // No speech yet: wait up to VAD_NO_SPEECH_TIMEOUT_MS for the user to begin
  // speaking, then cancel WITHOUT sending an STT request. stopRecording()'s
  // discard path restores the idle screen and shows a friendly toast.
  if (!s_hasSpeech) {
    // Slice 3: a follow-up window is bounded by the SHORTER follow-up timeout
    // instead of the 7 s no-speech wait (the child just finished hearing an
    // answer — 6 s is plenty to start talking, and the window must end).
    const unsigned long noSpeechLimit = s_followUpListening
      ? (unsigned long)CONVERSATION_FOLLOWUP_WINDOW_MS
      : (unsigned long)VAD_NO_SPEECH_TIMEOUT_MS;
    if (elapsed >= noSpeechLimit) {
      LOG_I(LOG_TAG_SPEECH, "No speech within %lu ms — cancelling recording",
            noSpeechLimit);
      stopRecording();
    }
    return;
  }

  // Speech detected — enforce the hard cap on total recording length.
  // Measure from when speech began (s_speechStartMs), not from recording
  // start: a user who starts speaking late within the 7 s no-speech window
  // still gets a full capture instead of being cut off immediately.
  if (s_speechStartMs != 0) {
    if (millis() - s_speechStartMs > (unsigned long)VAD_MAX_RECORD_MS) {
      LOG_I(LOG_TAG_SPEECH, "Maximum utterance safety time reached (%d ms after speech)",
            VAD_MAX_RECORD_MS);
      s_recordingStopReason = 2;
      stopRecording();
    }
  } else if (elapsed > (unsigned long)VAD_MAX_RECORD_MS) {
    // Defensive: no speech marker but speech flag set — fall back to the
    // recording-start cap so the mic can never record indefinitely.
    LOG_I(LOG_TAG_SPEECH, "Maximum recording safety time reached (%d ms)",
          VAD_MAX_RECORD_MS);
    s_recordingStopReason = 2;
    stopRecording();
  }
}

void SpeechManager::checkSilence() {
  if (s_state != VoiceState::LISTENING) return;
  if (!s_hasSpeech || s_lastSpeechMs == 0) return;

  if (millis() - s_lastSpeechMs >= (unsigned long)VAD_SILENCE_TIMEOUT_MS) {
    LOG_I(LOG_TAG_SPEECH, "End of speech: %lu ms below VAD threshold — finalizing",
          millis() - s_lastSpeechMs);
    s_recordingStopReason = 1;
    stopRecording();
  }
}

void SpeechManager::writeWavHeader(uint8_t *header, size_t pcmBytes) {
  // Standard WAV header for 16-bit mono PCM
  uint32_t byteRate = MIC_SAMPLE_RATE * 1 * 16 / 8;  // mono, 16-bit
  uint16_t blockAlign = 1 * 16 / 8;                  // mono, 16-bit
  uint32_t chunkSize = 36 + pcmBytes;

  memcpy(header, "RIFF", 4);
  // Little-endian 32-bit
  header[4] = chunkSize & 0xFF;
  header[5] = (chunkSize >> 8) & 0xFF;
  header[6] = (chunkSize >> 16) & 0xFF;
  header[7] = (chunkSize >> 24) & 0xFF;
  memcpy(header + 8, "WAVE", 4);
  memcpy(header + 12, "fmt ", 4);
  uint32_t fmtSize = 16;
  header[16] = fmtSize & 0xFF;
  header[17] = (fmtSize >> 8) & 0xFF;
  header[18] = (fmtSize >> 16) & 0xFF;
  header[19] = (fmtSize >> 24) & 0xFF;
  uint16_t audioFormat = 1;  // PCM
  header[20] = audioFormat & 0xFF;
  header[21] = (audioFormat >> 8) & 0xFF;
  uint16_t numChannels = 1;  // Mono
  header[22] = numChannels & 0xFF;
  header[23] = (numChannels >> 8) & 0xFF;
  uint32_t sampleRate = MIC_SAMPLE_RATE;
  header[24] = sampleRate & 0xFF;
  header[25] = (sampleRate >> 8) & 0xFF;
  header[26] = (sampleRate >> 16) & 0xFF;
  header[27] = (sampleRate >> 24) & 0xFF;
  header[28] = byteRate & 0xFF;
  header[29] = (byteRate >> 8) & 0xFF;
  header[30] = (byteRate >> 16) & 0xFF;
  header[31] = (byteRate >> 24) & 0xFF;
  header[32] = blockAlign & 0xFF;
  header[33] = (blockAlign >> 8) & 0xFF;
  uint16_t bitsPerSample = 16;
  header[34] = bitsPerSample & 0xFF;
  header[35] = (bitsPerSample >> 8) & 0xFF;
  memcpy(header + 36, "data", 4);
  header[40] = pcmBytes & 0xFF;
  header[41] = (pcmBytes >> 8) & 0xFF;
  header[42] = (pcmBytes >> 16) & 0xFF;
  header[43] = (pcmBytes >> 24) & 0xFF;
}

// ─── STT (Speech-to-Text) ────────────────────────────────────────────────────

// ─── Direct-to-OpenAI STT fallback ───────────────────────────────────────────
// The short-press flow was built against the LAN AI-bridge (POST /asr), which
// is not deployed alongside the production backend (heynonu.com) — the device
// therefore had no working STT in the field. The device already receives the
// parent's OpenAI key via /device/ai-config (the same key the backend's own
// stt-processor.ts uses), so the fallback calls the OpenAI audio APIs
// directly, as a two-step ladder:
//
//   1) POST /v1/audio/translations  (model=whisper-1)
//      Output is ALWAYS English (Latin script), whatever language is spoken
//      and whatever accent — immune to the wrong-script auto-detection that
//      made gpt-transcribe return Devanagari for accented English. The old
//      LAN bridge produced English transcripts too, so downstream intent
//      parsing and media matching behave exactly as they did locally.
//   2) POST /v1/audio/transcriptions (model=gpt-transcribe, language=<lang>)
//      Secondary attempt, mirroring the deployed backend's stt-processor.ts.
//      May return higher-fidelity English when it cooperates.
//
// Both paths are guarded: a transcript with no ASCII letters is discarded,
// since the intent grammar and every media filename are Latin-script.
// TLS is validated against the pinned GTS Root R4 (Google Trust Services),
// the root that signs api.openai.com — verified against the live chain with
// openssl (the pinned ISRG Root X1 only covers heynonu.com, not OpenAI).

// True when `s` contains at least one ASCII letter. Media filenames and the
// intent grammar are all Latin-script, so a transcript with no ASCII letters
// (e.g. Devanagari from a mis-detected language) can never match anything.
static bool hasAsciiLetters(const String &s) {
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) return true;
  }
  return false;
}

// Extract a top-level string field from a JSON object response without a full
// JSON parser (mirrors the "text" extraction in recognizeSpeech below).
static String extractJsonTextField(const String &json, const char *key) {
  String needle = String("\"") + key + "\"";
  int textIdx = json.indexOf(needle);
  if (textIdx < 0) return "";
  int colonIdx = json.indexOf(':', textIdx);
  if (colonIdx < 0) return "";
  int quoteStart = json.indexOf('"', colonIdx + 1);
  int quoteEnd = json.indexOf('"', quoteStart + 1);
  if (quoteStart < 0 || quoteEnd < 0) return "";
  return json.substring(quoteStart + 1, quoteEnd);
}

// One OpenAI audio API call. Returns the transcript (already guarded for
// Latin script) or "" on any failure; outCode receives the HTTP status
// (0 = request never completed) so the caller can log which step failed.
//   endpointPath: "/v1/audio/translations" or "/v1/audio/transcriptions"
//   model:        "whisper-1" or "gpt-transcribe"
//   withLanguage: include the `language` form field (transcriptions only;
//                 translations always outputs English and takes no language).
static String openAiAudioPost(const char *endpointPath, const char *model,
                              bool withLanguage,
                              const uint8_t *wavData, size_t wavLen,
                              int &outCode) {
  outCode = 0;
  String apiKey = ConfigManager::getString(ConfigManager::KEY_AI_API_KEY, "");
  if (apiKey.length() == 0) {
    LOG_W(LOG_TAG_SPEECH, "STT fallback: no AI API key configured — skipping");
    return "";
  }

  // Build the multipart body in memory (WAV 160 KB max here → PSRAM fine).
  String boundary = "----AIBoundary" + String(millis());
  String head;
  head += "--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"model\"\r\n\r\n";
  head += String(model) + "\r\n";
  if (withLanguage) {
    head += "--" + boundary + "\r\n";
    head += "Content-Disposition: form-data; name=\"language\"\r\n\r\n";
    // Device language (ISO-639-1, e.g. "en"). Only pass 2-letter codes;
    // anything else falls back to "en" (intent grammar is Latin-script).
    String lang = SettingsManager::getLanguage();
    if (lang.length() == 2 && hasAsciiLetters(lang)) {
      lang.toLowerCase();
      head += lang + "\r\n";
    } else {
      head += "en\r\n";
    }
  }
  head += "--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"file\"; filename=\"recording.wav\"\r\n";
  head += "Content-Type: audio/wav\r\n\r\n";
  String tail = "\r\n--" + boundary + "--\r\n";

  size_t totalLen = head.length() + wavLen + tail.length();
  uint8_t *body = (uint8_t *)ps_malloc(totalLen);
  if (!body) body = (uint8_t *)malloc(totalLen);
  if (!body) {
    LOG_E(LOG_TAG_SPEECH, "STT fallback: cannot alloc %u bytes", (unsigned)totalLen);
    return "";
  }
  memcpy(body, head.c_str(), head.length());
  memcpy(body + head.length(), wavData, wavLen);
  memcpy(body + head.length() + wavLen, tail.c_str(), tail.length());

  std::unique_ptr<WiFiClientSecure> tls(new WiFiClientSecure());
  // Certificate validation stays ON — pinned to the Google Trust Services
  // root that actually signs api.openai.com (NOT setInsecure()).
  tls->setCACert(GTS_ROOT_R4_PEM);
  tls->setHandshakeTimeout(15);

  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(30000);  // Whisper transcription can take several seconds
  String url = String("https://api.openai.com") + endpointPath;
  if (!http.begin(*tls, url)) {
    LOG_E(LOG_TAG_SPEECH, "STT fallback: http.begin() failed for %s", url.c_str());
    free(body);
    return "";
  }
  http.addHeader("Authorization", "Bearer " + apiKey);
  http.addHeader("Content-Type", "multipart/form-data; boundary=" + boundary);

  int code = http.POST(body, totalLen);
  free(body);
  outCode = code;

  if (code != 200) {
    String err = (code > 0) ? http.getString() : String("");
    if (err.length() > 160) err = err.substring(0, 160);
    LOG_E(LOG_TAG_SPEECH, "STT fallback: %s HTTP %d %s", endpointPath, code, err.c_str());
    http.end();
    return "";
  }

  String response = http.getString();
  http.end();

  String text = extractJsonTextField(response, "text");
  if (text.length() == 0) {
    LOG_E(LOG_TAG_SPEECH, "STT fallback: %s response missing 'text' field", endpointPath);
    return "";
  }
  if (!hasAsciiLetters(text)) {
    LOG_E(LOG_TAG_SPEECH, "STT fallback: %s transcript has no Latin characters — discarding: '%s'",
          endpointPath, text.c_str());
    return "";
  }
  return text;
}

// STT ladder: translations first (guaranteed English/Latin output for any
// spoken language or accent), then the backend-style transcriptions call.
static String transcribeViaOpenAi(const uint8_t *wavData, size_t wavLen) {
  int code1 = 0;
  String text = openAiAudioPost("/v1/audio/translations", "whisper-1", false,
                                wavData, wavLen, code1);
  if (text.length() > 0) {
    LOG_I(LOG_TAG_SPEECH, "STT fallback OK (translations): '%s'", text.c_str());
    return text;
  }
  LOG_W(LOG_TAG_SPEECH, "STT translations attempt failed (HTTP %d) — trying transcriptions", code1);

  int code2 = 0;
  text = openAiAudioPost("/v1/audio/transcriptions", "gpt-transcribe", true,
                         wavData, wavLen, code2);
  if (text.length() > 0) {
    LOG_I(LOG_TAG_SPEECH, "STT fallback OK (transcriptions): '%s'", text.c_str());
  }
  return text;
}

// ─── Groq STT (ported from the tested GROQ_CHATBOT reference) ───────────────
// POST /openai/v1/audio/transcriptions — multipart/form-data with fields:
//   model=whisper-large-v3-turbo, language=en, response_format=text,
//   file=audio.wav. The response body IS the transcript (plain text).
// TLS is validated against the pinned GTS Root R4 — Google Trust Services
// signs api.groq.com exactly like api.openai.com (NOT setInsecure()).
// Bounded timeouts only; recognizeSpeech() handles retries.
// outCode (optional) reports the HTTPClient return code to the retry logic:
// > 0 = HTTP-level (auth/model/...), <= 0 = transport (DNS/connect/TLS/socket).
static String transcribeViaGroq(const uint8_t *wavData, size_t wavLen, int *outCode = nullptr) {
  String apiKey = ConfigManager::getString(ConfigManager::KEY_AI_API_KEY, "");
  if (apiKey.length() == 0) {
    LOG_W(LOG_TAG_SPEECH, "Groq STT: no AI API key configured");
    return "";
  }

  String model = ConfigManager::getString(ConfigManager::KEY_STT_MODEL, GROQ_STT_MODEL);
  if (model.length() == 0) model = GROQ_STT_MODEL;

  // Multipart body built in memory (WAV ≤ 224 KB → PSRAM).
  // String (not const char*) so the addHeader concatenation below compiles —
  // matches the openAiAudioPost boundary pattern in this file.
  String boundary = "----HeyNonuVoice";
  String head;
  head += String("--") + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"model\"\r\n\r\n" + model + "\r\n";
  head += String("--") + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"language\"\r\n\r\n" GROQ_STT_LANGUAGE "\r\n";
  head += String("--") + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"response_format\"\r\n\r\ntext\r\n";
  head += String("--") + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n";
  head += "Content-Type: audio/wav\r\n\r\n";
  String tail = String("\r\n--") + boundary + "--\r\n";

  size_t totalLen = head.length() + wavLen + tail.length();
  uint8_t *body = (uint8_t *)ps_malloc(totalLen);
  if (!body) body = (uint8_t *)malloc(totalLen);
  if (!body) {
    LOG_E(LOG_TAG_SPEECH, "Groq STT: cannot alloc %u bytes", (unsigned)totalLen);
    return "";
  }
  memcpy(body, head.c_str(), head.length());
  memcpy(body + head.length(), wavData, wavLen);
  memcpy(body + head.length() + wavLen, tail.c_str(), tail.length());

  std::unique_ptr<WiFiClientSecure> tls(new WiFiClientSecure());
  tls->setCACert(GTS_ROOT_R4_PEM);
  tls->setHandshakeTimeout(15);

  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(20000);  // matches the tested 20 s STT window
  if (!http.begin(*tls, "https://" GROQ_HOST "/openai/v1/audio/transcriptions")) {
    LOG_E(LOG_TAG_SPEECH, "Groq STT: http.begin() failed");
    free(body);
    return "";
  }
  http.addHeader("Authorization", "Bearer " + apiKey);
  http.addHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
  http.setReuse(false);

  unsigned long t0 = millis();
  int code = http.POST(body, totalLen);
  free(body);
  if (outCode) *outCode = code;
  LOG_I(LOG_TAG_SPEECH, "Groq STT: HTTP %d in %lu ms", code, (unsigned long)(millis() - t0));
  if (code != 200) {
    String err = (code > 0) ? http.getString() : String("");
    if (err.length() > 160) err = err.substring(0, 160);
    LOG_E(LOG_TAG_SPEECH, "Groq STT: HTTP %d %s", code, err.c_str());
    if (code <= 0) {
      // Transport failure — the request never left the device and HTTPClient
      // -1 alone cannot say WHY. One extra line pins the failing layer for
      // the next field log: DNS (router/ISP filter), the ~35 KB contiguous
      // internal-RAM block a fresh mbedTLS handshake needs, or Wi-Fi itself.
      // Failure path only — zero cost when the request succeeds.
      IPAddress sttIp;
      bool dnsOk = WiFi.hostByName(GROQ_HOST, sttIp) > 0 &&
                   sttIp != IPAddress(0, 0, 0, 0);
      LOG_E(LOG_TAG_SPEECH,
        "Groq STT transport detail: dns=%s(%s) wifiState=%d heapFree=%u maxAlloc=%u",
        dnsOk ? "OK" : "FAIL",
        dnsOk ? sttIp.toString().c_str() : "-",
        (int)WiFi.status(),
        (unsigned)ESP.getFreeHeap(),
        (unsigned)ESP.getMaxAllocHeap());
    }
    http.end();
    return "";
  }

  // response_format=text → the body IS the transcript (no JSON to parse).
  String text = http.getString();
  http.end();
  text.trim();
  if (text.length() == 0) {
    LOG_E(LOG_TAG_SPEECH, "Groq STT: empty transcript");
    return "";
  }
  if (!hasAsciiLetters(text)) {
    LOG_E(LOG_TAG_SPEECH, "Groq STT: transcript has no Latin characters — discarding: '%s'", text.c_str());
    return "";
  }
  LOG_I(LOG_TAG_SPEECH, "Groq STT OK: '%s'", text.c_str());
  return text;
}

String SpeechManager::recognizeSpeech(const uint8_t *wavData, size_t wavLen) {
  // ─── Groq STT (tested pipeline) ──────────────────────────────────────────
  // When the dashboard Device Settings AI Provider = "groq", transcribe with
  // Groq whisper-large-v3-turbo directly (same multipart fields and plain-
  // text response as the tested GROQ_CHATBOT reference). The complete WAV is
  // uploaded in one request — NOT streamed while recording — because the
  // long-press AI-recording mode is only distinguishable ~800 ms into a press
  // and interleaving uploads with capture would corrupt that feature.
  String aiProvider = ConfigManager::getString(ConfigManager::KEY_AI_PROVIDER, "local");
  if (aiProvider == "groq") {
    // A fresh mbedTLS handshake needs ONE ~35 KB contiguous internal-RAM
    // block (field log: dns OK, Wi-Fi OK, heapFree=38040 / maxAlloc=14836 →
    // HTTP -1 before the first byte left the device, all attempts failing in
    // 13–35 ms — that is a malloc refusal, not a network timeout). The
    // persistent backend heartbeat session pinches exactly that amount, so
    // hand its memory to this turn: if the heap block is gone, drop the
    // session here (beats are suppressed while the conversation is active)
    // and the next beat re-establishes it from the post-turn heap.
    if (ESP.getMaxAllocHeap() < 40000) {
      WebApiClient::releaseBackendTls();
    }
    // Transport failures (HTTP -1: DNS/connect/TLS/socket) can self-heal on
    // the device within seconds — the field log shows the identical failure
    // on the boot-time ai-config GET succeeding on the next cycle a minute
    // later with NO configuration change. The old single retry fired 150 ms
    // later, always inside the same failing window, so the utterance was
    // silently dropped ("I didn't hear anything" → idle, no AI turn ran).
    // Space the retries (1.5 s, then 4 s) so a live attempt lands OUTSIDE a
    // transient network blip. Worst case adds ~6 s after VAD finalized the
    // utterance — far inside the bounded-stall budget this task already
    // carries (two 20 s STT HTTP windows).
    int code = 0;
    String text = transcribeViaGroq(wavData, wavLen, &code);
    if (text.length() == 0 && code <= 0) {
      for (int attempt = 2; attempt <= 3 && text.length() == 0; attempt++) {
        const unsigned long backoffMs = (attempt == 2) ? 1500UL : 4000UL;
        LOG_W(LOG_TAG_SPEECH,
          "Groq STT transport failure (HTTP %d) — retry %d in %lu ms",
          code, attempt, backoffMs);
        delay(backoffMs);
        code = 0;
        text = transcribeViaGroq(wavData, wavLen, &code);
        if (text.length() == 0 && code > 0) {
          // Became a definitive API error (4xx/5xx): same treatment as a
          // direct one — the historical single quick retry.
          LOG_W(LOG_TAG_SPEECH,
            "Groq STT attempt %d returned HTTP %d — retrying once quickly",
            attempt, code);
          delay(150);
          text = transcribeViaGroq(wavData, wavLen);
        }
      }
    } else if (text.length() == 0 && code > 0) {
      // Definitive API error (4xx/5xx) — keep the historical single quick
      // retry; the response body was logged inside transcribeViaGroq.
      LOG_W(LOG_TAG_SPEECH, "Groq STT attempt 1 failed (HTTP %d) — retrying once", code);
      delay(150);
      text = transcribeViaGroq(wavData, wavLen);
    }
    return text;
  }

  String aiEndpoint = ConfigManager::getString(
    ConfigManager::KEY_AI_ENDPOINT, DEFAULT_AI_ENDPOINT);

  String url = MdnsResolver::resolveUrl(aiEndpoint + "/asr");

  LOG_I(LOG_TAG_SPEECH, "STT request: %s (%u bytes)", url.c_str(), (unsigned)wavLen);

  HTTPClient http;
  http.setTimeout(15000);  // 15 second timeout (Whisper can be slow)

  if (!http.begin(url)) {
    LOG_E(LOG_TAG_SPEECH, "HTTP begin failed");
    return "";
  }

  http.addHeader("Content-Type", "audio/wav");

  // HTTPClient::POST(uint8_t*, size_t) requires a non-const pointer; the WAV
  // buffer is not modified by the POST, so a const_cast is safe here.
  int httpCode = http.POST(const_cast<uint8_t *>(wavData), wavLen);

  // Self-healing fallback: if the AI Bridge is unreachable (connection-level
  // error, httpCode <= 0) and we're not already using the compiled default
  // endpoint, switch to DEFAULT_AI_ENDPOINT, persist it, and retry. This
  // lets the device recover when the AI Bridge's LAN IP changes (DHCP)
  // without waiting for the next /device/ai-config refresh.
  if (httpCode <= 0 && aiEndpoint != String(DEFAULT_AI_ENDPOINT)) {
    http.end();
    LOG_W(LOG_TAG_SPEECH, "STT: %s unreachable (code %d), falling back to %s",
      aiEndpoint.c_str(), httpCode, DEFAULT_AI_ENDPOINT);
    aiEndpoint = DEFAULT_AI_ENDPOINT;
    ConfigManager::setString(ConfigManager::KEY_AI_ENDPOINT, aiEndpoint);
    url = aiEndpoint + "/asr";
    if (!http.begin(url)) {
      LOG_E(LOG_TAG_SPEECH, "STT retry: HTTP begin failed for %s", url.c_str());
      return "";
    }
    http.addHeader("Content-Type", "audio/wav");
    httpCode = http.POST(const_cast<uint8_t *>(wavData), wavLen);
  }

  if (httpCode != 200) {
    LOG_E(LOG_TAG_SPEECH, "STT HTTP error: %d", httpCode);
    http.end();
    // Production has no LAN AI-bridge — transcribe directly via OpenAI.
    return transcribeViaOpenAi(wavData, wavLen);
  }

  String response = http.getString();
  http.end();

  // Parse JSON response: { "text": "..." }
  // Simple extraction (avoid full JSON parse for speed)
  int textIdx = response.indexOf("\"text\"");
  if (textIdx < 0) {
    LOG_E(LOG_TAG_SPEECH, "STT response missing 'text' field");
    return "";
  }

  int colonIdx = response.indexOf(':', textIdx);
  int quoteStart = response.indexOf('"', colonIdx + 1);
  int quoteEnd = response.indexOf('"', quoteStart + 1);

  if (quoteStart < 0 || quoteEnd < 0) {
    return "";
  }

  return response.substring(quoteStart + 1, quoteEnd);
}

// ─── TTS (Text-to-Speech) ────────────────────────────────────────────────────

// JSON string escape for the Groq TTS request body (same rules as the
// jsonEscape helpers in ConversationManager/AiMediaMatcher).
static String jsonEscapeGroq(const String &s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if ((unsigned char)c >= 0x20) out += c;
  }
  return out;
}

// Groq TTS → SD file (AI provider "groq"). The LAN bridge /tts endpoint is
// not part of a Groq deployment, so spoken system messages ("media not
// found", ...) are synthesized directly from Groq (/openai/v1/audio/speech,
// same model/voice as the conversation pipeline) and saved to
// /sdcard/tts/<millis>.wav — the exact contract the bridge path fulfills
// (returns a path playable by AudioManager::playFile).
// HTTP/1.0 + no reuse (the proven OpenAI-TTS pattern): the WAV body arrives
// unchunked and the stream ends at EOF, avoiding chunk-framing corruption.
static String groqTtsToFile(const String &text) {
  String apiKey = ConfigManager::getString(ConfigManager::KEY_AI_API_KEY, "");
  if (apiKey.length() == 0) {
    LOG_W(LOG_TAG_SPEECH, "Groq TTS: no AI API key configured");
    return "";
  }
  if (!SDManager::isMounted()) {
    LOG_W(LOG_TAG_SPEECH, "Groq TTS: SD card not mounted");
    return "";
  }
  String model = ConfigManager::getString(ConfigManager::KEY_TTS_MODEL, GROQ_TTS_MODEL);
  if (model.length() == 0) model = GROQ_TTS_MODEL;

  String body = "{\"model\":\"" + jsonEscapeGroq(model) +
                "\",\"voice\":\"" + jsonEscapeGroq(SettingsManager::getTtsVoice()) +
                "\",\"response_format\":\"wav\",\"input\":\"" +
                jsonEscapeGroq(text) + "\"}";

  String ttsPath = "/sdcard/tts/" + String(millis()) + ".wav";
  String normalized = SDManager::normalizePath(ttsPath);
  SDManager::mkdir("/sdcard/tts");

  std::unique_ptr<WiFiClientSecure> tls(new WiFiClientSecure());
  tls->setCACert(GTS_ROOT_R4_PEM);
  tls->setHandshakeTimeout(15);

  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(20000);
  if (!http.begin(*tls, "https://" GROQ_HOST "/openai/v1/audio/speech")) {
    LOG_E(LOG_TAG_SPEECH, "Groq TTS: http.begin() failed");
    return "";
  }
  http.useHTTP10(true);
  http.setReuse(false);
  http.addHeader("Authorization", "Bearer " + apiKey);
  http.addHeader("Content-Type", "application/json");

  unsigned long t0 = millis();
  int code = http.POST((uint8_t *)body.c_str(), body.length());
  LOG_I(LOG_TAG_SPEECH, "Groq TTS: HTTP %d in %lu ms", code, (unsigned long)(millis() - t0));
  if (code != 200) {
    String err = (code > 0) ? http.getString() : String("");
    // Groq's Orpheus TTS models are gated behind a one-time org-level terms
    // acceptance in the Groq console. When that hasn't happened the API
    // returns 400 model_terms_required — surface it plainly on the serial
    // log so the parent knows the fix is a console action, not a device bug.
    if (err.indexOf("model_terms_required") >= 0) {
      LOG_E(LOG_TAG_SPEECH, "Groq TTS: model requires terms acceptance — org admin must open the Groq console playground once and accept the terms");
    }
    if (err.length() > 160) err = err.substring(0, 160);
    LOG_E(LOG_TAG_SPEECH, "Groq TTS: HTTP %d %s", code, err.c_str());
    http.end();
    return "";
  }

  File file = SD_MMC.open(normalized, "w");
  if (!file) {
    LOG_E(LOG_TAG_SPEECH, "Groq TTS: cannot create %s", ttsPath.c_str());
    http.end();
    return "";
  }

  int len = http.getSize();
  WiFiClient *stream = http.getStreamPtr();
  static uint8_t ttsBuf[4096];
  size_t totalWritten = 0;
  unsigned long lastDataMs = millis();
  while (http.connected() && (len > 0 || len == -1)) {
    size_t avail = stream->available();
    if (avail) {
      int readLen = stream->readBytes(ttsBuf, min(avail, sizeof(ttsBuf)));
      file.write(ttsBuf, readLen);
      totalWritten += readLen;
      if (len > 0) len -= readLen;
      lastDataMs = millis();
    } else {
      if (millis() - lastDataMs > 8000) break;  // stall guard
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
  file.close();
  http.end();

  if (totalWritten < 1000) {
    LOG_E(LOG_TAG_SPEECH, "Groq TTS: implausibly small file (%u bytes) — discarding",
          (unsigned)totalWritten);
    SD_MMC.remove(normalized);
    return "";
  }

  // Groq streams /openai/v1/audio/speech chunked, so the WAV header it writes
  // ahead of the stream carries the "unknown length" placeholder 0xFFFFFFFF
  // in both the RIFF chunk size and the data chunk size. playWavFile() compares
  // the declared data size against the file and rejects a mismatch → the
  // spoken reminder download produced a looping silent alert. Patch both sizes
  // with the actual on-disk byte count here so the file is a normal WAV
  // (mirrors the header the conversation TTS path builds/validates).
  {
    File patchFile = SD_MMC.open(normalized, "r+");
    if (patchFile) {
      uint8_t hdr[44] = {0};
      if (patchFile.read(hdr, sizeof(hdr)) == sizeof(hdr) &&
          memcmp(hdr, "RIFF", 4) == 0 &&
          memcmp(hdr + 8, "WAVE", 4) == 0 &&
          memcmp(hdr + 36, "data", 4) == 0) {
        const uint32_t declaredData = (uint32_t)hdr[40] |
                                      ((uint32_t)hdr[41] << 8) |
                                      ((uint32_t)hdr[42] << 16) |
                                      ((uint32_t)hdr[43] << 24);
        if (declaredData == 0xFFFFFFFFu || declaredData == 0) {
          const size_t diskSize = patchFile.size();
          if (diskSize >= sizeof(hdr)) {
            const uint32_t realData = (uint32_t)(diskSize - sizeof(hdr));
            const uint32_t realRiff = (uint32_t)(diskSize - 8);
            uint8_t tmp[4];
            memcpy(tmp, &realRiff, 4);
            patchFile.seek(4);
            patchFile.write(tmp, 4);
            memcpy(tmp, &realData, 4);
            patchFile.seek(40);
            patchFile.write(tmp, 4);
            patchFile.flush();
            LOG_I(LOG_TAG_SPEECH, "Groq TTS: patched streamed WAV header (%u data bytes) for %s",
                  (unsigned)realData, ttsPath.c_str());
          }
        }
      }
      patchFile.close();
    }
  }

  LOG_I(LOG_TAG_SPEECH, "Groq TTS saved: %s (%u bytes)", ttsPath.c_str(), (unsigned)totalWritten);
  return ttsPath;
}

// LAN AI bridge /tts → SD file, used as the Groq-TTS failure fallback.
// The bridge is independent of Groq's model terms gate and serves a plain
// 16-bit mono PCM WAV (verified: "RIFF ... WAVE audio, Microsoft PCM, 16 bit,
// mono 22050 Hz") — the exact format playWavFile() already decodes.
// Tries the explicit endpoint first (when provided), then the stored NVS
// endpoint, then the compiled default.
static String bridgeTtsToFile(const String &text, const String &explicitEndpoint) {
  if (!SDManager::isMounted()) {
    LOG_W(LOG_TAG_SPEECH, "Bridge TTS: SD card not mounted");
    return "";
  }

  String encodedText = StringUtils::urlEncode(text);

  // Candidate endpoints in priority order; empty stored value is skipped.
  String endpoints[3];
  int count = 0;
  if (explicitEndpoint.length() > 0) endpoints[count++] = explicitEndpoint;
  String stored = ConfigManager::getString(ConfigManager::KEY_AI_ENDPOINT, "");
  if (stored.length() > 0) endpoints[count++] = stored;
  if (String(DEFAULT_AI_ENDPOINT) != stored) endpoints[count++] = DEFAULT_AI_ENDPOINT;

  for (int i = 0; i < count; i++) {
    String url = MdnsResolver::resolveUrl(endpoints[i] + "/tts/" + encodedText + ".wav");
    LOG_I(LOG_TAG_SPEECH, "Bridge TTS request: %s", url.c_str());

    HTTPClient http;
    http.setTimeout(15000);
    if (!http.begin(url)) {
      LOG_E(LOG_TAG_SPEECH, "Bridge TTS: HTTP begin failed");
      continue;
    }
    int code = http.GET();
    if (code != 200) {
      LOG_W(LOG_TAG_SPEECH, "Bridge TTS: HTTP %d from %s", code, endpoints[i].c_str());
      http.end();
      continue;
    }

    String ttsPath = "/sdcard/tts/" + String(millis()) + ".wav";
    SDManager::mkdir("/sdcard/tts");
    File file = SD_MMC.open(SDManager::normalizePath(ttsPath), "w");
    if (!file) {
      LOG_E(LOG_TAG_SPEECH, "Bridge TTS: cannot create %s", ttsPath.c_str());
      http.end();
      continue;
    }

    int len = http.getSize();
    uint8_t buf[4096];
    WiFiClient *stream = http.getStreamPtr();
    size_t total = 0;
    while (http.connected() && (len > 0 || len == -1)) {
      size_t avail = stream->available();
      if (avail) {
        int readLen = stream->readBytes(buf, min(avail, sizeof(buf)));
        file.write(buf, readLen);
        total += readLen;
        if (len > 0) len -= readLen;
      } else {
        vTaskDelay(pdMS_TO_TICKS(10));
      }
    }
    file.close();
    http.end();

    if (total < 1000) {
      LOG_E(LOG_TAG_SPEECH, "Bridge TTS: implausibly small file (%u bytes) — discarding",
            (unsigned)total);
      SD_MMC.remove(SDManager::normalizePath(ttsPath));
      continue;
    }
    LOG_I(LOG_TAG_SPEECH, "Bridge TTS saved: %s (%u bytes)", ttsPath.c_str(), (unsigned)total);
    return ttsPath;
  }
  return "";
}

// OpenAI TTS → SD file (AI provider "openai" or any provider without a
// /tts bridge endpoint). Same request shape and HTTP/1.0 + no-reuse pattern
// as ConversationManager::synthesizeSpeechDirect (the tested conversation
// TTS): the WAV body arrives unchunked and the stream ends at EOF. Model
// tts-1 is the stable classic speech model (chat model names are NOT valid
// on /v1/audio/speech). Uses the SAME dashboard-configured AI API key — no
// new credentials are introduced.
static const char *OPENAI_TTS_MODEL = "tts-1";
static const char *OPENAI_TTS_VOICE = "alloy";

String SpeechManager::synthesizeSpeechDirectOpenAi(const String &text) {
  String apiKey = ConfigManager::getString(ConfigManager::KEY_AI_API_KEY, "");
  if (apiKey.length() == 0) {
    LOG_W(LOG_TAG_SPEECH, "OpenAI TTS: no AI API key configured");
    return "";
  }
  if (!SDManager::isMounted()) {
    LOG_W(LOG_TAG_SPEECH, "OpenAI TTS: SD card not mounted");
    return "";
  }

  String body = "{\"model\":\"" + String(OPENAI_TTS_MODEL) +
                "\",\"voice\":\"" + String(OPENAI_TTS_VOICE) +
                "\",\"input\":\"" + jsonEscapeGroq(text) +
                "\",\"response_format\":\"wav\"}";

  String ttsPath = "/sdcard/tts/" + String(millis()) + ".wav";
  String normalized = SDManager::normalizePath(ttsPath);
  SDManager::mkdir("/sdcard/tts");

  std::unique_ptr<WiFiClientSecure> tls(new WiFiClientSecure());
  // Validation stays ON — pinned GTS Root R4 signs api.openai.com.
  tls->setCACert(GTS_ROOT_R4_PEM);
  tls->setHandshakeTimeout(15);

  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(20000);
  if (!http.begin(*tls, "https://api.openai.com/v1/audio/speech")) {
    LOG_E(LOG_TAG_SPEECH, "OpenAI TTS: http.begin() failed");
    return "";
  }
  // HTTP/1.0 forbids chunked framing: the raw body streams cleanly via
  // getStreamPtr() (HTTP/1.1 chunks would land in the file verbatim).
  http.useHTTP10(true);
  http.setReuse(false);
  http.addHeader("Authorization", "Bearer " + apiKey);
  http.addHeader("Content-Type", "application/json");

  unsigned long t0 = millis();
  int code = http.POST((uint8_t *)body.c_str(), body.length());
  LOG_I(LOG_TAG_SPEECH, "OpenAI TTS: HTTP %d in %lu ms", code, (unsigned long)(millis() - t0));
  if (code != 200) {
    String err = (code > 0) ? http.getString() : String("");
    if (err.length() > 160) err = err.substring(0, 160);
    LOG_E(LOG_TAG_SPEECH, "OpenAI TTS: HTTP %d %s", code, err.c_str());
    http.end();
    return "";
  }

  File file = SD_MMC.open(normalized, "w");
  if (!file) {
    LOG_E(LOG_TAG_SPEECH, "OpenAI TTS: cannot create %s", ttsPath.c_str());
    http.end();
    return "";
  }

  int len = http.getSize();
  WiFiClient *stream = http.getStreamPtr();
  static uint8_t ttsBuf[4096];
  size_t totalWritten = 0;
  unsigned long lastDataMs = millis();
  while (http.connected() && (len > 0 || len == -1)) {
    size_t avail = stream->available();
    if (avail) {
      int readLen = stream->readBytes(ttsBuf, min(avail, sizeof(ttsBuf)));
      file.write(ttsBuf, readLen);
      totalWritten += readLen;
      if (len > 0) len -= readLen;
      lastDataMs = millis();
    } else {
      if (millis() - lastDataMs > 8000) break;  // stall guard
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
  file.close();
  http.end();

  if (totalWritten < 1000) {
    LOG_E(LOG_TAG_SPEECH, "OpenAI TTS: implausibly small file (%u bytes) — discarding",
          (unsigned)totalWritten);
    SD_MMC.remove(normalized);
    return "";
  }
  LOG_I(LOG_TAG_SPEECH, "OpenAI TTS saved: %s (%u bytes)", ttsPath.c_str(), (unsigned)totalWritten);
  return ttsPath;
}

String SpeechManager::synthesizeSpeech(const String &text) {
  // Groq deployment: synthesize from Groq directly to an SD file (same
  // playFile contract for all callers).
  String aiProvider = ConfigManager::getString(ConfigManager::KEY_AI_PROVIDER, "local");
  if (aiProvider == "groq") {
    String path = groqTtsToFile(text);
    if (path.length() > 0) return path;
    // Groq TTS currently fails org-wide (HTTP 400: Orpheus models are gated
    // behind a one-time terms acceptance in the Groq console). The LAN AI
    // bridge /tts endpoint is INDEPENDENT of that gate and serves real speech
    // for the same text — fall back to it so spoken reminders/chat keep
    // working until the console action lands. Priority order thereafter:
    // stored endpoint first (dashboard-configurable), compiled default second
    // (the self-healing retry below).
    String fb = bridgeTtsToFile(text, "");
    if (fb.length() > 0) return fb;
    return "";
  }

  String aiEndpoint = ConfigManager::getString(
    ConfigManager::KEY_AI_ENDPOINT, DEFAULT_AI_ENDPOINT);

  String encodedText = StringUtils::urlEncode(text);
  String url = MdnsResolver::resolveUrl(aiEndpoint + "/tts/" + encodedText + ".wav");

  LOG_I(LOG_TAG_SPEECH, "TTS request: %s", url.c_str());

  HTTPClient http;
  http.setTimeout(15000);

  if (!http.begin(url)) {
    LOG_E(LOG_TAG_SPEECH, "TTS HTTP begin failed");
    return "";
  }

  int httpCode = http.GET();

  // Self-healing fallback: if the AI Bridge is unreachable (connection-level
  // error, httpCode <= 0) and we're not already using the compiled default
  // endpoint, switch to DEFAULT_AI_ENDPOINT, persist it, and retry.
  if (httpCode <= 0 && aiEndpoint != String(DEFAULT_AI_ENDPOINT)) {
    http.end();
    LOG_W(LOG_TAG_SPEECH, "TTS: %s unreachable (code %d), falling back to %s",
      aiEndpoint.c_str(), httpCode, DEFAULT_AI_ENDPOINT);
    aiEndpoint = DEFAULT_AI_ENDPOINT;
    ConfigManager::setString(ConfigManager::KEY_AI_ENDPOINT, aiEndpoint);
    url = aiEndpoint + "/tts/" + encodedText + ".wav";
    if (!http.begin(url)) {
      LOG_E(LOG_TAG_SPEECH, "TTS retry: HTTP begin failed for %s", url.c_str());
      return "";
    }
    httpCode = http.GET();
  }

  if (httpCode != 200) {
    LOG_E(LOG_TAG_SPEECH, "TTS HTTP error: %d", httpCode);
    http.end();
    return "";
  }

  // Save to SD card
  String ttsPath = "/sdcard/tts/" + String(millis()) + ".wav";
  SDManager::mkdir("/sdcard/tts");

  File file = SD_MMC.open(SDManager::normalizePath(ttsPath), "w");
  if (!file) {
    LOG_E(LOG_TAG_SPEECH, "Cannot create TTS file: %s", ttsPath.c_str());
    http.end();
    return "";
  }

  // Stream response to file
  int len = http.getSize();
  uint8_t buf[4096];
  WiFiClient *stream = http.getStreamPtr();

  while (http.connected() && (len > 0 || len == -1)) {
    size_t avail = stream->available();
    if (avail) {
      int readLen = stream->readBytes(buf, min(avail, sizeof(buf)));
      file.write(buf, readLen);
      if (len > 0) len -= readLen;
    } else {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }

  file.close();
  http.end();

  LOG_I(LOG_TAG_SPEECH, "TTS saved: %s", ttsPath.c_str());
  return ttsPath;
}
