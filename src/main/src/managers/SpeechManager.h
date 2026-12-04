/**
 * SpeechManager.h — Microphone capture, BOOT-button push-to-talk, STT/TTS.
 * See: docs/FIRMWARE_DESIGN.md §4.7, docs/HARDWARE.md §2.2
 *
 * Provenance: the BOOT-button (GPIO 0) push-to-talk flow is adapted from an
 * external ESP32 voice-assistant reference implementation; see
 * THIRD_PARTY_NOTICES.md §3.
 *
 * Flow:
 *   1. User presses BOOT; the existing listening cue finishes first.
 *   2. startRecording() resets a fresh session and captures continuous I²S audio.
 *   3. Adaptive per-session VAD confirms speech and finalizes after silence;
 *      a 45 s safety cap and 7 s no-speech timeout remain.
 *   4. The complete WAV is finalized and sent to STT immediately.
 *   5. The mic task publishes the recognized intent to VoiceCommandManager.
 */
#pragma once

#include <Arduino.h>

// ─── Voice states ────────────────────────────────────────────────────────────
enum class VoiceState {
  IDLE,
  LISTENING,
  PROCESSING,
};

class SpeechManager {
 public:
  /** Initialize I²S microphone and allocate recording buffer. */
  static bool begin();

  /** Start or restart the BOOT-input settling guard. */
  static void enableBootButton();

  /** Start the mic capture FreeRTOS task (button polling + audio capture). */
  static void startTask();

  /** Mic capture task entry point. */
  static void taskLoop(void *params);

  /**
   * Poll the BOOT button and drive the recording state machine.
   * Call this from the mic task loop.  Handles:
   *   - Short BOOT press release → begin a fresh recording session
   *   - BOOT while listening → cancel the current recording session
   *   - VAD end-of-speech / safety maximum → finalize and run STT
   *   - hasNewResult → publish VoiceIntent
   */
  static void tick();

  /** Start a fresh recording session. Returns false if already recording. */
  static bool startRecording();

  /** Stop recording and run STT. Called on a second press, silence, or timeout. */
  static void stopRecording();

  /** Abandon the current listen (BOOT pressed): discards the capture without
   *  STT and returns to the home screen. Also drops a pending listening start. */
  static void cancelListening();

  /** Returns true if a new STT result is available. */
  static bool hasNewResult();

  /** Returns the recognized text and clears the result flag. */
  static String getRecognizedText();

  /** Returns current voice state. */
  static VoiceState getState();

  /** Returns true if currently recording. */
  static bool isListening();

  // ── Follow-up listening (Slice 3) ────────────────────────────────────────
  /**
   * Ask for ONE automatic listening window after a successful conversation
   * answer (bounded re-listen so the child can keep talking without pressing
   * BOOT). Non-blocking: sets a pending flag the mic task consumes when the
   * device is actually idle — never interrupts a turn, playback, AI
   * recording or a reminder alert. The window is bounded by
   * CONVERSATION_FOLLOWUP_WINDOW_MS: expiry WITHOUT speech discards the
   * capture and asks ConversationManager to speak the natural goodbye and
   * clear the conversation history (once — no re-arm). Speech detected in
   * the window runs the normal STT → conversation turn with full context.
   */
  static void requestFollowUpListening();

  /** True while the current LISTENING state is an automatic follow-up window. */
  static bool isFollowUpListening();

  /**
   * Send recorded WAV to AI bridge /asr endpoint for speech-to-text.
   * When the configured AI provider is "groq", routes to Groq
   * whisper-large-v3-turbo instead (the tested fast pipeline).
   * Returns recognized text or empty string on failure.
   */
  static String recognizeSpeech(const uint8_t *wavData, size_t wavLen);

  /**
   * Request text-to-speech from AI bridge /tts endpoint.
   * Saves WAV to SD card and returns the file path.
   */
  static String synthesizeSpeech(const String &text);

  /**
   * Request text-to-speech DIRECTLY from OpenAI (/v1/audio/speech, tts-1,
   * the same tested pattern as the conversation pipeline) and save the WAV
   * to the SD card. Used by the spoken AI-reminder alert when the account
   * provider has no TTS endpoint of its own (e.g. provider=openai).
   * Returns the file path or "" on failure (network, key, SD errors).
   */
  static String synthesizeSpeechDirectOpenAi(const String &text);

 private:
  static const int WAV_HEADER_SIZE = 44;

  static VoiceState s_state;
  static bool s_i2sInitialized;
  static TaskHandle_t s_taskHandle;

  // Recording buffer (PSRAM)
  static uint8_t *s_wavBuffer;
  static size_t s_wavLength;
  static size_t s_wavCapacity;

  // VAD / recording tracking
  static bool s_hasSpeech;
  static bool s_hasNewResult;
  static String s_recognizedText;
  static unsigned long s_recordingStartMs;
  static unsigned long s_lastSpeechMs;
  static unsigned long s_speechStartMs;
  // Adaptive per-session noise floor and last recording stop reason.
  static float s_vadNoiseFloor;
  static int s_vadThreshold;
  static uint8_t s_recordingStopReason;

  // Follow-up listening (Slice 3). s_followUpPending is a request from the
  // conversation task; s_followUpQueued latches it when the chime is
  // scheduled so startRecording() can mark the session; s_followUpListening
  // marks the ACTIVE window (drives the shorter no-speech timeout and the
  // quiet expiry); s_followUpChainCount bounds consecutive auto re-listens
  // and is reset by any BOOT press.
  static volatile bool s_followUpPending;
  static bool s_followUpQueued;
  static bool s_followUpListening;
  static int s_followUpChainCount;

  // BOOT button debounce and one-shot settling guard. The guard is armed
  // in begin() before the mic task starts, covering the ESP32-S3 strapping
  // pin release transient. enableBootButton() is a no-op after the first
  // call, preventing sendHeartbeat() from perpetually resetting the window.
  static bool s_rawButtonPressed;
  static bool s_wasButtonPressed;
  static volatile bool s_buttonEnabled;
  static bool s_listeningStartPending;
  static unsigned long s_buttonChangedMs;
  static volatile unsigned long s_buttonEnabledMs;
  static unsigned long s_listeningCueMs;
  static const unsigned long BUTTON_DEBOUNCE_MS = 40;
  static const unsigned long BUTTON_STARTUP_SETTLE_MS = 500;
  static const unsigned long LISTENING_CUE_DELAY_MS = 200;

  // Long-press detection for AI Recording Mode.
  // s_buttonPressTime records when the button was first pressed.
  // s_longPressArmed tracks whether we've already triggered the long-press
  // action (prevents re-triggering while the button remains held).
  // s_aiRecordingActive tracks whether AI recording is in progress.
  static unsigned long s_buttonPressTime;
  static bool s_longPressArmed;
  static bool s_aiRecordingActive;
  // Set when a BOOT press was fully CONSUMED by a higher-priority handler
  // (the AI reminder alert acknowledge). The matching SHORT-press release is
  // then swallowed so dismiss-only presses never also enter listening mode;
  // long-press arming is already gated too. Cleared on release.
  static bool s_pressConsumed;

  static bool initI2S();
  static void captureAudio();
  static void checkRecordingTimeout();
  static void checkSilence();
  static void freeBuffer();
  static void writeWavHeader(uint8_t *header, size_t pcmBytes);
};
