/**
 * ConversationManager.h — Normal AI conversation (Slices 1+2).
 *
 * Approved interaction model (Option C): the Boot button keeps its existing
 * semantics — short press = listen (media requests resolved first), long
 * press = AI recording. A spoken request that is NEITHER a control intent
 * (stop/pause/louder/...) NOR an SD media request ends as Intent::UNKNOWN;
 * that bucket routes into this manager.
 *
 * Slice 1 (shipped, hardware-verified): device-side FSM —
 *   IDLE → THINKING → RESPONDING → IDLE — on this manager's own FreeRTOS
 *   task, BOOT-press cancel, additive CONVERSATION display screen, bounded
 *   conversation history.
 *
 * Slice 2 (this change): real pipeline in the THINKING phase —
 *   STT text → LLM (OpenAI chat completions, direct from the device with the
 *   dashboard-configured key, mirroring AiMediaMatcher::directLlmChat and
 *   the STT TLS pattern) → TTS (OpenAI /v1/audio/speech, direct from the
 *   device — approved because the LAN bridge is not deployed) → saved to
 *   /sdcard/tts/ → played through the EXISTING AudioManager::playFile
 *   pipeline. No backend, dashboard or bridge changes.
 *
 * Groq pipeline (ported from the field-tested GROQ_CHATBOT reference): when
 * the dashboard Device Settings AI Provider = "groq", the whole turn runs
 * against api.groq.com with the SAME configured key — Groq LLM
 * (openai/gpt-oss-120b) then Groq TTS (canopylabs/orpheus-v1-english)
 * STREAMED straight to the speaker through AudioManager::writePcm (the
 * tested low-latency path: prebuffer + incremental WAV playback, no SD
 * round-trip). Device volume and I²S handling stay exactly as for media.
 * STT side lives in SpeechManager (Groq whisper-large-v3-turbo).
 *
 * deliberately NOT touched: VoiceState, PlaybackState, existing display
 * screens, media matching, pairing, scheduler, existing STT/TTS code paths
 * (the direct-OpenAI TTS call lives here, not in SpeechManager).
 */
#pragma once

#include <Arduino.h>

// ─── Conversation states (device-level, additive to VoiceState) ─────────────
// These do NOT replace SpeechManager's VoiceState (IDLE/LISTENING/PROCESSING)
// — they live alongside it and only describe the conversation interaction.
enum class ConversationState {
  IDLE,         // No conversation interaction in progress
  THINKING,     // Request accepted; preparing the response (Slice 2: LLM+TTS)
  RESPONDING,   // Response ready and being presented (Slice 2: TTS playback)
};

class ConversationManager {
public:
  /** Initialize state and start the conversation task. Call once in setup(). */
  static bool begin();

  /**
   * Entry point from the voice-intent router (main.ino, Intent::UNKNOWN
   * branch). Takes ownership of the turn: shows the thinking UI, runs the
   * response pipeline on the conversation task, returns immediately.
   * Never blocks the caller (which runs on the mic task after STT).
   */
  static void handleUtterance(const String &text);

  /**
   * Cancel the current turn (BOOT pressed). Returns to IDLE. Safe to call
   * from any task and from any state — a no-op when IDLE.
   */
  static void cancel();

  /** Returns true when a turn is in progress (THINKING or RESPONDING). */
  static bool isActive();

  /** Current conversation state (for logging / future UI hooks). */
  static ConversationState getState();

  /** True while BOOT press should cancel an active conversation turn. */
  static bool isThinking();

  /** Store the VAD endpoint timestamp for end-to-end pipeline diagnostics. */
  static void setUtteranceFinalizedMs(unsigned long timestampMs);

  // ── Follow-up conversation end (Slice 3) ──────────────────────────────

  /**
   * The automatic follow-up listening window expired WITHOUT any speech
   * (SpeechManager discarded the empty VAD session). Called from the mic
   * task — non-blocking: it only latches a request the conversation task
   * drains when fully idle. The task then speaks ONE short natural goodbye
   * through the provider's existing TTS pipeline, clears the conversation
   * history, and returns to idle. Never interrupts an active turn — a
   * goodbye is only meaningful after a completed answer.
   */
  static void onFollowUpWindowExpired();

  /**
   * Explicit conversation end (voice-exit phrase, e.g. "stop listening").
   * Cancels any active turn (same semantics as cancel()) and clears the
   * stored conversation history so the next session starts fresh. Safe to
   * call from any task; the history reset happens on the conversation task
   * once no turn is running.
   */
  static void endConversation();

  /**
   * (Req 1) Explicit farewell from the USER ("thank you, bye", "goodbye",
   * "see you later", ...). Same machinery as the follow-up-expiry goodbye:
   * the conversation task speaks ONE short natural farewell through the
   * configured provider's TTS — the utterance is fully spoken, never a fixed
   * delay — then clears the history and returns to idle. A goodbye never
   * re-arms a follow-up window, so the goodbye can never loop: the next
   * conversation starts from a fresh BOOT press. No-op if a turn is already
   * active or the device is unpaired/wifi-down (no farewell over silence is
   * attempted when the pipeline cannot produce it). Safe to call from any
   * task — it only latches the request like endConversation().
   */
  static void requestGoodbye();

private:
  /** Conversation task entry: waits on the turn queue, processes requests. */
  static void taskLoop(void *params);

  /**
   * Task body for one turn: THINKING (callLlm + synthesizeSpeechDirect —
   * the Phase-2 backend swap point) → RESPONDING (play through the existing
   * AudioManager pipeline) → IDLE. The FSM, queue and cancel wiring are
   * unchanged from Slice 1. When the configured provider is "groq" this
   * delegates to runGroqTurn() (the tested fast pipeline) instead.
   */
  static void runTurn(const String &text);

  static void runGoodbyeTurn();

  /** True when the dashboard-configured AI provider is "groq". */
  static bool isGroqProvider();

  // ── MCP custom-hardware tools (stage 1) ─────────────────────────────

  /**
   * True when the current provider supports the tool-calling loop. Both the
   * OpenAI path and the Groq path speak the OpenAI function-calling dialect,
   * so this currently always returns true; the gate exists so a future
   * provider (e.g. a local GGUF model) can simply return false and keep the
   * legacy non-tool path.
   */
  static bool isToolProvider();

  /**
   * Run the LLM turn WITH the registered MCP tools (McpServer). Up to
   * MCP_MAX_TOOL_ROUNDS chat-completions round-trips: on tool_calls the
   * device executes the named hardware tool locally and posts the result
   * back as role:"tool"; the final reply is the spoken sentence. Returns
   * "" on failure (same contract as callLlm).
   */
  static String callLlmWithTools(const String &question, uint32_t sessionId);

  // ── Groq pipeline (ported from the tested GROQ_CHATBOT reference) ─────────

  /**
   * Groq variant of one turn: Groq LLM → Groq TTS streamed to the speaker.
   * Same FSM phases and cancel semantics as runTurn(); only the pipeline
   * internals differ (no SD round-trip for the answer audio).
   */
  static void runGroqTurn(const String &text, uint32_t sessionId);

  /**
   * Ask Groq (openai/v1/chat/completions, openai/gpt-oss-120b by default,
   * reasoning_effort=low) for a kid-friendly spoken answer, sending the
   * bounded conversation history as proper role turns. Returns the reply
   * text or "" on failure. TLS pinned to GTS Root R4 (signs api.groq.com).
   */
  static String callGroqLlm(const String &question, uint32_t sessionId);

  /**
   * Synthesize + play speech DIRECTLY from Groq (/openai/v1/audio/speech,
   * canopylabs/orpheus-v1-english, voice diana, WAV response): parse the
   * WAV header, then stream the PCM straight to AudioManager::writePcm
   * (existing volume/I²S path) with a small prebuffer — the tested fast
   * sequence. Returns true when playback ran to completion. Aborts early
   * (returns false) when `cancelToken` is set (BOOT pressed).
   */
  static bool speakViaGroqTts(const String &text, const volatile bool &cancelToken,
                              uint32_t sessionId);
  /**
   * @param[out] audioStarted True when at least one PCM block of THIS chunk
   *   reached the speaker. Lets the caller retry no-audio failures safely
   *   (no duplicated speech) and continue-with-remaining-text after a
   *   partial-audio failure instead of abandoning the answer mid-sentence.
   */
  static bool speakViaGroqTtsChunk(const String &text, const volatile bool &cancelToken,
                                   unsigned chunkIndex, uint32_t sessionId,
                                   bool &audioStarted);

  // ── Slice-2 pipeline helpers (conversation task only) ────────────────────

  /**
   * Ask the LLM for a kid-friendly spoken answer. Sends the bounded
   * conversation history plus the new question. Returns the reply text or
   * "" on failure. Mirrors AiMediaMatcher::directLlmChat (TLS pinned to the
   * GTS Root R4 that signs api.openai.com).
   */
  static String callLlm(const String &question, uint32_t sessionId);

  /**
   * Synthesize speech DIRECTLY from OpenAI (/v1/audio/speech) with the
   * device's configured key — the same direct-from-device pattern as the
   * working STT fallback (approved: bridge is not deployed). Saves a WAV
   * under /sdcard/tts/ and returns its path, or "" on failure.
   * `cancelToken` aborts early when BOOT is pressed mid-synthesis.
   */
  static String synthesizeSpeechDirect(const String &text,
                                       const volatile bool &cancelToken,
                                       uint32_t sessionId);

  /** Fixed spoken apology used when the pipeline fails. */
  static String fallbackResponse();

  /**
   * Append one exchange (question + assistant answer) to the bounded
   * conversation history so follow-up questions reach the LLM with real
   * context. Oldest lines are dropped first when the byte budget
   * (CONVERSATION_HISTORY_MAX_BYTES) is exceeded.
   */
  static void rememberExchange(const String &utterance, const String &answer);

  /** Current bounded history (used to build the LLM context). */
  static String getHistory();

private:
  static volatile ConversationState s_state;
  static TaskHandle_t s_taskHandle;

  // Turn hand-off from the router (mic task) to the conversation task.
  // Queue length 1: a new utterance while one is queued replaces the queued
  // one (the newest request is the one the child wants answered).
  static QueueHandle_t s_turnQueue;

  // Set by cancel() (from the mic task) to abort the in-flight turn.
  static volatile bool s_cancelRequested;

  // Conversation history (last utterances, oldest first, bounded by
  // CONVERSATION_HISTORY_MAX_BYTES).
  static String s_history;
};

/** LOG tag for this module (follows the existing logger convention). */
#define LOG_TAG_CONV "CONV"
